"""Stage a deployment bundle with its locally confined provider and modules."""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path


def write_if_changed(path: Path, contents: bytes) -> None:
    if not path.exists() or path.read_bytes() != contents:
        path.write_bytes(contents)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("template", type=Path)
    parser.add_argument("--asset", type=Path, action="append", required=True)
    parser.add_argument("--plugin", type=Path, action="append", required=True)
    parser.add_argument("--maintenance", action="store_true")
    parser.add_argument("--run", nargs=argparse.REMAINDER)
    args = parser.parse_args()

    plugins = {path.stem.removeprefix("lib"): path.name for path in args.plugin}
    template = re.sub(
        r"\$<TARGET_FILE_NAME:([^>]+)>", lambda match: plugins[match[1]],
        args.template.read_text(encoding="utf-8"),
    )
    bundles = {"bundle.json": template.replace("@MAINTENANCE_DECISION_EXPORT@", "decide")}
    if args.maintenance:
        bundles["bundle-conservative.json"] = template.replace(
            "@MAINTENANCE_DECISION_EXPORT@", "decide_conservative"
        )
    for bundle in bundles.values():
        json.loads(bundle)

    args.destination.mkdir(parents=True, exist_ok=True)
    for path in args.asset + args.plugin:
        write_if_changed(args.destination / path.name, path.read_bytes())
    for name, bundle in bundles.items():
        write_if_changed(args.destination / name, bundle.encode("utf-8"))
    if args.run:
        if args.run[0] == "python":
            args.run[0] = sys.executable
        return subprocess.run(args.run).returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
