import tempfile
import unittest
from pathlib import Path

from package_paths import check, relocate


class PackagePathsTest(unittest.TestCase):
    def test_pc_prefix_follows_extracted_root(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            pc = root / "lib" / "pkgconfig" / "sdl3.pc"
            pc.parent.mkdir(parents=True)
            pc.write_text("prefix=D:/old/install\nlibdir=${prefix}/lib\n", encoding="utf-8")
            relocate(root)
            self.assertEqual(pc.read_text(), "prefix=${pcfiledir}/../..\nlibdir=${prefix}/lib\n")
            (root / "notice").write_text("https://example.org/license\n", encoding="utf-8")
            check(root, [])

    def test_absolute_and_build_paths_are_detected_in_binary_and_text(self):
        for value in (b"D:/build/src", b"C:\\build\\src", b"/home/runner/src", b"/tmp/custom-build",
                      "D:/build/src".encode("utf-16le")):
            with self.subTest(value=value), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / "file").write_bytes(b"\0" + value + b"\0")
                with self.assertRaises(ValueError):
                    check(root, ["/tmp/custom-build"])

    def test_random_machine_code_is_not_a_path(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "binary").write_bytes(b"\x00B:\\Y\x02\x40\x0f\x9c\xc6")
            check(root, [])


if __name__ == "__main__":
    unittest.main()
