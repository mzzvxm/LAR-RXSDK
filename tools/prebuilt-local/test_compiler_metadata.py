import importlib.util
import json
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("compiler_metadata", Path(__file__).with_name("compiler_metadata.py"))
metadata = importlib.util.module_from_spec(spec)
spec.loader.exec_module(metadata)


class CompilerMetadataTest(unittest.TestCase):
    def test_exact_versions_and_runtime_bytes_are_recorded(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "bin").mkdir()
            (root / "bin" / "libc++.dll").write_bytes(b"runtime")
            bundle = root / "lar-sdk-bundle.json"
            bundle.write_text(json.dumps({"sdkCommit": "a" * 40, "toolchain": "llvm-mingw-20261202"}))
            with patch.object(metadata, "version_line", side_effect=["clang version 23.1.7 (C)", "clang version 23.1.7 (C++)"]):
                metadata.record(bundle, "clang", "clang++", ["bin/libc++.dll"])
            proof = json.loads(bundle.read_text())["compiler"]
            self.assertEqual(proof["c"], "clang version 23.1.7 (C)")
            self.assertEqual(proof["cxx"], "clang version 23.1.7 (C++)")
            self.assertEqual(proof["runtimeFiles"]["bin/libc++.dll"],
                             "d92c6a81b2ff50096bcda80885427d1f59a25b5f483f7055523504925d16ab23")

    def test_wrong_or_misleading_versions_are_refused_without_modifying_bundle(self):
        for version in ("clang version 20.1.8", "clang version 23.1.70", "other clang version 23.1.7"):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as temp:
                bundle = Path(temp) / "lar-sdk-bundle.json"
                bundle.write_text("{}")
                with patch.object(metadata, "version_line", return_value=version), self.assertRaises(ValueError):
                    metadata.record(bundle, "clang", "clang++", [])
                self.assertEqual(bundle.read_text(), "{}")

    def test_either_compiler_must_match(self):
        for versions in (("clang version 20.1.8", "clang version 23.1.7"),
                         ("clang version 23.1.7", "clang version 23.1.70")):
            with (self.subTest(versions=versions), patch.object(metadata, "version_line", side_effect=versions),
                  self.assertRaises(ValueError)):
                metadata.check_compilers("clang", "clang++")

    def test_missing_and_escaping_runtime_are_rejected(self):
        for path in ("bin/missing.dll", "../outside"):
            with self.subTest(path=path), tempfile.TemporaryDirectory() as temp:
                root = Path(temp) / "install"
                root.mkdir()
                (Path(temp) / "outside").write_bytes(b"outside")
                bundle = root / "lar-sdk-bundle.json"
                bundle.write_text("{}")
                with patch.object(metadata, "version_line", return_value="clang version 23.1.7"), self.assertRaises((ValueError, OSError)):
                    metadata.record(bundle, "clang", "clang++", [path])
                self.assertEqual(bundle.read_text(), "{}")

    def test_older_bundle_is_still_accepted_by_manifest(self):
        manifest_spec = importlib.util.spec_from_file_location("manifest", Path(__file__).with_name("manifest.py"))
        manifest = importlib.util.module_from_spec(manifest_spec)
        manifest_spec.loader.exec_module(manifest)
        with tempfile.TemporaryDirectory() as temp:
            package = Path(temp) / "old.zip"
            with zipfile.ZipFile(package, "w") as archive:
                archive.writestr("lar-sdk-bundle.json", json.dumps({"sdkCommit": "a" * 40,
                                                                  "toolchain": "llvm-mingw-20250709"}))
            manifest.check_zip_bundle(str(package), "a" * 40, "llvm-mingw-20250709")


if __name__ == "__main__":
    unittest.main()
