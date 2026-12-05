"""Package a generated pricing RHS module with the matching JavaScript host."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile
import zipfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wasm", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[2]
    version = json.loads((root / "slate.json").read_text(encoding="utf-8"))["version"]
    if not re.fullmatch(re.escape(version) + r"(?:-ci\.\d+\.\d+)?", args.version):
        parser.error(f"Expected version {version} or its CI build version")
    source_commit = subprocess.check_output(
        ["git", "rev-parse", "HEAD"], cwd=root, text=True
    ).strip()

    wasm = args.wasm.read_bytes()
    manifest = {
        "version": args.version,
        "source_commit": source_commit,
        "target": "wasm32-unknown-unknown",
        "module": "pricing.wasm",
        "sha256": hashlib.sha256(wasm).hexdigest(),
    }
    inputs = {
        "README.md": "examples/script_program/BROWSER_RHS.md",
        "LICENSE": "LICENSE",
        "THIRD_PARTY_NOTICES.md": "THIRD_PARTY_NOTICES.md",
        "rulesforge/web/rhs.mjs": "rulesforge/web/rhs.mjs",
        "examples/script_program/pricing_wasm.mjs": "examples/script_program/pricing_wasm.mjs",
    }

    args.output_dir.mkdir(parents=True, exist_ok=True)
    output = args.output_dir / f"rulesforge-{args.version}-browser-rhs.zip"
    with tempfile.TemporaryDirectory(dir=args.output_dir) as staging:
        temporary = Path(staging) / output.name
        with zipfile.ZipFile(temporary, "w", compression=zipfile.ZIP_DEFLATED) as bundle:
            bundle.writestr("pricing.wasm", wasm)
            bundle.writestr("rulesforge-browser-rhs-manifest.json", json.dumps(manifest, indent=2) + "\n")
            for name, source in inputs.items():
                bundle.writestr(name, (root / source).read_bytes())
        temporary.replace(output)
    print(output)


if __name__ == "__main__":
    main()
