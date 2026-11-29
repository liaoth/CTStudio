#pragma once

// Centralized shell appearance, Fluent chrome icon binding, and startup
// presentation orchestration for CTStudio's WorkbenchShell.

#include <workbench/WorkbenchShell.h>

namespace ct::ui {

class WorkspaceLayout final {
public:
    // Build ApplicationInfo populated with active accent color & local Fluent SVG root.
    static workbench::ApplicationInfo createApplicationInfo();

    // Sync shell appearance (Dark/Light/CoolBreeze/HighContrast), Ribbon QSS,
    // DPI interface scale, and Fluent chrome icons, and subscribe to future theme changes.
    static void bindShellThemeAndChrome(workbench::WorkbenchShell &shell);

    // Push current ThemeManager appearance & Ribbon stylesheet onto shell.
    static void syncShellAppearance(workbench::WorkbenchShell &shell, bool dark);

    // Apply Fluent SVG icons to shell title bar, search box, empty host '+' and pin buttons.
    static void applyChromeIcons(workbench::WorkbenchShell &shell);

    // Show shell maximized (default) or normal window depending on settings/snapshot flag.
    static void presentMainWindow(workbench::WorkbenchShell &shell,
                                  bool forceNormalWindow = false);
};

} // namespace ct::ui
