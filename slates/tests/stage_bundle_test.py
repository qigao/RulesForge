import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from unittest import TestCase, main, skipUnless


SCRIPT = Path(__file__).resolve().parent.parent / "scripts/stage-bundle.py"


class StageBundle(TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.output = self.root / "output"
        self.marker = self.root / "ran"
        self.template = self.root / "template.json"
        self.template.write_text(
            '{"provider":"$<TARGET_FILE_NAME:engine>","function":"@MAINTENANCE_DECISION_EXPORT@"}',
            encoding="utf-8",
        )

    def stage(self, assets, plugins=("first/libengine.dll",), maintenance=False):
        args = [sys.executable, str(SCRIPT), str(self.output), str(self.template)]
        if maintenance:
            args.append("--maintenance")
        for option, files in (("--asset", assets), ("--plugin", plugins)):
            for file in files:
                source = self.root / file
                source.parent.mkdir(exist_ok=True)
                source.write_text(file, encoding="utf-8")
                args.extend([option, str(source)])
        args.extend(("--run", "python", "-c",
                     f"from pathlib import Path; Path({str(self.marker)!r}).touch(); raise SystemExit(7)"))
        return subprocess.run(args, capture_output=True, timeout=10)

    def test_valid_maintenance_preserves_child_status(self):
        result = self.stage(["data/order.schema"], ["first/libengine.dll", "second/libtax.dll"], True)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertTrue(self.marker.exists())
        for name, fn in (("bundle.json", "decide"), ("bundle-conservative.json", "decide_conservative")):
            data = json.loads((self.output / name).read_text(encoding="utf-8"))
            self.assertEqual(data, {"provider": "libengine.dll", "function": fn})

    def test_collision_does_not_write_or_launch(self):
        self.output.mkdir()
        original = self.output / "bundle.json"
        original.write_bytes(b"original output")
        cases = (
            (["one/order.schema", "two/order.schema"], ("first/libengine.dll",), False),
            (["data/libengine.dll"], ("first/libengine.dll",), False),
            (["data/order.schema"], ("first/libengine.dll", "second/engine.dll"), False),
            (["data/bundle.json"], ("first/libengine.dll",), False),
            (["data/bundle-conservative.json"], ("first/libengine.dll",), True),
        )
        for assets, plugins, maintenance in cases:
            with self.subTest(assets=assets, plugins=plugins, maintenance=maintenance):
                result = self.stage(assets, plugins, maintenance)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertFalse(self.marker.exists())
                self.assertEqual(list(self.output.iterdir()), [original])
                self.assertEqual(original.read_bytes(), b"original output")

    def test_ordinary_bundle_can_stage_a_conservative_manifest_as_an_asset(self):
        result = self.stage(["data/bundle-conservative.json"])
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual((self.output / "bundle-conservative.json").read_text(encoding="utf-8"),
                         "data/bundle-conservative.json")

    def test_repeating_the_same_input_is_unambiguous(self):
        provider = "first/libengine.dll"
        result = self.stage(["data/order.schema", "data/order.schema", provider], [provider, provider])
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual({path.name for path in self.output.iterdir()},
                         {"bundle.json", "libengine.dll", "order.schema"})

    @skipUnless(os.name == "nt", "case-insensitive staging policy applies on Windows")
    def test_windows_case_collisions(self):
        result = self.stage(["one/order.schema", "two/ORDER.SCHEMA"])
        self.assertEqual(result.returncode, 2, result.stderr)
        result = self.stage(["data/order.schema"], ["first/libengine.dll", "second/ENGINE.dll"])
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertFalse(self.output.exists())
        self.assertFalse(self.marker.exists())


if __name__ == "__main__":
    main()
