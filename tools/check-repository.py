"""Read-only pre-push checks. Prints paths, never matching secret values."""
from pathlib import Path
import json
import re
import subprocess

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
meta = json.loads((ROOT / "resources/icons/fluent/UPSTREAM.json").read_text(encoding="utf-8"))
svg_count = sum(1 for p in files if p.startswith("resources/icons/fluent/") and p.endswith(".svg"))
if svg_count != meta["svgCount"]:
    errors.append(f"Fluent SVG count {svg_count}, expected {meta['svgCount']}")
if not (ROOT / "resources/icons/fluent/LICENSE").is_file():
    errors.append("Fluent LICENSE is missing")
if errors:
    print("\n".join(errors))
    raise SystemExit(1)
print(f"Repository checks passed: {len(files)} files, {svg_count} Fluent SVGs; links, credential patterns and artifact boundaries OK.")
