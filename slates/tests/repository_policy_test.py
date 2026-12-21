import importlib.util
import json
import os
from pathlib import Path
from shutil import copyfile
import tarfile
from tempfile import TemporaryDirectory
from unittest import TestCase, main
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("repository_policy", ROOT / "slates/scripts/check-repository.py")
POLICY = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(POLICY)
SDK_SPEC = importlib.util.spec_from_file_location("restore_sdks", ROOT / "slates/scripts/restore-native-sdks.py")
SDK = importlib.util.module_from_spec(SDK_SPEC)
SDK_SPEC.loader.exec_module(SDK)


class RepositoryPolicy(TestCase):
    def test_sdk_root_commits_only_after_qualification(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / "ToadScript-sdk"
            receipt = {"repository": "ToadScript", "version": "0.1.7"}
            manifest = root / "toad-sdk-manifest.json"
            manifest.write_text('{"dependencies":{"CMeta":"0.1.15"}}', encoding="utf-8")
            archive = root / "toad.tar.gz"
            with tarfile.open(archive, "w:gz") as package:
                package.add(manifest, arcname="windows-x64/" + manifest.name)

            def restore(cmeta):
                with SDK.sdk_root(archive, target, receipt, "windows-x64", None) as candidate:
                    SDK.qualify_dependencies("ToadScript", json.loads((candidate / manifest.name).read_text()),
                                             {"ToadScript": "0.1.7", "cmeta": cmeta}, [("CMeta", "cmeta")])

            with self.assertRaisesRegex(ValueError, "CMeta"):
                restore("0.1.18")
            self.assertEqual(set(root.iterdir()), {archive, manifest})
            restore("0.1.15")
            self.assertEqual(json.loads((target / "receipt.json").read_text()), receipt)
            with self.assertRaisesRegex(ValueError, "CMeta"):
                restore("0.1.18")
            self.assertEqual((target / manifest.name).read_bytes(), manifest.read_bytes())
            self.assertEqual(json.loads((target / "receipt.json").read_text()), receipt)

    def test_http_releases_are_selected_only_for_the_example(self):
        selectors = POLICY.release_metadata(ROOT)
        self.assertTrue(set(SDK.HTTP_VERSIONS.values()).isdisjoint(selectors))
        with patch.dict(os.environ, selectors, clear=True), TemporaryDirectory() as tmp:
            native = SDK.selected_versions(Path(tmp), False)
            self.assertTrue(set(SDK.HTTP_VERSIONS).isdisjoint(native))
            self.assertEqual(set(native), set(SDK.VERSIONS))
            with self.assertRaises(FileNotFoundError):
                SDK.selected_versions(Path(tmp), True)
            http = SDK.selected_versions(ROOT, True)
            self.assertEqual(set(http), set(native) | {"chttp", "turbodb", "turbowasm"})
            dependencies = {key: native[dep] for key, dep in SDK.TOAD_DEPENDENCIES}
            dependencies["CHttp"] = http["chttp"]
            manifest = {"dependencies": dependencies}
            SDK.qualify_toad_dependencies(manifest, native)
            SDK.qualify_toad_dependencies(manifest, http)
            os.environ["CHTTP_VERSION"] = "0.0.0"
            self.assertEqual(SDK.selected_versions(ROOT, False), native)
            with self.assertRaisesRegex(ValueError, "CHttp"):
                SDK.qualify_toad_dependencies(manifest, SDK.selected_versions(ROOT, True))
            dependencies["CHttp"] = "invalid"
            with self.assertRaisesRegex(ValueError, "CHttp"):
                SDK.qualify_toad_dependencies(manifest, native)

    def test_sdk_dependencies_must_match_selected_versions(self):
        versions = {repo: f"1.0.{i}" for i, repo in enumerate(SDK.VERSIONS | SDK.HTTP_VERSIONS)}
        for repo in ("chttp", "turbodb", "ToadScript"):
            requirements = (SDK.TOAD_DEPENDENCIES if repo == "ToadScript"
                            else SDK.SLATE_SDK_DEPENDENCIES[repo])
            dependencies = {key: versions[dep] for key, dep in requirements}
            manifest = {"dependencies": dependencies}
            SDK.qualify_dependencies(repo, manifest, versions, requirements)
            for key in ("CMeta", "SaltsUtils", "CNet" if repo == "ToadScript" else "SaltsCNet"):
                with self.subTest(repo=repo, key=key), self.assertRaisesRegex(ValueError, key):
                    SDK.qualify_dependencies(repo, {"dependencies": {**dependencies, key: "0.0.1"}},
                                             versions, requirements)

    def test_toad_reports_all_conflicts_in_one_manifest(self):
        versions = {"ToadScript": "0.1.7", "salts-base": "0.1.17", "vcpkg-cache": "0.1.9",
                    "cmeta": "0.1.18", "salts-utils": "0.1.19", "salts-cnet": "0.1.31",
                    "chttp": "0.2.8"}
        manifest = {"dependencies": {
            "SaltsBase": "0.1.17", "vcpkg_cache": "0.1.9", "CMeta": "0.1.15",
            "SaltsUtils": "0.1.16", "CNet": "0.1.29", "CHttp": "0.2.3",
        }}
        with self.assertRaises(ValueError) as error:
            SDK.qualify_toad_dependencies(manifest, versions)
        self.assertEqual(str(error.exception), (
            "ToadScript 0.1.7 requires CMeta 0.1.15 (selected 0.1.18), "
            "SaltsUtils 0.1.16 (selected 0.1.19), CNet 0.1.29 (selected 0.1.31), "
            "CHttp 0.2.3 (selected 0.2.8)"))

    def test_wasm_release_and_producer_must_both_match_the_selection(self):
        versions = {repo: f"1.0.{i}" for i, repo in enumerate(SDK.VERSIONS | SDK.HTTP_VERSIONS)}
        selected = {key: versions[key] for key in SDK.TURBOWASM_DEPENDENCIES}
        valid = {"dependencies": selected}
        other = {"dependencies": {**selected, "cmeta": "0.0.1"}}
        SDK.qualify_wasm_dependencies(valid, valid, versions)
        for manifest, producer in ((valid, other), (other, valid), (other, other)):
            with self.assertRaisesRegex(ValueError, "TurboWasm"):
                SDK.qualify_wasm_dependencies(manifest, producer, versions)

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
