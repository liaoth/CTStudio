# CTStudio code review — 2026-11-26

> 历史记录：旧模块路径与当时测试数量不代表当前结构。当前依据见[文档入口](README.md)与[项目现状](PROJECT_STATUS.md)。

Scope: application sources, public headers, build and packaging rules, persistence,
tests, and runtime resources. The Fluent SVG catalogue was checked as a packaged
resource, not reviewed icon by icon. This review is the baseline for WorkbenchKit.

## Findings

| Priority | Finding | Evidence | Required change |
| --- | --- | --- | --- |
| P1 | The application window owns unrelated shell and CT behavior in one class. Its ~92 KB implementation builds ADS, Ribbon, actions, device panels, image commands, theme, settings and UI snapshots. A second product cannot reuse the shell without inheriting image behavior. | `src/MainWindow.cpp`, `src/MainWindow.h` | Extract a configurable shell and module registration boundary; leave CT composition in the application. |
| P1 | `ImageWorkspaceManager` combines generic dock lifecycle, pin/focus/layout management with image loading, saving, sample creation and JSON serialization. | `src/ImageWorkspaceManager.h`, `src/ImageWorkspaceManager.cpp` | Move document lifecycle and dock rules into a generic workspace; keep image sources and view state in the CT module. |
| P1 | Settings and theme are process-wide singletons. Settings keys, paths and notification identity assume one CTStudio instance; independently developed applications or modules can collide. | `src/AppSettings.cpp`, `src/Theme.cpp`, `src/NotificationManager.cpp` | Introduce app identity and module-scoped settings; inject appearance and notification configuration. |
| P2 | Search indexes actions by their mutable display text and stores raw `QAction*` in model data. This cannot provide stable command identity and becomes unsafe if a registered action is removed while results remain open. | `src/CommandSearch.cpp` | Register stable command IDs and resolve actions through guarded pointers at execution time. |
| P2 | The full icon catalogue is copied as 21,847 loose SVG files. The source/version is pinned, but external consumers need a documented resource-root contract and package verification. | `CMakeLists.txt`, `resources/icons/fluent/UPSTREAM.json` | Make resource-root selection configurable and test installed-package lookup. |
| P2 | One test executable carries the shell, document, image, settings and notification checks; the README and acceptance record contain stale test counts. | `CMakeLists.txt`, `tests/ImageWorkspaceTest.cpp`, `README.md`, `docs/ACCEPTANCE.md` | Split framework tests from CT regression tests and regenerate acceptance claims from actual runs. |
| P2 | The clipboard test assumed an interactive Windows clipboard. In a desktop session without one, `setText()` silently fails and the test reports an application regression. Concurrent Debug/Release tests also shared one rotating log directory. | `tests/ImageWorkspaceTest.cpp`, `tests/TestMain.cpp`, `src/ImageWorkspaceManager.cpp` | Probe clipboard availability before the integration assertion, report real copy failures to the UI, and isolate test logs by process. |

## Compatibility surface

Preserve the visible CTStudio commands, keyboard shortcuts, image viewport state,
two-level dock isolation, pinned-tab ordering, and theme behavior. New framework
settings and layout files use an application-specific versioned location. Old
`settings.ini` and `workspace.json` are left intact; migration is intentionally
out of scope by product decision.

## Source and dependency map

| Area | Current owner | Reviewed concern |
| --- | --- | --- |
| `src/main.cpp`, `MainWindow.*`, `SettingsDialog.*` | CTStudio composition | Startup, menus, persisted UX and app-specific confirmations |
| `ImageWorkspaceManager.*`, `ImageWindow.*`, `ImageCanvas.*`, `ImageDropPolicy.*` | CTStudio imaging | Pixel/source state, split and float policy, drag isolation |
| `StatusPanels.*`, `LogPanel.*`, `NotificationManager.*` | CTStudio devices/diagnostics | Read-only placeholders and error feedback |
| `Theme.*`, `IconManager.*`, `StudioDockComponents.*`, `DockFocusFrame.*` | CTStudio presentation | Product-specific purple theme, Fluent glyphs and dock visuals |
| `workbench/core`, `workbench/widgets`, `include/workbench` | WorkbenchKit | App-scoped services, shell, registration and generic document host |
| `tests/ImageWorkspaceTest.cpp`, `tests/WorkbenchKitTest.cpp` | Separate product/framework tests | CT regressions and reusable API contracts |

The external libraries are Qt 6 Widgets/Svg, SARibbon, Qt ADS, QWindowKit,
spdlog and test-only GoogleTest. Their versions and licenses are pinned in
`CMakeLists.txt` and `README.md`. WorkbenchKit does not expose CTStudio headers
in its installed interface. Its two shared libraries and the shared ADS DLL
are installed together. The starter application is built from the installed
package in a separate CMake build tree.

## Residual risks

Migration update (2026-11-26): the product startup now creates `WorkbenchShell`
and registers CT image, device, log and settings modules. The old `MainWindow`
source was removed.

## Follow-up review & performance closure — 2026-11-29

- **Legacy cleanup**: `ImageWorkspaceManager` / `ct_image_workspace` and its
  legacy test target have been retired; all active integration contracts now run
  through `WorkbenchKitTest`, `CtMigrationTest`, `CtAcquisitionTest` (`T01..T25`),
  and `CtImageProcessingTest` (4/4 CTest suites passing).
- **Domain expansion**: Added non-singleton `AcquisitionRuntime` + six hardware
  contract adapters (`ct_acquisition_core` + `devices/*`), OpenCV 4.12 +
  `wavelib` + `EdgesSubPix` 16-bit denoising/metrology (`ct_image_processing`),
  extended CT image codecs (`src/io/CtImageCodec.*`), dockable `FileExplorerPanel`,
  ADS Auto-Hide pins, and the VS 2026 Fluent UI theme system.
- **UI-thread latency & live-acquisition performance audit (closed)**:
  1. Removed 20 Hz synchronous `std::filesystem::create_directories` / `space`
     calls from GUI-thread recipe preflight polling (`AcquisitionService::validateRecipe`
     caches disk checks for UI polling while keeping strict disk checks on `startRun`).
  2. Decoupled 20 Hz live preview frame pull from 5 Hz telemetry panel updates
     during active acquisition, relaxed idle polling to 400–500 ms, and added
     dirty checks across `StatusPanels`, `ImageWindow`, and `WorkbenchShell::setStatusField`.
  3. Replaced full `QTableWidgetItem` destruction/reallocation and `ResizeToContents`
     relayout in `TaskQueuePanel` and `AlarmPanel` with in-place cell diffing.
  4. Eliminated per-frame `QImage` CoW full-buffer detach in `ImageCanvas::updateLiveMono16Frame`,
     cached the 65536-entry W/L LUT and `cv::Mat`, and switched `recomputeStats()` to integer math.
  5. Cached `DockFocusFrame` outline geometry/path (avoiding redundant Win32
     `SetWindowRgn` / `setMask` calls) and restricted `DocumentDropGuard` drag
     probing to dock tab/titlebar/floating origins (zero `findChildren` during
     canvas pan or measurement drags).
  6. Enabled `DontUseCustomDirectoryIcons` and `DontResolveSymlinks` on
     `FileExplorerPanel`'s `QFileSystemModel` to prevent Windows Shell stalls.
