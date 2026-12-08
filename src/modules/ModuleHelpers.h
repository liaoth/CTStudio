#pragma once

#include "acquisition/AcquisitionRuntime.h"

#include <workbench/WorkbenchShell.h>

#include <QString>
#include <QWidget>

#include <functional>

class QAction;
class QKeySequence;

namespace ct::pages {
inline constexpr const char *kFile = "page.file";
inline constexpr const char *kImage = "page.image";
inline constexpr const char *kEnhance = "page.enhance";
inline constexpr const char *kRestore = "page.restore";
inline constexpr const char *kMeasure = "page.measure";
inline constexpr const char *kWorkspace = "page.workspace";
inline constexpr const char *kDevice = "page.device";
inline constexpr const char *kSettings = "page.settings";
} // namespace ct::pages

namespace ct::detail {

QAction *makeModuleAction(QWidget *owner, const QString &text, const QString &icon,
                          const QKeySequence &shortcut = {});

void reportModuleStatus(workbench::WorkbenchShell &shell, const QString &message,
                        bool error = false);

QString friendlyPairShort(acq::PairId pair);

QString friendlySysStateShort(acq::SystemState st, QString *outVisualState = nullptr);

void updateHardwareStatusPills(workbench::WorkbenchShell &shell,
                               acq::AcquisitionRuntime &rt);

class LazyPanelHost final : public QWidget {
public:
    explicit LazyPanelHost(std::function<void()> ensureFn, QWidget *parent = nullptr);
    void setHostedWidget(QWidget *w);
    void ensureInitialized();

protected:
    void showEvent(QShowEvent *ev) override;

private:
    std::function<void()> ensureFn_;
    QWidget *hosted_ = nullptr;
};

} // namespace ct::detail
