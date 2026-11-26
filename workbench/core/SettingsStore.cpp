#include <workbench/SettingsStore.h>

#include <QDir>
#include <QSettings>
#include <QStandardPaths>

#include <stdexcept>

namespace workbench {

namespace {
bool validSegment(const QString &text) {
    if (text.isEmpty() || text == QLatin1String(".") ||
        text == QLatin1String("..")) return false;
    for (const QChar ch : text) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('_') &&
            ch != QLatin1Char('-') && ch != QLatin1Char('.')) return false;
    }
    return true;
}
} // namespace

bool ApplicationInfo::isValid() const {
    return validSegment(organizationId) && validSegment(applicationId) &&
           !displayName.trimmed().isEmpty();
}

QString SettingsStore::checkedSegment(const QString &segment) {
    if (!validSegment(segment))
        throw std::invalid_argument("Invalid workbench settings segment");
    return segment;
}

SettingsStore::SettingsStore(ApplicationInfo info, QString baseDirectory)
    : info_(std::move(info)) {
    if (!info_.isValid())
        throw std::invalid_argument("Invalid workbench application identity");
    if (baseDirectory.isEmpty())
        baseDirectory = QStandardPaths::writableLocation(
            QStandardPaths::GenericConfigLocation);
    if (baseDirectory.isEmpty()) baseDirectory = QDir::homePath();
    storageDirectory_ = QDir(baseDirectory).filePath(
        QStringLiteral("WorkbenchKit/%1/%2/v1")
            .arg(info_.organizationId, info_.applicationId));
    if (!QDir().mkpath(storageDirectory_))
        throw std::runtime_error("Cannot create workbench settings directory");
    filePath_ = QDir(storageDirectory_).filePath(QStringLiteral("settings.ini"));
    settings_ = std::make_unique<QSettings>(filePath_, QSettings::IniFormat);
}

SettingsStore::~SettingsStore() = default;

QVariant SettingsStore::value(const QString &moduleId, const QString &key,
                              const QVariant &fallback) const {
    return settings_->value(checkedSegment(moduleId) + QLatin1Char('/') +
                            checkedSegment(key), fallback);
}

void SettingsStore::setValue(const QString &moduleId, const QString &key,
                             const QVariant &value) {
    settings_->setValue(checkedSegment(moduleId) + QLatin1Char('/') +
                        checkedSegment(key), value);
}

void SettingsStore::removeModule(const QString &moduleId) {
    settings_->remove(checkedSegment(moduleId));
}

void SettingsStore::clear() { settings_->clear(); }
void SettingsStore::sync() { settings_->sync(); }

} // namespace workbench
