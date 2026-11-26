#pragma once

#include "ApplicationInfo.h"
#include "Export.h"

#include <QVariant>

#include <memory>

class QSettings;

namespace workbench {

// A store belongs to one application and keeps each module under its own key.
// The optional base directory makes independent applications easy to test.
class WORKBENCH_CORE_API SettingsStore final {
public:
    explicit SettingsStore(ApplicationInfo info,
                           QString baseDirectory = {});
    ~SettingsStore();

    QVariant value(const QString &moduleId, const QString &key,
                   const QVariant &fallback = {}) const;
    void setValue(const QString &moduleId, const QString &key,
                  const QVariant &value);
    void removeModule(const QString &moduleId);
    void clear();
    void sync();
    QString storageDirectory() const { return storageDirectory_; }
    QString filePath() const { return filePath_; }
    const ApplicationInfo &application() const { return info_; }

private:
    static QString checkedSegment(const QString &segment);
    ApplicationInfo info_;
    QString storageDirectory_;
    QString filePath_;
    std::unique_ptr<QSettings> settings_;
};

} // namespace workbench
