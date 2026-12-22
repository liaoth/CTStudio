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

# Directory-wide bare-CJK gate across all UI / module / WorkbenchKit widget code.
# Any newly added file under these directories is automatically gated on day 1.
# Legacy shrink-only allowlist (must only shrink, never grow).
legacy_bare_cjk_allowlist = {
    "src/ui/dialogs/BatchStudio.cpp",
    "src/ui/dialogs/BatchStudioTabs.cpp",
}
extra_i18n_files = {
    "src/processing/FilterAlgorithmHelpers.h",
    "src/TestImages.cpp",
}
cjk_in_qstr = re.compile(
    r'(?:QStringLiteral|setText|setPlaceholderText|addItem|addItems|addAction)\s*\(\s*(?:\{[^}\n]*)?"[^"\n]*[\u4e00-\u9fff][^"\n]*"'
)
inline_stylesheet_re = re.compile(r'\bsetStyleSheet\s*\(')
inline_stylesheet_allowlist = {
    "src/ui/theme/ThemeManager.cpp",
}
amp_in_mnemonic_widget_re = re.compile(
    r'(?:QPushButton|QCheckBox|QRadioButton|addTab)\s*\([^;\n]*?(?:tr|translate)\s*\([^;\n]*?"([^"\n]*?(?<!&)&(?!&)[^"\n]*?)"'
)
legacy_mnemonic_amp_caps = {
    "src/ui/windows/DeviceManagementPage.cpp": 5,
}
for rel in files:
    if not rel.endswith((".h", ".cpp")):
        continue
    is_ui_tree = rel.startswith(("src/ui/", "src/modules/", "workbench/widgets/"))
    if not (is_ui_tree or rel in extra_i18n_files):
        continue
    src = (ROOT / rel).read_text(encoding="utf-8-sig")
    stripped = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    stripped = re.sub(r"//[^\n]*", "", stripped)
    if rel not in legacy_bare_cjk_allowlist:
        m = cjk_in_qstr.search(stripped)
        if m:
            errors.append(f"bare CJK QStringLiteral in UI/module file {rel}: {m.group(0)}")
    if rel.startswith(("src/ui/", "src/modules/")) and rel not in inline_stylesheet_allowlist:
        if inline_stylesheet_re.search(stripped):
            errors.append(
                f"UI contract violation: inline setStyleSheet() forbidden outside ThemeManager.cpp ({rel})"
            )
    if is_ui_tree:
        amp_hits = amp_in_mnemonic_widget_re.findall(stripped)
        max_allowed = legacy_mnemonic_amp_caps.get(rel, 0)
        if len(amp_hits) > max_allowed:
            errors.append(
                f"UI mnemonic violation: unescaped single '&' in button/checkbox/tab tr() in {rel} "
                f"(found {len(amp_hits)}, max allowed {max_allowed}): {amp_hits[0]!r}"
            )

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

required_governance_docs = [
    "AGENTS.md",
    "docs/README.md",
    "docs/ARCHITECTURE_GUARDRAILS.md",
    "docs/contracts/execution_contract.md",
    "docs/contracts/ui_window_contract.md",
    "docs/contracts/logging_diagnostics_contract.md",
    "docs/contracts/settings_extension_contract.md",
    "docs/contracts/user_manual_contract.md",
    "docs/contracts/reliability_concurrency_contract.md",
    "resources/manual/ctstudio_user_manual_zh_CN.html",
]
for doc_rel in required_governance_docs:
    if not (ROOT / doc_rel).is_file():
        errors.append(f"missing permanent governance/manual file: {doc_rel}")

manual_path = ROOT / "resources/manual/ctstudio_user_manual_zh_CN.html"
if manual_path.is_file():
    manual_text = manual_path.read_text(encoding="utf-8")
    color_match = re.search(r"#[0-9a-fA-F]{3,8}\b|rgba?\s*\(", manual_text)
    if color_match:
        errors.append(
            f"user manual contract violation: hardcoded color {color_match.group(0)!r} in "
            f"resources/manual/ctstudio_user_manual_zh_CN.html (must use @TOKEN@ placeholders)"
        )

# Anti-bloat LOC ratchet for production C++ files under src/ and workbench/.
# New files MUST stay <= 800 LOC; grandfathered files may only shrink (never exceed cap).
MAX_NEW_PROD_LOC = 800
legacy_loc_caps = {
    "src/ui/dialogs/RecipeAndMultiImageDialogs.cpp": 1600,
    "src/ui/dialogs/CalibrationAndFftDialogs.cpp": 1507,
    "src/acquisition/AcquisitionService.cpp": 1447,
    "src/security/UserAuthService.cpp": 1443,
    "src/ui/windows/ImageWindow.cpp": 1394,
    "src/processing/BatchFramePipeline.cpp": 1321,
    "src/plugins/PluginManager.cpp": 1303,
    "src/processing/BatchProcessing.cpp": 1301,
    "src/ui/dialogs/XRayWorXDialog.cpp": 1285,
    "src/processing/DenoisingAlgorithms.cpp": 1267,
    "src/acquisition/VarexD4343Adapter.cpp": 1241,
    "src/ui/components/ImageCanvas.cpp": 1214,
    "src/acquisition/AcquisitionWorkflows.cpp": 1140,
    "src/imaging/ImageProcessingRuntime.cpp": 1135,
    "src/modules/DeviceModule.cpp": 1127,
    "src/ui/windows/ImageWindowProcessingCoordinator.cpp": 1125,
    "src/ui/dialogs/SettingsDialog.cpp": 1120,
    "src/ui/dialogs/Varex4343Dialog.cpp": 1119,
    "src/ui/dialogs/DisplayAnalysisDialogs.cpp": 1109,
    "src/ui/dialogs/BatchStudio.cpp": 1105,
    "src/processing/CalibrationAlgorithms.cpp": 1099,
    "workbench/widgets/WorkbenchShell.cpp": 1079,
    "src/processing/MetrologyFramework.cpp": 1060,
    "src/acquisition/DeviceManagerDevices.cpp": 1056,
    "src/acquisition/RunStore.cpp": 1044,
    "src/acquisition/AcquisitionDatabase.cpp": 1038,
    "src/io/ImageCodecRegistry.cpp": 1025,
    "src/imaging/ImageDocument.cpp": 1024,
    "src/acquisition/DeviceManagerSafety.cpp": 1017,
    "src/ui/dialogs/ImageToolDialogs.cpp": 1008,
    "src/ui/viewport/OpenGLImageViewport.cpp": 969,
    "src/ui/theme/ThemeManager.cpp": 963,
    "src/modules/ImageModule.cpp": 962,
    "src/main.cpp": 912,
    "src/processing/FrequencyAndMultiImage.cpp": 898,
    "src/acquisition/AutoExposureSession.cpp": 873,
    "src/ui/windows/ImageWindowToolbarController.cpp": 868,
    "src/processing/ItkAlgorithms.cpp": 852,
    "src/AppSettings.cpp": 847,
    "src/ui/dialogs/SettingsSystemPages.cpp": 835,
    "src/imaging/DisplayPreparationService.cpp": 818,
    "src/ui/windows/DeviceManagementPage.cpp": 817,
    "src/ui/components/AcquisitionControlPanel.cpp": 815,
    "src/acquisition/DeviceManager.cpp": 809,
    "src/modules/RibbonBuilder.cpp": 802,
}
for rel in files:
    if not rel.startswith(("src/", "workbench/")) or not rel.endswith((".h", ".cpp")):
        continue
    loc = len((ROOT / rel).read_text(encoding="utf-8-sig", errors="replace").splitlines())
    cap = legacy_loc_caps.get(rel, MAX_NEW_PROD_LOC)
    if loc > cap:
        errors.append(
            f"anti-bloat LOC gate failed: {rel} has {loc} lines (cap: {cap}); split by responsibility"
        )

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
