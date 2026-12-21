import importlib.util
import json
from pathlib import Path
from shutil import copyfile
from tempfile import TemporaryDirectory
from unittest import TestCase, main


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("installed_sdk", ROOT / "slates/scripts/check-installed-sdk.py")
SDK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(SDK)


class InstalledSdk(TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.prefix = Path(tmp.name) / "sdk"
        files = (
            "lib/libRulesForge.dll.a", "bin/libRulesForge.dll",
            "plugins/rulesforge_toad.dll",
            "bin/toad_script.dll", "bin/rulesforge_stream_worker.exe",
            "share/Toad/LICENSE", "share/Toad/NOTICE", "share/Toad/THIRD_PARTY_NOTICES.md",
        )
        for name in files:
            path = self.prefix / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"native fixture")
        self.header = self.prefix / "include/rules_forge.h"
        self.header.parent.mkdir()
        copyfile(ROOT / "rulesforge/include/rules_forge.h", self.header)
        self.package = self.prefix / "share/slate/RulesForge/pkg.json"
        self.package.parent.mkdir(parents=True)
        self.metadata = {
            "name": "RulesForge",
            "version": json.loads((ROOT / "slate.json").read_text(encoding="utf-8"))["version"],
            "os": "windows",
            "arch": "x64",
            "abi": "mingw",
            "linkage": "shared",
            "public": {
                "includeDirs": ["../../../include"],
                "libDirs": [],
                "libs": ["../../../lib/libRulesForge.dll.a"],
            },
            "runtimeBins": ["../../../bin/libRulesForge.dll"],
        }
        self.write_package()

    def write_package(self):
        self.package.write_text(json.dumps(self.metadata), encoding="utf-8")

    def test_accepts_complete_installed_sdk(self):
        SDK.check_sdk(self.prefix, "windows-x64", ROOT)

    def test_rejects_missing_runtime_notice_or_public_header(self):
        for path in (self.prefix / "bin/toad_script.dll", self.prefix / "share/Toad/NOTICE", self.header):
            with self.subTest(path=path):
                original = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(ValueError, "Missing or empty SDK file"):
                    SDK.check_sdk(self.prefix, "windows-x64", ROOT)
                path.write_bytes(original)

    def test_rejects_wrong_target_and_non_relocatable_paths(self):
        with self.assertRaisesRegex(ValueError, "Expected Slate package"):
            SDK.check_sdk(self.prefix, "linux-x64", ROOT)
        self.metadata["runtimeBins"] = ["../../../../libRulesForge.dll"]
        self.write_package()
        with self.assertRaisesRegex(ValueError, "outside the install prefix"):
            SDK.check_sdk(self.prefix, "windows-x64", ROOT)
        self.metadata["runtimeBins"] = [str(self.prefix.resolve() / "bin/libRulesForge.dll")]
        self.write_package()
        with self.assertRaisesRegex(ValueError, "must be relative"):
            SDK.check_sdk(self.prefix, "windows-x64", ROOT)


if __name__ == "__main__":
    main()
