#include "ui/layouts/WorkspaceLayout.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <workbench/Services.h>

#include <QCoreApplication>
#include <QObject>
#include <QWidget>

namespace ct::ui {

workbench::ApplicationInfo WorkspaceLayout::createApplicationInfo() {
    const bool initialDark = ThemeManager::instance().isDark();
    const QColor initialAccent = ThemeManager::instance().tokens(initialDark).accent;
    return workbench::ApplicationInfo{
        QStringLiteral("ctstudio"),
        QStringLiteral("CTStudio"),
        QStringLiteral("CTStudio"),
        QStringLiteral("1.0.0"),
        {},
        initialAccent.name(QColor::HexRgb),
        QStringLiteral(":/icons/fluent")
    };
}

void WorkspaceLayout::syncShellAppearance(workbench::WorkbenchShell &shell, bool dark) {
    auto &tm = ThemeManager::instance();
    const int rawMode = tm.mode();
    // High-contrast mode forces effectiveDark()=true even when rawMode==1 (Light),
    // so respect effective `dark` first before falling back to rawMode==1 (P2).
    const auto targetMode =
        dark ? workbench::ThemeMode::Dark
             : (rawMode == 1 ? workbench::ThemeMode::Light : workbench::ThemeMode::System);
    const QColor targetAccent = tm.tokens(dark).accent;
    shell.appearance().setAppearance(targetMode, targetAccent);
    shell.setRibbonStyleSheet(tm.ribbonStyleSheet());
    shell.setDockStyleSheet(tm.dockStyleSheet());
}

void WorkspaceLayout::applyChromeIcons(workbench::WorkbenchShell &shell) {
    auto &icons = IconManager::instance();
    const bool dark = ThemeManager::instance().isDark();
    shell.setChromeIcons({
        QIcon(QStringLiteral(":/ct/ctstudio.ico")),
        icons.icon(QStringLiteral("search"), 18),
        icons.icon(QStringLiteral("add"), 18),
        icons.icon(QStringLiteral("pin_16_regular.svg"), 14),
        icons.icon(QStringLiteral("pin_16_filled.svg"), 14),
        QIcon(dark ? QStringLiteral(":/ct/icons/chevron-up-light.svg")
                   : QStringLiteral(":/ct/icons/chevron-up-dark.svg")),
        QIcon(dark ? QStringLiteral(":/ct/icons/chevron-down-light.svg")
                   : QStringLiteral(":/ct/icons/chevron-down-dark.svg"))
    });
}

void WorkspaceLayout::bindShellThemeAndChrome(workbench::WorkbenchShell &shell) {
    shell.setHostManagesAppTheme(true);
    shell.setInterfaceScale(AppSettings::instance().fontScale());

    const bool initialDark = ThemeManager::instance().isDark();
    syncShellAppearance(shell, initialDark);
    applyChromeIcons(shell);

    QObject::connect(&ct::theme::Events::instance(), &ct::theme::Events::changed,
                     shell.window(),
                     [&shell](bool dark) {
                         syncShellAppearance(shell, dark);
                         shell.setInterfaceScale(AppSettings::instance().fontScale());
                         applyChromeIcons(shell);
                     });
}

void WorkspaceLayout::presentMainWindow(workbench::WorkbenchShell &shell,
                                        bool forceNormalWindow) {
    if (!shell.window()) return;
    if (forceNormalWindow || !AppSettings::instance().maximizeOnStartup()) {
        shell.window()->show();
    } else {
        shell.window()->showMaximized();
    }
}

} // namespace ct::ui
