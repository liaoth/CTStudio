#include "StationRecipeStore.h"
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QUuid>

namespace ct::acq {
namespace {
class Database {
    QString name_=QUuid::createUuid().toString();
public:
    QSqlDatabase db=QSqlDatabase::addDatabase("QSQLITE",name_);
    bool open(const QString &project) {
        if (!QDir::isAbsolutePath(project) || !QDir().mkpath(project)) return false;
        db.setDatabaseName(QDir(project).filePath("ctstudio.db"));
        db.setConnectOptions("QSQLITE_BUSY_TIMEOUT=3000");
        if (!db.open()) return false;
        QSqlQuery q(db);
        return q.exec("CREATE TABLE IF NOT EXISTS station_run_v1("
                      "run_id TEXT PRIMARY KEY,scope TEXT NOT NULL,scan TEXT NOT NULL,"
                      "revision INTEGER NOT NULL,helical INTEGER NOT NULL)") &&
               q.exec("CREATE TABLE IF NOT EXISTS station_recipe_v1("
                      "scope TEXT NOT NULL,revision INTEGER NOT NULL,params BLOB NOT NULL,"
                      "run_id TEXT NOT NULL UNIQUE,created TEXT DEFAULT CURRENT_TIMESTAMP,"
                      "PRIMARY KEY(scope,revision))") &&
               q.exec("BEGIN IMMEDIATE");
    }
    ~Database() {
        if (db.isOpen()) db.close();
        db={};
        QSqlDatabase::removeDatabase(name_);
    }
};

QByteArray encode(const QJsonObject &o) {
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}
}

bool validRecipeParams(const QJsonObject &p,bool helical) {
    const int filter=p["filter"].toInt(-1),radius=p["radius"].toInt(-1);
    const double strength=p["strength"].toDouble(-1),quadratic=p["quadratic"].toDouble(-1);
    return p.size()==5 && filter>=0 && filter<=4 && (!helical || filter==0) &&
           p["ring"].isBool() && radius>=3 && radius<=51 && radius%2==1 &&
           strength>=0.05 && strength<=1 && quadratic>=0 && quadratic<=1;
}

QJsonObject bindStationRecipe(const QString &project,const QString &runId,const QJsonObject &recipe) {
    const auto scan=recipe["recipeId"].toString();
    const bool helical=recipe["scanPattern"]=="Helical";
    if (runId.isEmpty() || scan.isEmpty()) return {};
    const auto key=QJsonDocument(QJsonArray{scan,recipe["pair"],recipe["detectorModeId"],
                                            recipe["scanPattern"]}).toJson(QJsonDocument::Compact);
    const auto scope=QString::fromLatin1(QCryptographicHash::hash(key,QCryptographicHash::Sha256).toHex());
    Database conn;
    if (!conn.open(project)) return {};
    QSqlQuery q(conn.db);
    q.prepare("SELECT revision,params FROM station_recipe_v1 WHERE scope=? ORDER BY revision DESC LIMIT 1");
    q.addBindValue(scope);
    if (!q.exec()) return {};
    int revision=0;
    QJsonObject params{{"filter",0},{"ring",false},{"radius",11},{"strength",0.5},{"quadratic",0}};
    if (q.next()) {
        revision=q.value(0).toInt();
        params=QJsonDocument::fromJson(q.value(1).toByteArray()).object();
        if (revision<=0 || !validRecipeParams(params,helical)) return {};
    }
    q.finish();
    q.prepare("INSERT INTO station_run_v1(run_id,scope,scan,revision,helical) VALUES(?,?,?,?,?)");
    for (const auto &v:QVariantList{runId,scope,scan,revision,int(helical)}) q.addBindValue(v);
    if (!q.exec() || !q.exec("COMMIT")) return {};
    return {{"schemaVersion",1},{"sourceRunId",runId},{"scanRecipeId",scan},{"reconRecipeId",scope},
            {"baseReconRecipeVersion",revision},{"params",params}};
}

RecipeReceipt acceptStationRecipe(const QString &project,const QJsonObject &patch) {
    const auto run=patch["sourceRunId"].toString();
    const auto scope=patch["reconRecipeId"].toString();
    const int base=patch["baseReconRecipeVersion"].toInt(-1);
    const auto params=patch["params"].toObject();
    if (patch.size()!=6 || patch["schemaVersion"].toInt()!=1 || run.isEmpty() ||
        scope.size()!=64 || base<0 || base>=1000000000) return RecipeReceipt::Rejected;
    Database conn;
    if (!conn.open(project)) return RecipeReceipt::Unavailable;
    QSqlQuery q(conn.db);
    q.prepare("SELECT helical FROM station_run_v1 WHERE run_id=? AND scope=? AND scan=? AND revision=?");
    for (const auto &v:QVariantList{run,scope,patch["scanRecipeId"].toString(),base}) q.addBindValue(v);
    if (!q.exec()) return RecipeReceipt::Unavailable;
    if (!q.next() || !validRecipeParams(params,q.value(0).toBool())) return RecipeReceipt::Rejected;
    q.finish();
    q.prepare("SELECT run_id,params FROM station_recipe_v1 WHERE scope=? AND revision=?");
    q.addBindValue(scope);
    q.addBindValue(base+1);
    if (!q.exec()) return RecipeReceipt::Unavailable;
    const auto bytes=encode(params);
    if (q.next())
        return q.value(0).toString()==run && q.value(1).toByteArray()==bytes?
               RecipeReceipt::Duplicate:RecipeReceipt::Conflict;
    q.finish();
    q.prepare("INSERT INTO station_recipe_v1(scope,revision,params,run_id) VALUES(?,?,?,?)");
    for (const auto &v:QVariantList{scope,base+1,bytes,run}) q.addBindValue(v);
    if (!q.exec() || !q.exec("COMMIT")) return RecipeReceipt::Unavailable;
    return RecipeReceipt::Applied;
}
} // namespace ct::acq
