"""Validate the tracked-file and release metadata contracts."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess


SDK_VERSIONS = (
    "SLATE_VERSION", "VCPKG_CACHE_VERSION", "SALTS_BASE_VERSION", "CMETA_VERSION",
    "SALTS_UTILS_VERSION", "SALTS_CORE_VERSION", "CHTTP_VERSION", "TURBODB_VERSION",
    "TURBOWASM_VERSION", "TOAD_VERSION",
)
SEMVER = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hh", ".hpp", ".py", ".js", ".mjs", ".ps1"}
VENDORED = {"vendor", "vendored", "external", "third_party", "third-party"}
LICENSE_HEADER = re.compile(r"^\s*(?://|/\*|\*|#)\s*SPDX-License-Identifier:", re.MULTILINE)


def check_tracked_paths(root: Path, paths: list[Path]) -> None:
    for path in paths:
        if ".env" in path.parts or ".codegraph" in path.parts:
            raise ValueError(f"Local configuration or index is tracked: {path}")
        if path.suffix not in SOURCE_SUFFIXES or VENDORED.intersection(path.parts):
            continue
        if LICENSE_HEADER.search((root / path).read_text(encoding="utf-8-sig")):
            raise ValueError(f"First-party license header in {path}; put license text in the repository notices")


def release_metadata(root: Path) -> dict[str, str]:
    sdk_versions = {}
    for line in (root / ".env.example").read_text(encoding="utf-8").splitlines():
        key, _, value = line.partition("=")
        if key not in SDK_VERSIONS:
            continue
        if key in sdk_versions or not SEMVER.fullmatch(value):
            raise ValueError(f".env.example must pin exactly one x.y.z version for {key}")
        sdk_versions[key] = value
    missing = set(SDK_VERSIONS) - sdk_versions.keys()
    if missing:
        raise ValueError(".env.example is missing SDK versions: " + ", ".join(sorted(missing)))

    slate = json.loads((root / "slate.json").read_text(encoding="utf-8"))["version"]
    vcpkg = json.loads((root / "vcpkg.json").read_text(encoding="utf-8"))["version-semver"]
    header = (root / "rulesforge/include/rules_forge.h").read_text(encoding="utf-8")
    versions = re.findall(
        r'^#define RULESFORGE_VERSION_(MAJOR|MINOR|PATCH|STRING)\s+([0-9]+|"[0-9.]+")[ \t]*$',
        header, re.MULTILINE,
    )
    components = dict(versions)
    if len(versions) != 4 or set(components) != {"MAJOR", "MINOR", "PATCH", "STRING"}:
        raise ValueError("Expected one definition for each component of RULESFORGE_VERSION")
    numeric = ".".join(components[name] for name in ("MAJOR", "MINOR", "PATCH"))
    literal = components["STRING"].strip('"')
    if not SEMVER.fullmatch(slate) or not slate == vcpkg == numeric == literal:
        raise ValueError(f"Release version mismatch: Slate={slate}, vcpkg={vcpkg}, header={numeric}/{literal}")
    return {"version": slate, **sdk_versions}


def github_metadata(metadata: dict[str, str], environment: dict[str, str]) -> dict[str, str]:
    version = metadata["version"]
    ref = environment["GITHUB_REF"]
    if ref.startswith("refs/tags/"):
        if ref != f"refs/tags/v{version}":
            raise ValueError(f"Release tag mismatch: {ref}, expected refs/tags/v{version}")
        return {**metadata, "release": "true"}
    run = environment["GITHUB_RUN_NUMBER"]
    attempt = environment["GITHUB_RUN_ATTEMPT"]
    if not run.isdecimal() or not attempt.isdecimal():
        raise ValueError("Expected numeric GitHub run number and attempt")
    return {**metadata, "version": f"{version}-ci.{run}.{attempt}", "release": "false"}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--github-output", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=root).decode("utf-8")
    try:
        check_tracked_paths(root, [Path(name) for name in tracked.split("\0") if name])
        metadata = release_metadata(root)
        if args.github_output is not None:
            outputs = github_metadata(metadata, dict(os.environ))
            with args.github_output.open("a", encoding="utf-8", newline="\n") as output:
                output.writelines(f"{key}={value}\n" for key, value in outputs.items())
    except ValueError as error:
        parser.error(str(error))
    print(f"Repository checks passed for RulesForge {metadata['version']}")


if __name__ == "__main__":
    main()
