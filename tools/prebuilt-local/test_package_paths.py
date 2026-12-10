import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from package_paths import ROOT_SOURCES, check, relocate


def roots():
    return {name: [f"/private-test/{name}"] for name in ROOT_SOURCES}


class PackagePathsTest(unittest.TestCase):
    def test_pc_prefix_follows_extracted_root(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            pc = root / "lib" / "pkgconfig" / "sdl3.pc"
            pc.parent.mkdir(parents=True)
            pc.write_text("prefix=Z:/old/install\nlibdir=${prefix}/lib\n", encoding="utf-8")
            relocate(root)
            self.assertEqual(pc.read_text(), "prefix=${pcfiledir}/../..\nlibdir=${prefix}/lib\n")
            check(root, roots())

    def test_each_private_environment_is_checked_in_any_file(self):
        sources = roots()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            nested = root / "arbitrary" / "binary"
            nested.parent.mkdir()
            for name, values in sources.items():
                for encoding in ("utf-8", "utf-16le", "utf-16be"):
                    for separator in ("/", "\\", "\\\\"):
                        with self.subTest(name=name, encoding=encoding, separator=separator):
                            value = (values[0].upper().replace("/", separator) + separator + "src").encode(encoding)
                            nested.write_bytes(b"\x01" + value + b"\0")
                            with self.assertRaisesRegex(ValueError, "arbitrary/binary"):
                                check(root, sources)

    def test_windows_drive_and_embedded_wide_paths(self):
        sources = roots()
        sources["desktop_workspace"] = ["Z:/private/workspace"]
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "binary"
            for text in ("z:/PRIVATE/workspace/src", "Z:\\private\\workspace\\src", "Z:\\\\private\\\\workspace"):
                for encoding in ("utf-8", "utf-16le", "utf-16be"):
                    with self.subTest(text=text, encoding=encoding):
                        target.write_bytes(b"prefix" + text.encode(encoding) + b"suffix")
                        with self.assertRaises(ValueError):
                            check(root, sources)

    def test_upstream_paths_and_system_examples_pass(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "binary").write_bytes(
                b"/home/runner/work/llvm-project/libcxxabi/src/file.cpp\0"
                b"C:/Windows/fonts/example.ttf\0https://example.org/license\0"
            )
            check(root, roots())

    def test_missing_roots_or_missing_package_are_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            missing = roots()
            missing.pop(ROOT_SOURCES[0])
            for bad in (missing, {**roots(), ROOT_SOURCES[0]: []}, {**roots(), ROOT_SOURCES[0]: ["/"]}):
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    check(root, bad)
            with self.assertRaises(ValueError):
                check(root / "absent", roots())

    def test_command_requires_and_reads_private_roots_file(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "package"
            root.mkdir()
            config = Path(temp) / "roots.json"
            config.write_text(json.dumps(roots()), encoding="utf-8-sig")
            command = [sys.executable, "-I", str(Path(__file__).with_name("package_paths.py")), "check", str(root)]
            self.assertNotEqual(subprocess.run(command, capture_output=True, check=False).returncode, 0)
            self.assertEqual(subprocess.run([*command, str(config)], capture_output=True, check=False).returncode, 0)
            (root / "binary").write_text(roots()["desktop_workspace"][0], encoding="utf-8")
            self.assertNotEqual(subprocess.run([*command, str(config)], capture_output=True, check=False).returncode, 0)


if __name__ == "__main__":
    unittest.main()
