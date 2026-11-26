# WorkbenchKit 1.0

WorkbenchKit is an installable C++20 / Qt 6 Widgets framework for a Ribbon
desktop window with two isolated docking managers. The outer manager contains
tool panels and a protected central document host. Documents live in the inner
manager; they cannot be dropped into tool-panel tabs. Windows is the supported
deployment target for this first release. Extensions are compiled into the
application, not discovered as runtime plugins.

## Packages and ownership

| Target | Public headers | Responsibility |
| --- | --- | --- |
| `WorkbenchKit::Core` | `ApplicationInfo.h`, `SettingsStore.h`, `Logging.h` | App identity, scoped settings, logging facade |
| `WorkbenchKit::Widgets` | `WorkbenchContext.h`, `WorkbenchShell.h`, `CommandRegistry.h`, `CommandSearch.h`, `DocumentHost.h`, `DockLayout.h`, `Services.h` | Ribbon, document/tool docks, command search, appearance, icons and notifications |

Application code supplies `ApplicationInfo` with stable ASCII-compatible
organization and application IDs. Settings and layout are stored under
`QStandardPaths::GenericConfigLocation/WorkbenchKit/<organization>/<application>/v1/`.
Each settings entry also has a module ID. Distinct applications therefore do
not share settings or layouts. CTStudio keeps its existing settings values;
the new `layout.json` starts with the default layout and leaves the old
`workspace.json` untouched.

`WorkbenchShell` owns its window and the two ADS managers. Call `window()->show()`
after registering modules. Register a document type before opening instances.
Its `create` callback owns construction of the content widget and receives
saved JSON; its `save` callback must return only application-specific state.
The shell owns the resulting dock/widget and saves both dock layouts as JSON.
Call `saveLayout()` on shutdown and `restoreLayout()` after registering all
modules. A failed restore returns `false` and fills the optional error string.
The layout format is versioned; consumers should not edit it directly.

`WorkbenchShell` exposes `openDocument`, `closeDocument`, `activateDocument`,
`setDocumentPinned`, `splitDocument`, `splitDocumentRelative`, `floatDocument`,
`dockDocument`, `toggleDocumentFocus`, and `resetToDefaultLayout`.
Pinned tabs stay before unpinned tabs within their group and their order is
saved with the layout. A focus outline follows the active document or tool
pane across both docking managers. Splitting initially gives
the target and new area equal extents; later splitter movement is free and its
result is persisted. Only the inner manager is affected. The protected host
prevents document/tool tab mixing.

Command IDs are stable strings. `addCommand(id, action, page, group)` puts the
same `QAction` into the Ribbon, command registry and search, so shortcuts and
enabled state have a single source of truth. The context assumes ownership of
an unparented action after successful registration. Search is available at
`Ctrl+K` in the title bar. `CommandPlacement` selects large/small commands or
a named menu. `PanelPlacement` groups tool-panel tabs and supplies initial
width/height. Modules can add title-bar quick actions, set status text and
subscribe to document open/close/activation events with a QObject lifetime.
`setChromeIcons(ChromeIcons)` accepts application, search, empty-document and
regular/filled pin icons; absent icons use framework defaults. The shell keeps
a visible status bar with `active`, `count`, `message` and `product` fields.
Modules update a field through `setStatusField(id, text)`; use
`showStatusMessage(text, error, timeout)` for temporary feedback. The shell
lays out a separate title quick toolbar, current document title and centered
search, and scales equal-width window buttons with `setInterfaceScale`.

`Appearance` supports system/light/dark modes and a per-app accent color;
`IconProvider` reads SVG files relative to the app's configured icon root;
`NotificationService` wraps Windows system-tray warnings. Callers should still
show critical errors in the application because OS notifications may be
unavailable. `SettingsPageFactory` creates one widget per dialog opening;
module-specific settings are the module's responsibility. The built-in shell
theme and notification controls preview immediately and roll back on Cancel.

## Build and use from an installed package

With Qt and a matching MSVC toolchain available:

```powershell
cmake --preset windows-msvc-debug
cmake --build --preset windows-msvc-debug --parallel 6
cmake --install out/build/windows-msvc-debug --component Workbench --prefix out/install-workbench-debug
cmake -S out/install-workbench-debug/share/WorkbenchKit/template `
  -B out/build/workbench-example-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_PREFIX_PATH="C:/Qt/6.11.0/msvc2022_64;G:/Codex/CTStudio/out/install-workbench-debug"
cmake --build out/build/workbench-example-debug
```

The installed template contains no CTStudio source path. At runtime add the
installed `bin` and Qt `bin` directories to `PATH`, or deploy their DLLs beside
the app. See `templates/workbench-app/main.cpp` for complete module registration.

## CTStudio boundary

`src/main.cpp` constructs `WorkbenchShell` and registers the CT image, device,
log and settings modules in `src/CtModules.cpp`. The image module's document
callbacks save source descriptors and view state; the shell owns the generic
dock lifecycle and layout. CT image canvas, file I/O, pixel probe, Fluent
icons, settings dialog and read-only device placeholders remain in `src/`.
The previous `ImageWorkspaceManager` is linked only into the compatibility
test target; it is absent from the CTStudio executable.
