"""Read-only pre-push checks. Prints paths, never matching secret values."""
from pathlib import Path
import json
import re
import subprocess
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
raw = subprocess.check_output(["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"], cwd=ROOT)
files = sorted({p for p in raw.decode("utf-8").split("\0") if p and (ROOT / p).is_file()})
errors = []
secret = re.compile(r"gh[pousr]_[A-Za-z0-9]{25,}|github_pat_[A-Za-z0-9_]{30,}|-----BEGIN (?:RSA |OPENSSH |EC )?PRIVATE KEY-----|[0-9]{8,12}:[A-Za-z0-9_-]{35}")
for name in files:
    path = ROOT / name
    parts = Path(name).parts
    if "out" in parts or "build" in parts or name.startswith("design/screenshots/"):
        errors.append(f"generated file: {name}")
    if path.stat().st_size >= 50 * 1024 * 1024:
        errors.append(f"oversized Git blob: {name}")
    if path.suffix.lower() in {".dll", ".exe", ".pdb", ".tlb", ".lib"}:
        errors.append(f"binary/SDK artifact: {name}")
    if path.suffix.lower() in {".png", ".jpg", ".ico"}:
        continue
    try:
        text = path.read_text(encoding="utf-8-sig")
    except UnicodeError:
        continue
    if secret.search(text):
        errors.append(f"possible embedded credential: {name}")
    if path.suffix == ".md" and not name.startswith("third_party/"):
        prose = re.sub(r"```.*?```", "", text, flags=re.S)
        for match in re.finditer(r"(?<!!)\[[^\]\n]+\]\(([^)]+)\)", prose):
            link = match.group(1).strip("<>").split("#")[0]
            if not link or re.match(r"(?:[a-zA-Z][a-zA-Z0-9+.-]*:|/)", link):
                continue
            if not (path.parent / link).exists():
                errors.append(f"missing Markdown target: {name} -> {link}")
legacy_fluent = [p for p in files if p.startswith("resources/icons/fluent/")]
if legacy_fluent:
    errors.append(f"legacy uncurated Fluent SVG files still tracked ({len(legacy_fluent)}); run tools/sync-fluent-icons.py and remove resources/icons/fluent/")
curated_dir = ROOT / "resources/icons/curated"
if not (curated_dir / "UPSTREAM.json").is_file():
    errors.append("curated Fluent UPSTREAM.json is missing")
else:
    meta = json.loads((curated_dir / "UPSTREAM.json").read_text(encoding="utf-8"))
    svg_count = sum(1 for p in files if p.startswith("resources/icons/curated/") and p.endswith(".svg"))
    if svg_count != meta["svgCount"]:
        errors.append(f"Curated Fluent SVG count {svg_count}, expected {meta['svgCount']}")
    if svg_count > 500:
        errors.append(f"Curated Fluent SVG count {svg_count} exceeds 500 budget")
if not (curated_dir / "LICENSE").is_file():
    errors.append("Curated Fluent LICENSE is missing")

migrated_i18n_files = [
    "workbench/widgets/WorkbenchShell.cpp",
    "workbench/widgets/WorkbenchShellDocuments.cpp",
    "workbench/widgets/TaskProgressController.cpp",
    "workbench/widgets/CommandSearch.cpp",
    "workbench/widgets/DockKeyboardNavigator.cpp",
    "workbench/widgets/LayoutPersistenceCoordinator.cpp",
    "src/modules/RibbonBuilder.cpp",
    "src/ui/components/SafetyStatusBanner.cpp",
    "src/ui/dialogs/LoginDialog.cpp",
    "src/ui/dialogs/RawImportDialog.cpp",
    "src/ui/dialogs/ImageSaveDialog.cpp",
    "src/ui/dialogs/UnsavedDocumentsDialog.cpp",
    "src/ui/theme/ThemeManager.cpp",
    "src/ui/components/FileExplorerPanel.cpp",
    "src/ui/components/AcquisitionControlPanel.cpp",
    "src/ui/components/StatusPanelsInternal.h",
    "src/ui/windows/ImageWindow.h",
    "src/ui/windows/ImageWindow.cpp",
    "src/ui/windows/ImageWindowProcessingCoordinator.cpp",
    "src/ui/windows/ImageWindowToolbarController.cpp",
    "src/ui/windows/SplashScreen.cpp",
    "src/ui/components/ImageCanvas.cpp",
    "src/ui/components/ImageCanvasOverlayPainter.cpp",
    "src/ui/components/ImageViewportController.cpp",
    "src/ui/components/LogPanel.cpp",
    "src/ui/components/SourceControlPanel.cpp",
    "src/ui/components/DetectorAuxPanel.cpp",
    "src/ui/dialogs/Varex4343Dialog.cpp",
    "src/ui/dialogs/XRayWorXDialog.cpp",
    "src/ui/dialogs/UserManualDialog.cpp",
    "src/ui/components/MotionControlPanel.cpp",
    "src/modules/ImageModule.cpp",
    "src/modules/ImageModuleCloseGuard.cpp",
    "src/modules/DeviceModule.cpp",
    "src/modules/LogAndSettingsModules.cpp",
    "src/ui/components/EmptyWorkspaceGuideWidget.cpp",
    "src/ui/components/SaveQueuePanel.cpp",
    "src/ui/windows/DeviceManagementPage.cpp",
    "src/ui/components/AsyncPanelCommand.h",
    "src/ui/dialogs/DetectorImagePage.cpp",
    "src/ui/dialogs/DeviceCenterHelpers.h",
    "src/ui/dialogs/SettingsDialog.cpp",
    "src/ui/dialogs/SettingsDialogInternal.h",
    "src/ui/dialogs/SettingsGeneralPages.cpp",
    "src/ui/dialogs/SettingsImagingPages.cpp",
    "src/ui/dialogs/SettingsSystemPages.cpp",
    "src/ui/dialogs/AutoExposureDialog.cpp",
    "src/ui/dialogs/DisplayAnalysisDialogs.cpp",
    "src/ui/dialogs/ImageToolDialogs.cpp",
    "src/ui/dialogs/CalibrationAndFftDialogs.cpp",
    "src/ui/dialogs/RecipeAndMultiImageDialogs.cpp",
    "src/processing/FilterAlgorithmHelpers.h",
    "src/TestImages.cpp",
]
cjk_in_qstr = re.compile(
    r'(?:QStringLiteral|setText|setPlaceholderText|addItem|addItems|addAction)\s*\(\s*(?:\{[^}\n]*)?"[^"\n]*[\u4e00-\u9fff][^"\n]*"'
)
for rel in migrated_i18n_files:
    p = ROOT / rel
    if not p.is_file():
        errors.append(f"migrated i18n file missing: {rel}")
        continue
    src = p.read_text(encoding="utf-8-sig")
    stripped = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    stripped = re.sub(r"//[^\n]*", "", stripped)
    m = cjk_in_qstr.search(stripped)
    if m:
        errors.append(f"bare CJK QStringLiteral in migrated UI file {rel}: {m.group(0)}")

for ts_rel in [
    "translations/workbenchkit_zh_CN.ts",
    "translations/workbenchkit_en_US.ts",
    "translations/ctstudio_zh_CN.ts",
    "translations/ctstudio_en_US.ts",
]:
    ts_path = ROOT / ts_rel
    if not ts_path.is_file():
        errors.append(f"missing translation catalog: {ts_rel}")
    else:
        try:
            ET.parse(ts_path)
        except ET.ParseError as exc:
            errors.append(f"malformed Qt .ts XML {ts_rel}: {exc}")

if not (ROOT / "docs/ARCHITECTURE_GUARDRAILS.md").is_file():
    errors.append("missing permanent docs/ARCHITECTURE_GUARDRAILS.md")

widget_inc_re = re.compile(
    r'#include\s*[<"](?:QtWidgets(?:/[^>"]+)?|Q(?:Widget|Dialog|Application|MessageBox|MainWindow|'
    r'Label|PushButton|AbstractButton|ToolButton|CheckBox|RadioButton|Layout|BoxLayout|VBoxLayout|'
    r'HBoxLayout|GridLayout|FormLayout|StackedLayout|StackedWidget|FileDialog|InputDialog|'
    r'ColorDialog|FontDialog|ProgressDialog|Frame|ComboBox|SpinBox|DoubleSpinBox|LineEdit|'
    r'TextEdit|PlainTextEdit|TextBrowser|ToolBar|MenuBar|Menu|StatusBar|DockWidget|TreeView|'
    r'TreeWidget|TableView|TableWidget|ListView|ListWidget|AbstractItemView|HeaderView|'
    r'ScrollArea|Splitter|TabWidget|TabBar|GroupBox|Slider|ProgressBar|GraphicsView|'
    r'GraphicsScene|GraphicsItem|OpenGLWidget|Style|ProxyStyle|DialogButtonBox|SystemTrayIcon|'
    r'Completer|ToolTip|WhatsThis)(?:\.h)?)[>"]'
)
ct_in_workbench_re = re.compile(
    r'\bct::|#include\s*[<"](?:(?:ui|modules|imaging|acquisition|processing|io|devices|security|plugins|diagnostics)/|'
    r'(?:AppSettings|CtModules|NotificationManager|TestImages|ImageHistoryStack)\.h)'
)
widget_free_prefixes = (
    "src/imaging/",
    "src/io/",
    "src/processing/",
    "src/acquisition/",
    "src/security/",
    "src/plugins/",
    "src/diagnostics/",
    "devices/",
    "workbench/core/",
)
for rel in files:
    if not rel.endswith((".h", ".hpp", ".cpp", ".cc", ".cu", ".cuh")):
        continue
    if rel.startswith(widget_free_prefixes) or rel.startswith(("workbench/", "include/workbench/")):
        src = (ROOT / rel).read_text(encoding="utf-8-sig", errors="replace")
        stripped = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
        stripped = re.sub(r"//[^\n]*", "", stripped)
        if rel.startswith(widget_free_prefixes) and widget_inc_re.search(stripped):
            errors.append(f"architecture boundary violation: QWidget include in widget-free layer {rel}")
        if rel.startswith(("workbench/", "include/workbench/")) and ct_in_workbench_re.search(stripped):
            errors.append(f"architecture boundary violation: CTStudio dependency leaked into WorkbenchKit {rel}")

if errors:
    print("\n".join(errors))
    raise SystemExit(1)
print(f"Repository checks passed: {len(files)} files, {svg_count} curated Fluent SVGs; links, credential patterns and artifact boundaries OK.")
