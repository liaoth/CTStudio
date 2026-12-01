# WorkbenchKit 1.0

WorkbenchKit is an installable C++20 / Qt 6 Widgets framework for a Ribbon
desktop window with two isolated docking managers. The outer manager contains
tool panels (with ADS Auto-Hide pin support) and a protected central document
host. Documents live in the inner manager; they cannot be dropped into
tool-panel tabs. Windows is the supported deployment target for this first
release. Extensions are compiled into the application, not discovered as
runtime plugins.

## Packages and ownership

| Target | Public headers | Responsibility |
| --- | --- | --- |
| `WorkbenchKit::Core` | `ApplicationInfo.h`, `SettingsStore.h`, `Logging.h` | App identity, scoped settings, logging facade |
| `WorkbenchKit::Widgets` | `WorkbenchContext.h`, `WorkbenchShell.h`, `CommandRegistry.h`, `CommandSearch.h`, `DocumentHost.h`, `DockLayout.h`, `DockFocusFrame.h`, `Services.h` | Ribbon, document/tool docks, auto-hide, command search, appearance, icons and notifications |

Application code supplies `ApplicationInfo` with stable ASCII-compatible
organization and application IDs. Settings and layout are stored under
`QStandardPaths::GenericConfigLocation/WorkbenchKit/<organization>/<application>/v1/`.
Each settings entry also has a module ID. Distinct applications therefore do
not share settings or layouts.

`WorkbenchShell` owns its window and the two ADS managers. Call `window()->show()`
(or `showMaximized()`) after registering modules. Register a document type before
opening instances. Its `create` callback owns construction of the content widget
and receives saved JSON; its `save` callback must return only application-specific
state. The shell owns the resulting dock/widget and saves both dock layouts as
JSON. Call `saveLayout()` on shutdown and `restoreLayout(onFinished)` after registering all
modules. A failed restore invokes `onFinished(false, error)`.
The layout format is versioned; consumers should not edit it directly.

`WorkbenchShell` exposes `openDocument`, `closeDocument`, `closeDocuments`,
`activateDocument`, `setDocumentPinned`, `splitDocument`, `splitDocumentRelative`,
`floatDocument`, `dockDocument`, `toggleDocumentFocus`, `restoreLayout`,
`resetToDefaultLayout`, `setDocumentCloseGuard`, and `requestClosePrecheck`.
All destructive document-closing paths — single tab `×` (`CustomCloseHandling`),
floating container close (`QEvent::Close` batch interception), batch `closeDocuments`,
`restoreLayout`, `resetToDefaultLayout`, and explicit app-exit pre-checks via
`requestClosePrecheck` — run through the installed asynchronous `DocumentCloseGuard`
before destroying any document widget. If no guard is installed (e.g., default
`templates/workbench-app`), closing proceeds immediately. Canceling or failing
the guard aborts the whole batch without destroying target documents.
Pinned tabs stay before unpinned tabs within their group and their order is
saved with the layout. All outer tool panels have `ads::CDockWidget::DockWidgetPinnable`
enabled so users can auto-hide panels to side bars at any time. Splitting
initially gives the target and new area equal extents; later splitter movement
is free and its result is persisted. Only the inner manager is affected. The
protected host prevents document/tool tab mixing.

## Focus, Drag Isolation & UI Performance Contracts

- **`DockFocusFrame`**: Draws a single 1px accent outline seamlessly around the
  active tab and dock area across both ADS managers. It caches the outline
  geometry key and `QPainterPath`, early-returns when clicking within the
  already focused area, and only recalculates `QPainterPathStroker` / Win32
  `setMask()` when geometry actually changes.
- **`DocumentDropGuard`** (`DockLayout.cpp`): Prevents inner document tabs from
  dropping into outer tool areas. Drag detection activates only when the left
  mouse button press originates on a `CDockWidgetTab`, `CDockAreaTitleBar`, or
  `CFloatingDockContainer`, ensuring zero widget-tree traversal during canvas
  panning, measurement dragging, or scrollbar drags.
- **Dirty-checked status updates**: `WorkbenchShell::setStatusField(id, text)`
  ignores unchanged text so high-frequency status updates never trigger
  spurious `QEvent::LayoutRequest` storms.

## Commands, Appearance & Services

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
`showStatusMessage(text, error, timeout)` for temporary feedback.

`Appearance` supports system/light/dark modes and a per-app accent color
(hosts such as CTStudio can also call `setHostManagesAppTheme(true)` to drive
custom themes such as VS 2026 Dark/Light/Cool Breeze while sharing the shell's
lifecycle). `IconProvider` reads SVG files relative to the app's configured icon
root; `NotificationService` wraps Windows system-tray warnings.

## Build and use from an installed package

With Qt and a matching MSVC toolchain available:

```powershell
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release --parallel 6
cmake --install out/build/windows-msvc-release --component Workbench --prefix out/install-workbench-release
cmake -S out/install-workbench-release/share/WorkbenchKit/template `
  -B out/build/workbench-example-release -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH="C:/Qt/6.11.0/msvc2022_64;G:/Codex/CTStudio/out/install-workbench-release"
cmake --build out/build/workbench-example-release
```

The installed template contains no CTStudio source path. At runtime add the
installed `bin` and Qt `bin` directories to `PATH`, or deploy their DLLs beside
the app. See `templates/workbench-app/main.cpp` for complete module registration.

## CTStudio boundary

`src/main.cpp` constructs `WorkbenchShell` and registers the CT image, device,
log and settings modules in `src/CtModules.cpp`. Domain logic — acquisition
runtime (`ct_acquisition_core`), hardware adapters (`devices/*`), OpenCV
denoising and metrology (`ct_image_processing`), CT codecs (`src/io/`), canvas,
file explorer, floating dialogs, settings and VS 2026 theme — lives completely
outside `WorkbenchKit`. The legacy `ImageWorkspaceManager` / `ct_image_workspace`
target has been retired from the repository.
