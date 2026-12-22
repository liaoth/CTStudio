#include "AcquisitionDatabase.h"
#include "Logging.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QString>
#include <QVariant>

#include <algorithm>
#include <atomic>
#include <chrono>

namespace ct::acq {
namespace {

bool parsePairCol(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

bool parseScanKindCol(const QString &s, ScanKind *out) {
    if (s == QStringLiteral("AreaPreview")) { *out = ScanKind::AreaPreview; return true; }
    if (s == QStringLiteral("AreaDR")) { *out = ScanKind::AreaDR; return true; }
    if (s == QStringLiteral("LineDR")) { *out = ScanKind::LineDR; return true; }
    if (s == QStringLiteral("AreaStepCT")) { *out = ScanKind::AreaStepCT; return true; }
    if (s == QStringLiteral("AreaContinuousCT")) { *out = ScanKind::AreaContinuousCT; return true; }
    if (s == QStringLiteral("LineCT")) { *out = ScanKind::LineCT; return true; }
    return false;
}

bool parseRunStateCol(const QString &s, RunState *out) {
    if (s == QStringLiteral("Draft")) { *out = RunState::Draft; return true; }
    if (s == QStringLiteral("Validated")) { *out = RunState::Validated; return true; }
    if (s == QStringLiteral("Preparing")) { *out = RunState::Preparing; return true; }
    if (s == QStringLiteral("Running")) { *out = RunState::Running; return true; }
    if (s == QStringLiteral("Pausing")) { *out = RunState::Pausing; return true; }
    if (s == QStringLiteral("Paused")) { *out = RunState::Paused; return true; }
    if (s == QStringLiteral("Finalizing")) { *out = RunState::Finalizing; return true; }
    if (s == QStringLiteral("Completed")) { *out = RunState::Completed; return true; }
    if (s == QStringLiteral("Aborted")) { *out = RunState::Aborted; return true; }
    if (s == QStringLiteral("Failed")) { *out = RunState::Failed; return true; }
    if (s == QStringLiteral("Interrupted")) { *out = RunState::Interrupted; return true; }
    return false;
}

bool parseQueueStatusCol(const QString &s, ScanQueueItemStatus *out) {
    if (s == QStringLiteral("Pending")) { *out = ScanQueueItemStatus::Pending; return true; }
    if (s == QStringLiteral("Running")) { *out = ScanQueueItemStatus::Running; return true; }
    if (s == QStringLiteral("Completed")) { *out = ScanQueueItemStatus::Completed; return true; }
    if (s == QStringLiteral("Failed")) { *out = ScanQueueItemStatus::Failed; return true; }
    if (s == QStringLiteral("Skipped")) { *out = ScanQueueItemStatus::Skipped; return true; }
    if (s == QStringLiteral("Canceled")) { *out = ScanQueueItemStatus::Canceled; return true; }
    return false;
}

std::int64_t toEpochMs(SystemClock::time_point tp) noexcept {
    if (tp == SystemClock::time_point{}) return 0;
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

SystemClock::time_point fromEpochMs(std::int64_t ms) noexcept {
    if (ms <= 0) return {};
    return SystemClock::time_point(std::chrono::milliseconds(ms));
}

std::int64_t nowEpochMs() noexcept {
    return toEpochMs(SystemClock::now());
}

std::atomic<std::uint64_t> gDbConnSeq{0};

struct ScopedSqliteConnection {
    QString connName;
    bool valid = false;

    ScopedSqliteConnection(const std::filesystem::path &dbPath, std::string *errOut) {
        if (dbPath.empty()) {
            if (errOut) *errOut = "SQLite 数据库路径为空";
            return;
        }
        const QString qPath = QString::fromStdWString(dbPath.wstring());
        const QFileInfo fi(qPath);
        if (!QDir().mkpath(fi.absolutePath())) {
            if (errOut) *errOut = "无法创建数据库目录";
            return;
        }
        connName = QStringLiteral("ctstudio_acq_%1").arg(
            gDbConnSeq.fetch_add(1, std::memory_order_relaxed));
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        db.setDatabaseName(qPath);
        if (!db.open()) {
            if (errOut) *errOut = db.lastError().text().toStdString();
            db = QSqlDatabase{};
            QSqlDatabase::removeDatabase(connName);
            connName.clear();
            return;
        }
        QSqlQuery pragma(db);
        (void)pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL"));
        (void)pragma.exec(QStringLiteral("PRAGMA synchronous=NORMAL"));
        (void)pragma.exec(QStringLiteral("PRAGMA foreign_keys=ON"));
        (void)pragma.exec(QStringLiteral("PRAGMA busy_timeout=5000"));
        valid = true;
    }

    ~ScopedSqliteConnection() {
        if (!connName.isEmpty()) {
            {
                QSqlDatabase db = QSqlDatabase::database(connName, false);
                if (db.isOpen()) db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }
    }

    QSqlDatabase db() const {
        return valid ? QSqlDatabase::database(connName, false) : QSqlDatabase{};
    }
};

bool ensureAcqDatabaseSchema(QSqlDatabase db, std::string *errOut) {
    static constexpr const char *kExpectedSchemaVersion = "1";
    if (!db.transaction()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }

    // Check existing schema_meta BEFORE creating or altering any tables/rows so
    // an older build never overwrites or mutates a newer schema version.
    bool hasSchemaMeta = false;
    {
        QSqlQuery checkTable(db);
        if (!checkTable.exec(QStringLiteral(
                "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'schema_meta'"))) {
            if (errOut) *errOut = checkTable.lastError().text().toStdString();
            db.rollback();
            return false;
        }
        hasSchemaMeta = checkTable.next();
    }

    bool hasSchemaVersionRow = false;
    if (hasSchemaMeta) {
        QSqlQuery checkVer(db);
        if (!checkVer.exec(QStringLiteral(
                "SELECT value FROM schema_meta WHERE key = 'schema_version'"))) {
            if (errOut) *errOut = checkVer.lastError().text().toStdString();
            db.rollback();
            return false;
        }
        if (checkVer.next()) {
            hasSchemaVersionRow = true;
            const QString existingVer = checkVer.value(0).toString();
            if (existingVer != QLatin1String(kExpectedSchemaVersion)) {
                if (errOut) {
                    *errOut = "不支持的数据库 schema_version（发现 " +
                              existingVer.toStdString() + "，当前仅支持 " +
                              std::string(kExpectedSchemaVersion) + "）";
                }
                db.rollback();
                return false;
            }
        }
    }

    static const char *kStatements[] = {
        "CREATE TABLE IF NOT EXISTS schema_meta ("
        "  key TEXT PRIMARY KEY,"
        "  value TEXT NOT NULL"
        ")",
        "CREATE TABLE IF NOT EXISTS recipe_templates ("
        "  template_id TEXT PRIMARY KEY,"
        "  name TEXT NOT NULL,"
        "  category TEXT NOT NULL DEFAULT '',"
        "  pair TEXT NOT NULL,"
        "  kind TEXT NOT NULL,"
        "  recipe_json TEXT NOT NULL,"
        "  notes TEXT NOT NULL DEFAULT '',"
        "  updated_at_ms INTEGER NOT NULL"
        ")",
        "CREATE TABLE IF NOT EXISTS approved_recipes ("
        "  recipe_id TEXT NOT NULL,"
        "  recipe_version INTEGER NOT NULL,"
        "  is_latest INTEGER NOT NULL DEFAULT 1,"
        "  pair TEXT NOT NULL,"
        "  kind TEXT NOT NULL,"
        "  approved_by TEXT NOT NULL,"
        "  approved_at_ms INTEGER NOT NULL,"
        "  recipe_json TEXT NOT NULL,"
        "  PRIMARY KEY (recipe_id, recipe_version)"
        ")",
        "CREATE INDEX IF NOT EXISTS idx_approved_latest "
        "  ON approved_recipes (is_latest, pair, kind)",
        "CREATE TABLE IF NOT EXISTS scan_queue_items ("
        "  queue_id TEXT PRIMARY KEY,"
        "  position INTEGER NOT NULL,"
        "  station_label TEXT NOT NULL DEFAULT '',"
        "  recipe_id TEXT NOT NULL,"
        "  recipe_version INTEGER NOT NULL DEFAULT 0,"
        "  recipe_json TEXT NOT NULL,"
        "  status TEXT NOT NULL,"
        "  run_id TEXT NOT NULL DEFAULT '',"
        "  created_at_ms INTEGER NOT NULL,"
        "  updated_at_ms INTEGER NOT NULL"
        ")",
        "CREATE INDEX IF NOT EXISTS idx_scan_queue_pos "
        "  ON scan_queue_items (position, created_at_ms)",
        "CREATE TABLE IF NOT EXISTS run_index ("
        "  run_id TEXT PRIMARY KEY,"
        "  recipe_id TEXT NOT NULL DEFAULT '',"
        "  recipe_version INTEGER NOT NULL DEFAULT 0,"
        "  recipe_name TEXT NOT NULL DEFAULT '',"
        "  pair TEXT NOT NULL,"
        "  kind TEXT NOT NULL,"
        "  state TEXT NOT NULL,"
        "  planned_samples INTEGER NOT NULL DEFAULT 0,"
        "  received_samples INTEGER NOT NULL DEFAULT 0,"
        "  persisted_samples INTEGER NOT NULL DEFAULT 0,"
        "  preview_dropped_samples INTEGER NOT NULL DEFAULT 0,"
        "  run_directory TEXT NOT NULL DEFAULT '',"
        "  started_at_ms INTEGER NOT NULL DEFAULT 0,"
        "  finished_at_ms INTEGER NOT NULL DEFAULT 0,"
        "  termination_reason TEXT NOT NULL DEFAULT '',"
        "  error_message TEXT NOT NULL DEFAULT ''"
        ")",
        "CREATE INDEX IF NOT EXISTS idx_run_index_started "
        "  ON run_index (started_at_ms DESC, pair, kind, state)"
    };

    QSqlQuery q(db);
    for (const char *sql : kStatements) {
        if (!q.exec(QLatin1String(sql))) {
            if (errOut) *errOut = q.lastError().text().toStdString();
            db.rollback();
            return false;
        }
    }
    if (!hasSchemaVersionRow) {
        QSqlQuery insVer(db);
        insVer.prepare(QStringLiteral(
            "INSERT INTO schema_meta(key, value) VALUES ('schema_version', ?)"));
        insVer.addBindValue(QLatin1String(kExpectedSchemaVersion));
        if (!insVer.exec()) {
            if (errOut) *errOut = insVer.lastError().text().toStdString();
            db.rollback();
            return false;
        }
    }
    if (!db.commit()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool readTemplateRow(const QSqlQuery &q, RecipeTemplateRecord *out) {
    const auto doc = QJsonDocument::fromJson(q.value(3).toString().toUtf8());
    if (!doc.isObject()) return false;
    RecipeTemplateRecord rec;
    if (!recipeFromJson(doc.object(), &rec.recipe, nullptr, false)) return false;
    rec.templateId = q.value(0).toString().toStdString();
    rec.name = q.value(1).toString().toStdString();
    rec.category = q.value(2).toString().toStdString();
    rec.notes = q.value(4).toString().toStdString();
    rec.updatedAtMs = q.value(5).toLongLong();
    *out = std::move(rec);
    return true;
}

RunSummary readRunSummaryRow(const QSqlQuery &q) {
    RunSummary s;
    s.runId = q.value(0).toString().toStdString();
    s.recipeId = q.value(1).toString().toStdString();
    s.recipeVersion = static_cast<std::uint32_t>(std::max<qint64>(0, q.value(2).toLongLong()));
    s.recipeName = q.value(3).toString().toStdString();
    (void)parsePairCol(q.value(4).toString(), &s.pair);
    (void)parseScanKindCol(q.value(5).toString(), &s.kind);
    (void)parseRunStateCol(q.value(6).toString(), &s.state);
    s.counts.plannedSamples = static_cast<std::uint64_t>(std::max<qint64>(0, q.value(7).toLongLong()));
    s.counts.receivedSamples = static_cast<std::uint64_t>(std::max<qint64>(0, q.value(8).toLongLong()));
    s.counts.persistedSamples = static_cast<std::uint64_t>(std::max<qint64>(0, q.value(9).toLongLong()));
    s.counts.previewDroppedSamples = static_cast<std::uint64_t>(std::max<qint64>(0, q.value(10).toLongLong()));
    const QString dirQ = q.value(11).toString();
    if (!dirQ.isEmpty()) s.runDirectory = std::filesystem::path(dirQ.toStdWString());
    s.startedAt = fromEpochMs(q.value(12).toLongLong());
    s.finishedAt = fromEpochMs(q.value(13).toLongLong());
    s.terminationReason = q.value(14).toString().toStdString();
    const std::string errMsg = q.value(15).toString().toStdString();
    if (!errMsg.empty()) {
        s.terminalError = ErrorInfo::make(ErrorCategory::Unknown, "RunIndex", "query", errMsg);
    }
    return s;
}

// Upserts an immutable approved version row: rejects overwriting an existing
// (recipe_id, recipe_version) with different parameters, and ONLY promotes to
// is_latest = 1 when recipe_version >= existing MAX(recipe_version) so replaying
// or out-of-order backfilling an older version never downgrades the active latest!
bool insertImmutableApprovedRow(QSqlDatabase db,
                                const ScanRecipe &approved,
                                qint64 approvedAtMs,
                                std::string *errOut) {
    const QString qId = QString::fromStdString(approved.recipeId);
    const qint64 qVer = static_cast<qint64>(approved.recipeVersion);
    const QString qJson = QString::fromUtf8(
        QJsonDocument(recipeToJson(approved)).toJson(QJsonDocument::Compact));

    bool alreadyExists = false;
    {
        QSqlQuery check(db);
        check.prepare(QStringLiteral(
            "SELECT recipe_json FROM approved_recipes WHERE recipe_id = ? AND recipe_version = ?"));
        check.addBindValue(qId);
        check.addBindValue(qVer);
        if (!check.exec()) {
            if (errOut) *errOut = check.lastError().text().toStdString();
            return false;
        }
        if (check.next()) {
            const auto existingDoc = QJsonDocument::fromJson(check.value(0).toString().toUtf8());
            ScanRecipe existing;
            if (!existingDoc.isObject() ||
                !recipeFromJson(existingDoc.object(), &existing, nullptr, true) ||
                !recipeParametersMatch(approved, existing)) {
                if (errOut) *errOut = "已批准配方版本不可原地覆写，请递增 recipeVersion";
                return false;
            }
            alreadyExists = true;
        }
    }

    qint64 maxExistingVer = 0;
    {
        QSqlQuery maxQ(db);
        maxQ.prepare(QStringLiteral(
            "SELECT COALESCE(MAX(recipe_version), 0) FROM approved_recipes WHERE recipe_id = ?"));
        maxQ.addBindValue(qId);
        if (!maxQ.exec()) {
            if (errOut) *errOut = maxQ.lastError().text().toStdString();
            return false;
        }
        if (maxQ.next()) {
            maxExistingVer = maxQ.value(0).toLongLong();
        }
    }

    const bool becomesLatest = (qVer >= maxExistingVer);
    if (alreadyExists) {
        // Replaying an older version with identical content is strictly idempotent:
        // do NOT downgrade is_latest away from a newer version.
        if (!becomesLatest) {
            return true;
        }
        QSqlQuery clr(db);
        clr.prepare(QStringLiteral(
            "UPDATE approved_recipes SET is_latest = 0 WHERE recipe_id = ? AND recipe_version <> ?"));
        clr.addBindValue(qId);
        clr.addBindValue(qVer);
        if (!clr.exec()) {
            if (errOut) *errOut = clr.lastError().text().toStdString();
            return false;
        }
        QSqlQuery mark(db);
        mark.prepare(QStringLiteral(
            "UPDATE approved_recipes SET is_latest = 1 WHERE recipe_id = ? AND recipe_version = ?"));
        mark.addBindValue(qId);
        mark.addBindValue(qVer);
        if (!mark.exec()) {
            if (errOut) *errOut = mark.lastError().text().toStdString();
            return false;
        }
        return true;
    }

    if (becomesLatest) {
        QSqlQuery clr(db);
        clr.prepare(QStringLiteral(
            "UPDATE approved_recipes SET is_latest = 0 WHERE recipe_id = ? AND recipe_version <> ?"));
        clr.addBindValue(qId);
        clr.addBindValue(qVer);
        if (!clr.exec()) {
            if (errOut) *errOut = clr.lastError().text().toStdString();
            return false;
        }
    }

    QSqlQuery ins(db);
    ins.prepare(QStringLiteral(
        "INSERT INTO approved_recipes "
        "(recipe_id, recipe_version, is_latest, pair, kind, approved_by, approved_at_ms, recipe_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)"));
    ins.addBindValue(qId);
    ins.addBindValue(qVer);
    ins.addBindValue(becomesLatest ? 1 : 0);
    ins.addBindValue(QString::fromLatin1(toString(approved.pair)));
    ins.addBindValue(QString::fromLatin1(toString(approved.kind)));
    ins.addBindValue(QString::fromStdString(approved.approvedBy));
    ins.addBindValue(approvedAtMs);
    ins.addBindValue(qJson);
    if (!ins.exec()) {
        if (errOut) *errOut = ins.lastError().text().toStdString();
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// RecipeRepository (SQLite WAL: ctstudio.db)
// ============================================================================

RecipeRepository::RecipeRepository(std::filesystem::path projectRoot) {
    (void)open(projectRoot);
}

bool RecipeRepository::open(const std::filesystem::path &projectRoot, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = false;
    dbPath_.clear();
    if (projectRoot.empty()) {
        if (errOut) *errOut = "项目根目录为空";
        return false;
    }
    dbPath_ = projectRoot / L"ctstudio.db";
    return ensureSchemaLocked(errOut);
}

void RecipeRepository::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = false;
    dbPath_.clear();
}

bool RecipeRepository::isOpen() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_;
}

std::filesystem::path RecipeRepository::databasePath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dbPath_;
}

bool RecipeRepository::ensureSchemaLocked(std::string *errOut) {
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid || !ensureAcqDatabaseSchema(conn.db(), errOut)) {
        logging::error("storage.sqlite", "Failed to open/verify ctstudio.db: {}", errOut ? *errOut : "unknown");
        return false;
    }
    open_ = true;
    return true;
}

bool RecipeRepository::saveTemplate(const RecipeTemplateRecord &record, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) { if (errOut) *errOut = "配方数据库未打开"; return false; }
    if (record.templateId.empty() || record.name.empty()) { if (errOut) *errOut = "配方模板 ID 或名称为空"; return false; }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO recipe_templates "
        "(template_id, name, category, pair, kind, recipe_json, notes, updated_at_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)"));
    const QByteArray json = QJsonDocument(recipeToJson(record.recipe)).toJson(QJsonDocument::Compact);
    q.addBindValue(QString::fromStdString(record.templateId));
    q.addBindValue(QString::fromStdString(record.name));
    q.addBindValue(QString::fromStdString(record.category));
    q.addBindValue(QString::fromLatin1(toString(record.recipe.pair)));
    q.addBindValue(QString::fromLatin1(toString(record.recipe.kind)));
    q.addBindValue(QString::fromUtf8(json));
    q.addBindValue(QString::fromStdString(record.notes));
    q.addBindValue(static_cast<qint64>(record.updatedAtMs > 0 ? record.updatedAtMs : nowEpochMs()));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool RecipeRepository::deleteTemplate(const std::string &templateId, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral("DELETE FROM recipe_templates WHERE template_id = ?"));
    q.addBindValue(QString::fromStdString(templateId));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    return true;
}

std::optional<RecipeTemplateRecord> RecipeRepository::findTemplate(const std::string &templateId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) return std::nullopt;
    ScopedSqliteConnection conn(dbPath_, nullptr);
    if (!conn.valid) return std::nullopt;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "SELECT template_id, name, category, recipe_json, notes, updated_at_ms "
        "FROM recipe_templates WHERE template_id = ?"));
    q.addBindValue(QString::fromStdString(templateId));
    if (!q.exec() || !q.next()) return std::nullopt;
    RecipeTemplateRecord rec;
    return readTemplateRow(q, &rec) ? std::optional<RecipeTemplateRecord>(std::move(rec))
                                   : std::nullopt;
}

std::vector<RecipeTemplateRecord> RecipeRepository::listTemplates(
    std::optional<PairId> pairFilter, const std::string &categoryFilter) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<RecipeTemplateRecord> out;
    if (!open_) return out;
    ScopedSqliteConnection conn(dbPath_, nullptr);
    if (!conn.valid) return out;

    QString sql = QStringLiteral(
        "SELECT template_id, name, category, recipe_json, notes, updated_at_ms "
        "FROM recipe_templates WHERE 1=1");
    if (pairFilter.has_value()) sql += QStringLiteral(" AND pair = ?");
    if (!categoryFilter.empty()) sql += QStringLiteral(" AND category = ?");
    sql += QStringLiteral(" ORDER BY updated_at_ms DESC, template_id ASC");

    QSqlQuery q(conn.db());
    q.prepare(sql);
    if (pairFilter.has_value()) q.addBindValue(QString::fromLatin1(toString(*pairFilter)));
    if (!categoryFilter.empty()) q.addBindValue(QString::fromStdString(categoryFilter));
    if (!q.exec()) return out;

    while (q.next()) {
        RecipeTemplateRecord rec;
        if (readTemplateRow(q, &rec)) out.push_back(std::move(rec));
    }
    return out;
}

bool RecipeRepository::recordApprovedVersion(const ScanRecipe &approved, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    if (approved.recipeId.empty() || approved.recipeVersion == 0) {
        if (errOut) *errOut = "已批准配方缺少有效 ID 或版本号";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    auto db = conn.db();
    if (!db.transaction()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    if (!insertImmutableApprovedRow(db, approved, static_cast<qint64>(nowEpochMs()), errOut)) {
        db.rollback();
        return false;
    }
    if (!db.commit()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool RecipeRepository::syncApprovedBatch(const std::map<std::string, ScanRecipe> &latestById,
                                         std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    auto db = conn.db();
    if (!db.transaction()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    const qint64 nowMs = static_cast<qint64>(nowEpochMs());
    for (const auto &[id, r] : latestById) {
        (void)id;
        if (r.recipeId.empty() || r.recipeVersion == 0) continue;
        if (!insertImmutableApprovedRow(db, r, nowMs, errOut)) {
            db.rollback();
            return false;
        }
    }
    if (!db.commit()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool RecipeRepository::loadLatestApprovedRecipes(std::map<std::string, ScanRecipe> *out,
                                                 std::string *errOut) const {
    if (!out) {
        if (errOut) *errOut = "输出容器指针为空";
        return false;
    }
    out->clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    if (!q.exec(QStringLiteral(
            "SELECT recipe_id, recipe_json FROM approved_recipes WHERE is_latest = 1 ORDER BY recipe_id ASC"))) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    std::map<std::string, ScanRecipe> parsed;
    while (q.next()) {
        const std::string rowId = q.value(0).toString().toStdString();
        QJsonParseError parseErr{};
        const auto doc = QJsonDocument::fromJson(q.value(1).toString().toUtf8(), &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            if (errOut) {
                *errOut = "SQLite 已批准配方条目 JSON 损坏（" + rowId + "）：" +
                          parseErr.errorString().toStdString();
            }
            return false;
        }
        ScanRecipe r;
        std::string entryErr;
        if (!recipeFromJson(doc.object(), &r, &entryErr, true)) {
            if (errOut) {
                *errOut = "SQLite 已批准配方条目校验失败（" + rowId + "）：" + entryErr;
            }
            return false;
        }
        parsed.insert_or_assign(r.recipeId, std::move(r));
    }
    *out = std::move(parsed);
    return true;
}

std::vector<ScanRecipe> RecipeRepository::listApprovedVersions(const std::string &recipeId,
                                                               bool *okOut,
                                                               std::string *errOut) const {
    if (okOut) *okOut = false;
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ScanRecipe> out;
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return out;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return out;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "SELECT recipe_version, recipe_json FROM approved_recipes WHERE recipe_id = ? "
        "ORDER BY recipe_version ASC"));
    q.addBindValue(QString::fromStdString(recipeId));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return out;
    }
    while (q.next()) {
        const qint64 ver = q.value(0).toLongLong();
        QJsonParseError parseErr{};
        const auto doc = QJsonDocument::fromJson(q.value(1).toString().toUtf8(), &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            if (errOut) {
                *errOut = "SQLite 配方历史版本 JSON 损坏（" + recipeId + " v" +
                          std::to_string(ver) + "）";
            }
            out.clear();
            return out;
        }
        ScanRecipe r;
        std::string entryErr;
        if (!recipeFromJson(doc.object(), &r, &entryErr, true)) {
            if (errOut) {
                *errOut = "SQLite 配方历史版本校验失败（" + recipeId + " v" +
                          std::to_string(ver) + "）：" + entryErr;
            }
            out.clear();
            return out;
        }
        out.push_back(std::move(r));
    }
    if (okOut) *okOut = true;
    return out;
}

bool RecipeRepository::enqueueScanItem(const ScanQueueItem &item, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    if (item.queueId.empty()) {
        if (errOut) *errOut = "扫描队列项 queueId 为空";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO scan_queue_items "
        "(queue_id, position, station_label, recipe_id, recipe_version, recipe_json, status, run_id, created_at_ms, updated_at_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
    const qint64 nowMs = static_cast<qint64>(nowEpochMs());
    const QByteArray json = QJsonDocument(recipeToJson(item.recipe)).toJson(QJsonDocument::Compact);
    q.addBindValue(QString::fromStdString(item.queueId));
    q.addBindValue(item.position);
    q.addBindValue(QString::fromStdString(item.stationLabel));
    q.addBindValue(QString::fromStdString(item.recipe.recipeId));
    q.addBindValue(static_cast<qint64>(item.recipe.recipeVersion));
    q.addBindValue(QString::fromUtf8(json));
    q.addBindValue(QString::fromLatin1(toString(item.status)));
    q.addBindValue(QString::fromStdString(item.runId));
    q.addBindValue(item.createdAtMs > 0 ? static_cast<qint64>(item.createdAtMs) : nowMs);
    q.addBindValue(nowMs);
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool RecipeRepository::updateScanQueueStatus(const std::string &queueId,
                                             ScanQueueItemStatus status,
                                             const std::string &runId,
                                             std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "UPDATE scan_queue_items SET status = ?, run_id = CASE WHEN ? <> '' THEN ? ELSE run_id END, "
        "updated_at_ms = ? WHERE queue_id = ?"));
    const QString qRunId = QString::fromStdString(runId);
    q.addBindValue(QString::fromLatin1(toString(status)));
    q.addBindValue(qRunId);
    q.addBindValue(qRunId);
    q.addBindValue(static_cast<qint64>(nowEpochMs()));
    q.addBindValue(QString::fromStdString(queueId));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool RecipeRepository::removeScanQueueItem(const std::string &queueId, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return false;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral("DELETE FROM scan_queue_items WHERE queue_id = ?"));
    q.addBindValue(QString::fromStdString(queueId));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return false;
    }
    return true;
}

std::vector<ScanQueueItem> RecipeRepository::listScanQueue(
    std::optional<ScanQueueItemStatus> statusFilter,
    bool *okOut,
    std::string *errOut) const {
    if (okOut) *okOut = false;
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ScanQueueItem> out;
    if (!open_) {
        if (errOut) *errOut = "配方数据库未打开";
        return out;
    }
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return out;
    QString sql = QStringLiteral(
        "SELECT queue_id, position, station_label, recipe_json, status, run_id, created_at_ms, updated_at_ms "
        "FROM scan_queue_items WHERE 1=1");
    if (statusFilter.has_value()) sql += QStringLiteral(" AND status = ?");
    sql += QStringLiteral(" ORDER BY position ASC, created_at_ms ASC");

    QSqlQuery q(conn.db());
    q.prepare(sql);
    if (statusFilter.has_value()) q.addBindValue(QString::fromLatin1(toString(*statusFilter)));
    if (!q.exec()) {
        if (errOut) *errOut = q.lastError().text().toStdString();
        return out;
    }

    while (q.next()) {
        const std::string queueId = q.value(0).toString().toStdString();
        const QString statusStr = q.value(4).toString();
        ScanQueueItemStatus parsedStatus{};
        if (!parseQueueStatusCol(statusStr, &parsedStatus)) {
            if (errOut) {
                *errOut = "扫描队列项状态无法识别（queueId=" + queueId + ", status=" +
                          statusStr.toStdString() + "）";
            }
            out.clear();
            return out;
        }
        QJsonParseError parseErr{};
        const auto doc = QJsonDocument::fromJson(q.value(3).toString().toUtf8(), &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            if (errOut) {
                *errOut = "扫描队列项 recipe_json 损坏（queueId=" + queueId + "）";
            }
            out.clear();
            return out;
        }
        ScanQueueItem item;
        std::string recErr;
        if (!recipeFromJson(doc.object(), &item.recipe, &recErr, false)) {
            if (errOut) {
                *errOut = "扫描队列项配方校验失败（queueId=" + queueId + "）：" + recErr;
            }
            out.clear();
            return out;
        }
        item.queueId = queueId;
        item.position = q.value(1).toInt();
        item.stationLabel = q.value(2).toString().toStdString();
        item.status = parsedStatus;
        item.runId = q.value(5).toString().toStdString();
        item.createdAtMs = q.value(6).toLongLong();
        item.updatedAtMs = q.value(7).toLongLong();
        out.push_back(std::move(item));
    }
    if (okOut) *okOut = true;
    return out;
}

// ============================================================================
// RunIndexStore (SQLite WAL: ctstudio.db)
// ============================================================================

RunIndexStore::RunIndexStore(std::filesystem::path projectRoot) {
    (void)open(projectRoot);
}

bool RunIndexStore::open(const std::filesystem::path &projectRoot, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = false;
    dbPath_.clear();
    if (projectRoot.empty()) {
        if (errOut) *errOut = "项目根目录为空";
        return false;
    }
    dbPath_ = projectRoot / L"ctstudio.db";
    return ensureSchemaLocked(errOut);
}

void RunIndexStore::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = false;
    dbPath_.clear();
}

bool RunIndexStore::isOpen() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_;
}

std::filesystem::path RunIndexStore::databasePath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dbPath_;
}

bool RunIndexStore::ensureSchemaLocked(std::string *errOut) {
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    if (!ensureAcqDatabaseSchema(conn.db(), errOut)) return false;
    open_ = true;
    return true;
}

bool RunIndexStore::upsertRun(const RunSummary &summary, std::string *errOut) {
    return upsertRuns({summary}, errOut);
}

bool RunIndexStore::upsertRuns(const std::vector<RunSummary> &summaries, std::string *errOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        if (errOut) *errOut = "扫描索引数据库未打开";
        return false;
    }
    if (summaries.empty()) return true;
    ScopedSqliteConnection conn(dbPath_, errOut);
    if (!conn.valid) return false;
    auto db = conn.db();
    if (!db.transaction()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "INSERT INTO run_index "
        "(run_id, recipe_id, recipe_version, recipe_name, pair, kind, state, "
        " planned_samples, received_samples, persisted_samples, preview_dropped_samples, "
        " run_directory, started_at_ms, finished_at_ms, termination_reason, error_message) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(run_id) DO UPDATE SET "
        " recipe_id = CASE WHEN excluded.recipe_id <> '' THEN excluded.recipe_id ELSE run_index.recipe_id END, "
        " recipe_version = CASE WHEN excluded.recipe_version > 0 THEN excluded.recipe_version ELSE run_index.recipe_version END, "
        " recipe_name = CASE WHEN excluded.recipe_name <> '' THEN excluded.recipe_name ELSE run_index.recipe_name END, "
        " pair = excluded.pair, "
        " kind = excluded.kind, "
        " state = excluded.state, "
        " planned_samples = excluded.planned_samples, "
        " received_samples = excluded.received_samples, "
        " persisted_samples = excluded.persisted_samples, "
        " preview_dropped_samples = excluded.preview_dropped_samples, "
        " run_directory = CASE WHEN excluded.run_directory <> '' THEN excluded.run_directory ELSE run_index.run_directory END, "
        " started_at_ms = CASE WHEN excluded.started_at_ms > 0 THEN excluded.started_at_ms ELSE run_index.started_at_ms END, "
        " finished_at_ms = CASE WHEN excluded.finished_at_ms > 0 THEN excluded.finished_at_ms ELSE run_index.finished_at_ms END, "
        " termination_reason = excluded.termination_reason, "
        " error_message = excluded.error_message "
        "WHERE run_index.state NOT IN ('Completed', 'Aborted', 'Failed', 'Interrupted') "
        "   OR excluded.state IN ('Completed', 'Aborted', 'Failed', 'Interrupted')"));
    for (const auto &s : summaries) {
        if (s.runId.empty()) continue;
        q.bindValue(0, QString::fromStdString(s.runId));
        q.bindValue(1, QString::fromStdString(s.recipeId));
        q.bindValue(2, static_cast<qint64>(s.recipeVersion));
        q.bindValue(3, QString::fromStdString(s.recipeName));
        q.bindValue(4, QString::fromLatin1(toString(s.pair)));
        q.bindValue(5, QString::fromLatin1(toString(s.kind)));
        q.bindValue(6, QString::fromLatin1(toString(s.state)));
        q.bindValue(7, static_cast<qint64>(s.counts.plannedSamples));
        q.bindValue(8, static_cast<qint64>(s.counts.receivedSamples));
        q.bindValue(9, static_cast<qint64>(s.counts.persistedSamples));
        q.bindValue(10, static_cast<qint64>(s.counts.previewDroppedSamples));
        q.bindValue(11, QString::fromStdWString(s.runDirectory.wstring()));
        q.bindValue(12, static_cast<qint64>(toEpochMs(s.startedAt)));
        q.bindValue(13, static_cast<qint64>(toEpochMs(s.finishedAt)));
        q.bindValue(14, QString::fromStdString(s.terminationReason));
        q.bindValue(15, QString::fromStdString(s.terminalError.message));
        if (!q.exec()) {
            if (errOut) *errOut = q.lastError().text().toStdString();
            db.rollback();
            return false;
        }
    }
    if (!db.commit()) {
        if (errOut) *errOut = db.lastError().text().toStdString();
        return false;
    }
    return true;
}

std::optional<RunSummary> RunIndexStore::findRun(const std::string &runId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) return std::nullopt;
    ScopedSqliteConnection conn(dbPath_, nullptr);
    if (!conn.valid) return std::nullopt;
    QSqlQuery q(conn.db());
    q.prepare(QStringLiteral(
        "SELECT run_id, recipe_id, recipe_version, recipe_name, pair, kind, state, "
        " planned_samples, received_samples, persisted_samples, preview_dropped_samples, "
        " run_directory, started_at_ms, finished_at_ms, termination_reason, error_message "
        "FROM run_index WHERE run_id = ?"));
    q.addBindValue(QString::fromStdString(runId));
    if (!q.exec() || !q.next()) return std::nullopt;
    return readRunSummaryRow(q);
}

std::vector<RunSummary> RunIndexStore::queryRuns(const RunIndexFilter &filter) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<RunSummary> out;
    if (!open_) return out;
    ScopedSqliteConnection conn(dbPath_, nullptr);
    if (!conn.valid) return out;

    QString sql = QStringLiteral(
        "SELECT run_id, recipe_id, recipe_version, recipe_name, pair, kind, state, "
        " planned_samples, received_samples, persisted_samples, preview_dropped_samples, "
        " run_directory, started_at_ms, finished_at_ms, termination_reason, error_message "
        "FROM run_index WHERE 1=1");
    if (filter.pair.has_value()) sql += QStringLiteral(" AND pair = ?");
    if (filter.kind.has_value()) sql += QStringLiteral(" AND kind = ?");
    if (filter.state.has_value()) sql += QStringLiteral(" AND state = ?");
    if (!filter.searchText.empty()) {
        sql += QStringLiteral(
            " AND (run_id LIKE ? ESCAPE '\\' OR recipe_name LIKE ? ESCAPE '\\' OR termination_reason LIKE ? ESCAPE '\\')");
    }
    sql += QStringLiteral(" ORDER BY started_at_ms DESC, run_id DESC LIMIT ?");

    QSqlQuery q(conn.db());
    q.prepare(sql);
    if (filter.pair.has_value()) q.addBindValue(QString::fromLatin1(toString(*filter.pair)));
    if (filter.kind.has_value()) q.addBindValue(QString::fromLatin1(toString(*filter.kind)));
    if (filter.state.has_value()) q.addBindValue(QString::fromLatin1(toString(*filter.state)));
    if (!filter.searchText.empty()) {
        QString escaped = QString::fromStdString(filter.searchText);
        escaped.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
        escaped.replace(QLatin1Char('%'), QStringLiteral("\\%"));
        escaped.replace(QLatin1Char('_'), QStringLiteral("\\_"));
        const QString like = QStringLiteral("%") + escaped + QStringLiteral("%");
        q.addBindValue(like);
        q.addBindValue(like);
        q.addBindValue(like);
    }
    q.addBindValue(std::clamp(filter.limit, 1, 5000));
    if (!q.exec()) return out;

    while (q.next()) {
        out.push_back(readRunSummaryRow(q));
    }
    return out;
}

} // namespace ct::acq
