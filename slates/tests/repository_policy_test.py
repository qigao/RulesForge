import importlib.util
from pathlib import Path
from shutil import copyfile
from tempfile import TemporaryDirectory
from unittest import TestCase, main


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("repository_policy", ROOT / "slates/scripts/check-repository.py")
POLICY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(POLICY)


class RepositoryPolicy(TestCase):
    def test_release_and_ci_version(self):
        checked = POLICY.release_metadata(ROOT)
        version = checked["version"]
        release = POLICY.github_metadata(checked, {"GITHUB_REF": f"refs/tags/v{version}"})
        self.assertEqual((release["version"], release["release"]), (version, "true"))
        ci = POLICY.github_metadata(checked, {
            "GITHUB_REF": "refs/heads/main", "GITHUB_RUN_NUMBER": "3", "GITHUB_RUN_ATTEMPT": "2",
        })
        self.assertEqual((ci["version"], ci["release"]), (f"{version}-ci.3.2", "false"))
        with self.assertRaisesRegex(ValueError, "Release tag mismatch"):
            POLICY.github_metadata(checked, {"GITHUB_REF": "refs/tags/mismatched"})

    def test_rejects_tracked_local_configuration_and_index(self):
        for path in (Path(".env"), Path("module/.env"), Path(".codegraph/index")):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "Local configuration or index"):
                POLICY.check_tracked_paths(ROOT, [path])

    def test_invalid_release_metadata_is_rejected(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in (".env.example", "slate.json", "vcpkg.json", "rulesforge/include/rules_forge.h"):
                dest = root / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                copyfile(ROOT / name, dest)
            env = root / ".env.example"
            original = env.read_text(encoding="utf-8")
            env.write_text(original + "\nTOAD_VERSION=9.9.9\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "exactly one"):
                POLICY.release_metadata(root)
            env.write_text(original, encoding="utf-8")
            (root / "vcpkg.json").write_text('{"version-semver":"9.9.9"}', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Release version mismatch"):
                POLICY.release_metadata(root)

    def test_spdx_headers_allowed_in_vendor_code_only(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "vendor").mkdir()
            for path in (root / "program.cpp", root / "vendor/upstream.cpp"):
                path.write_text("// SPDX-License-Identifier: MIT\n", encoding="utf-8")
            POLICY.check_tracked_paths(root, [Path("vendor/upstream.cpp")])
            with self.assertRaisesRegex(ValueError, "First-party license header"):
                POLICY.check_tracked_paths(root, [Path("program.cpp")])


if __name__ == "__main__":
    main()
