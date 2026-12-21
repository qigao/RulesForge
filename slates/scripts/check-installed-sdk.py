"""Check the RulesForge SDK in its installed layout."""

import argparse
import json
from pathlib import Path


LIBRARY_SUFFIXES = {
    "windows": ".dll",
    "linux": ".so",
    "macos": ".dylib",
    "android": ".so",
}


def installed_path(prefix: Path, path: Path) -> Path:
    resolved = path.resolve()
    if not resolved.is_relative_to(prefix):
        raise ValueError(f"SDK path is outside the install prefix: {path}")
    return resolved


def installed_file(prefix: Path, path: Path) -> Path:
    resolved = installed_path(prefix, path)
    if not resolved.is_file() or resolved.stat().st_size == 0:
        raise ValueError(f"Missing or empty SDK file: {path}")
    return resolved


def package_paths(prefix: Path, package_dir: Path, entries: list[str], *, directories=False) -> set[Path]:
    paths = set()
    for entry in entries:
        path = Path(entry)
        if path.is_absolute() or path.drive:
            raise ValueError(f"Slate package path must be relative: {entry}")
        if directories:
            resolved = installed_path(prefix, package_dir / path)
            if not resolved.is_dir():
                raise ValueError(f"Missing SDK directory referenced by Slate metadata: {entry}")
        else:
            resolved = installed_file(prefix, package_dir / path)
        paths.add(resolved)
    return paths


def check_sdk(prefix: Path, platform: str, source_root: Path) -> None:
    prefix = prefix.resolve(strict=True)
    package = installed_file(prefix, prefix / "share/slate/RulesForge/pkg.json")
    metadata = json.loads(package.read_text(encoding="utf-8"))
    version = json.loads((source_root / "slate.json").read_text(encoding="utf-8"))["version"]
    os = metadata["os"]
    target = f"{os}-{metadata['arch']}"
    if metadata["name"] != "RulesForge" or metadata["version"] != version or target != platform:
        raise ValueError(f"Expected Slate package RulesForge {version} for {platform}, got "
                         f"{metadata['name']} {metadata['version']} for {target}")
    windows = os == "windows"
    expected_abi = "mingw" if windows else os
    if metadata["abi"] != expected_abi or metadata["linkage"] != "shared":
        raise ValueError(f"Expected a shared SDK with ABI {expected_abi} for {platform}")

    header = installed_file(prefix, prefix / "include/rules_forge.h")
    source_header = source_root / "rulesforge/include/rules_forge.h"
    if header.read_text(encoding="utf-8") != source_header.read_text(encoding="utf-8"):
        raise ValueError(f"Installed public header differs from the source header: {header}")

    suffix = LIBRARY_SUFFIXES[os]
    library = f"libRulesForge{suffix}"
    runtime = prefix / ("bin" if windows else "lib") / library
    link_input = prefix / "lib" / (f"{library}.a" if windows else library)
    public = metadata["public"]
    includes = package_paths(prefix, package.parent, public["includeDirs"], directories=True)
    package_paths(prefix, package.parent, public["libDirs"], directories=True)
    libraries = package_paths(prefix, package.parent, public["libs"])
    runtimes = package_paths(prefix, package.parent, metadata["runtimeBins"])
    for path, entries in ((header.parent, includes), (link_input, libraries), (runtime, runtimes)):
        if installed_path(prefix, path) not in entries:
            raise ValueError(f"Slate package does not export the installed SDK path: {path}")

    plugin_prefix = "" if windows else "lib"
    installed_file(prefix, prefix / "plugins" / f"{plugin_prefix}rulesforge_toad{suffix}")
    installed_file(prefix, runtime.parent / f"{plugin_prefix}toad_script{suffix}")
    for name in ("LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md"):
        installed_file(prefix, prefix / "share/Toad" / name)
    worker = "rulesforge_stream_worker.exe" if windows else "rulesforge_stream_worker"
    installed_file(prefix, prefix / "bin" / worker)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--platform", required=True)
    args = parser.parse_args()
    try:
        check_sdk(args.prefix, args.platform, Path(__file__).resolve().parents[2])
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(f"Installed RulesForge SDK verified for {args.platform}: {args.prefix}")


if __name__ == "__main__":
    main()
