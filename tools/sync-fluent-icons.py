"""Extract only curated Fluent UI SVGs referenced by CTStudio into resources/icons/curated."""
from __future__ import annotations

import json
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FLUENT_DIR = ROOT / "resources/icons/fluent"
CURATED_DIR = ROOT / "resources/icons/curated"

SCAN_DIRS = [
    ROOT / "src",
    ROOT / "workbench",
    ROOT / "include",
    ROOT / "resources/themes",
    ROOT / "tests",
]

# Explicit curated whitelist covering dock/theme chrome and Stage 2-5 UI icons.
CURATED_WHITELIST = {
    "add",
    "archive",
    "arrow_reset",
    "arrow_sync",
    "arrow_up",
    "bug",
    "checkmark_circle",
    "chevron_double_right",
    "chevron_down",
    "color",
    "dismiss",
    "document_bullet_list",
    "error_circle",
    "filter",
    "globe",
    "image",
    "key",
    "lock_closed",
    "lock_open",
    "open",
    "people",
    "person",
    "person_swap",
    "pin",
    "pin_16_filled.svg",
    "pin_16_regular.svg",
    "pin_20_filled.svg",
    "pin_20_regular.svg",
    "play",
    "plug_connected",
    "plug_disconnected",
    "puzzle_piece",
    "search",
    "settings",
    "shield",
    "sign_out",
    "stop",
    "subtract",
    "warning",
}

QSTRING_RE = re.compile(r'QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\)')
# Exclude internal state/property/theme/mode words that are never icon identifiers
# unless matched explicitly in icon call sites or CURATED_WHITELIST.
# Internal state/property/theme/mode words that match unrelated Fluent icon filenames.
IGNORED_NON_ICON_LITERALS = {
    "badge",
    "idle",
    "pair",
    "ready",
    "sim",
    "steps",
    "tab",
    "warn",
    "xray",
}

ICON_CALL_PATTERNS = [
    re.compile(r'IconManager::instance\(\)\.(?:bind|icon|hasIcon|findPath)\([^;]*?QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\)'),
    re.compile(r'addIconAction\([^;]*?QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\s*\)', re.S),
    re.compile(r'addToolModeBtn\([^;]*?QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\s*\)', re.S),
    re.compile(r'addPage\([^;]*?QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\s*\)', re.S),
    re.compile(r'registerAction\([^;]*?QStringLiteral\("[^"]+"\)\s*,\s*QStringLiteral\("[^"]+"\)\s*,\s*QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\)', re.S),
    re.compile(r'action\([^;]*?,\s*QStringLiteral\("([a-z0-9_]+(?:\.svg)?)"\)', re.S),
]

SIZES = (16, 20, 24)


def collect_tokens(source_dir: Path) -> set[str]:
    tokens = set(CURATED_WHITELIST)
    available = {p.name for p in source_dir.glob("*.svg")}
    for base in SCAN_DIRS:
        if not base.exists():
            continue
        for path in base.rglob("*"):
            if not path.is_file():
                continue
            if path.suffix.lower() not in {".cpp", ".cc", ".cxx", ".h", ".hpp", ".qss", ".qrc"}:
                continue
            text = path.read_text(encoding="utf-8", errors="ignore")
            for pat in ICON_CALL_PATTERNS:
                for m in pat.finditer(text):
                    tokens.add(m.group(1))
            for m in QSTRING_RE.finditer(text):
                tok = m.group(1)
                if tok in IGNORED_NON_ICON_LITERALS:
                    continue
                if tok in available or any(f"{tok}_{s}_regular.svg" in available for s in SIZES) or f"{tok}.svg" in available:
                    tokens.add(tok)
            for m in re.finditer(r'([a-z0-9_]+\.svg)', text):
                tok = m.group(1)
                if tok in available:
                    tokens.add(tok)
            for m in re.finditer(r'\{QStringLiteral\("[^"]+"\)\s*,\s*QStringLiteral\("([a-z0-9_]+)"\)\}', text):
                tokens.add(m.group(1))
    return tokens


def resolve_files(tokens: set[str], source_dir: Path) -> tuple[set[str], list[str]]:
    selected: set[str] = set()
    unresolved: list[str] = []
    for tok in sorted(tokens):
        if tok.endswith(".svg"):
            if (source_dir / tok).is_file():
                selected.add(tok)
            else:
                unresolved.append(tok)
            continue
        matched_any = False
        for size in SIZES:
            candidate = f"{tok}_{size}_regular.svg"
            if (source_dir / candidate).is_file():
                selected.add(candidate)
                matched_any = True
        plain = f"{tok}.svg"
        if (source_dir / plain).is_file():
            selected.add(plain)
            matched_any = True
        color_plain = f"{tok}_color.svg"
        if (source_dir / color_plain).is_file():
            selected.add(color_plain)
            matched_any = True
        if not matched_any:
            unresolved.append(tok)
    return selected, unresolved


def main() -> int:
    source_dir = FLUENT_DIR if (FLUENT_DIR / "UPSTREAM.json").is_file() else CURATED_DIR
    upstream_meta = json.loads((source_dir / "UPSTREAM.json").read_text(encoding="utf-8"))
    tokens = collect_tokens(source_dir)
    selected, unresolved = resolve_files(tokens, source_dir)
    if not selected:
        raise SystemExit("No SVG icons matched!")

    CURATED_DIR.mkdir(parents=True, exist_ok=True)
    # Stage into memory/clean target
    existing_svgs = list(CURATED_DIR.glob("*.svg"))
    if source_dir != CURATED_DIR:
        for old in existing_svgs:
            old.unlink()
        for name in sorted(selected):
            shutil.copy2(source_dir / name, CURATED_DIR / name)
        shutil.copy2(source_dir / "LICENSE", CURATED_DIR / "LICENSE")
    else:
        for old in existing_svgs:
            if old.name not in selected:
                old.unlink()

    curated_meta = {
        "repository": upstream_meta.get("repository", "https://github.com/microsoft/fluentui-system-icons.git"),
        "package": upstream_meta.get("package", "@fluentui/svg-icons"),
        "version": upstream_meta.get("version", "1.1.347"),
        "archiveIntegrity": upstream_meta.get("archiveIntegrity", ""),
        "license": upstream_meta.get("license", "MIT; see LICENSE"),
        "curatedFromCount": upstream_meta.get("curatedFromCount", upstream_meta.get("svgCount", 21847)),
        "svgCount": len(selected),
        "tokens": sorted(tokens),
        "files": sorted(selected),
    }
    (CURATED_DIR / "UPSTREAM.json").write_text(
        json.dumps(curated_meta, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    print(f"Synced {len(selected)} curated SVGs from {len(tokens)} tokens into {CURATED_DIR.relative_to(ROOT)}")
    if unresolved:
        print(f"Unresolved non-fluent or literal tokens ignored ({len(unresolved)}): {', '.join(unresolved[:20])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
