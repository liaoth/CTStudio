#pragma once
#include "AppSettingsTypes.h"
#include <workbench/WorkbenchContext.h>
#include <QObject>
#include <atomic>
#include <memory>
#include <functional>

class QApplication;
class QSystemTrayIcon;
namespace workbench { class WorkbenchShell; }
namespace ct { class ImageModule; }
namespace ct::security { class UserAuthService; }

namespace ct::station {
class WorkstationModule final : public QObject, public workbench::IWorkbenchModule {
public:
    WorkstationModule(workbench::WorkbenchShell &,security::UserAuthService &,WorkstationSettings,
                      QString deployment,bool preview=false);
    ~WorkstationModule() override;
    QString moduleId() const override { return "ct.station"; }
    void registerWith(workbench::WorkbenchContext &) override;
    bool registered() const;
    void start(std::function<QString()> projectRoot={});
    void renderPreview(const QJsonObject &data);
    void showPreviewFixture(const QImage &pixels);
    bool stopWhenIdle(std::function<void()> onReady);
private:
    struct State;
    std::unique_ptr<State> d;
};

class DesktopTray {
public:
    DesktopTray(workbench::WorkbenchShell &,ImageModule &,bool enabled);
    ~DesktopTray();
    QSystemTrayIcon *icon() const;
    std::atomic_bool explicitQuit{false};
private:
    struct State;
    std::unique_ptr<State> d;
};
void applyDefaultStationPanels(workbench::WorkbenchShell &,const WorkstationSettings &);
int captureStationWindows(QApplication &,workbench::WorkbenchShell &,WorkstationModule &,
                          const WorkstationSettings &,const QString &);
int captureStationHome(QApplication &,workbench::WorkbenchShell &,const WorkstationSettings &,const QString &);
int snapshotWorkstation(QApplication &,const QString &directory,bool online=true);
int reconstructionDesktop(QApplication &,const QString &,const WorkstationSettings &,
                          const QStringList &images,bool noRestore,const QString &preview={});
} // namespace ct::station
