# WorkbenchKit extraction acceptance — 2026-11-26

## Build and package

- MSVC Debug and Release: CTStudio, WorkbenchCore, WorkbenchWidgets and both
  test executables built successfully.
- `cmake --install --component Workbench` installed Core/Widgets DLLs and import
  libraries, the ADS runtime DLL, public headers, CMake package files and the
  independent Notes template in both configurations.
- The installed template was configured and built in a separate CMake build
  tree using `find_package(WorkbenchKit 1.0 CONFIG REQUIRED)`. Both Debug and
  Release `WorkbenchNotes --smoke` returned 0 without CTStudio source headers.

## Automated checks

| Check | Result |
| --- | --- |
| WorkbenchKitTest | 7/7 pass (scoped settings, stable commands, icons/themes, module/document layout, pin/split/focus lifecycle, app isolation, preview rollback) |
| CTStudio ImageWorkspaceTest | 46 cases in each configuration; 45 pass, 1 skipped because this desktop session exposes no readable system clipboard |
| Debug and Release CTest | 2/2 executables pass in each configuration |
| CTStudio `--ui-snapshot` | exit 0; report records 39 PNGs, four-image split, focus, float/redock, saved/restored layout, pinned tab, drag isolation and tool-panel states |

The clipboard integration case now probes the OS clipboard before assertion.
When unavailable, it is skipped; the production action reports copy failure
instead of claiming success. Test log directories are process-isolated so
parallel configurations no longer contend for a rotating log file.

## Visual inspection

- CTStudio `05-four-panes.png`: four visible images, distinct right/bottom
  panels, no black image canvas, focus outline present.
- Installed Notes template: dark at 100% and light at 150% show Ribbon,
  document tab with pin, separate tool panel and command search. The light
  Ribbon tabs and system caption glyphs have readable contrast.

## Scope limits

The framework shell is a working independent application path. CTStudio
currently consumes the extracted core services, command search, document host,
split sizing and focus frame through compatibility adapters. Its existing
`MainWindow` remains the CT-specific composition root; the image workspace,
device placeholders and custom tab presentation have not been rewritten as
`IWorkbenchModule` implementations. UI snapshots are automated desktop
captures; no separate manual 100%/150% operator acceptance was recorded.
