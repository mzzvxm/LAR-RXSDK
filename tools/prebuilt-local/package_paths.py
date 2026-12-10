#!/usr/bin/env python3
"""Relocate pkg-config files and check an extracted SDK for absolute paths."""

import argparse
import os
import re
from pathlib import Path

ABSOLUTE = re.compile(rb"(?i)(?<![^\x00-\x20\"'=(\[{:])(?:[a-z]:[/\\]|/home/)[a-z0-9_.-]*(?:[/\\][a-z0-9_.-]+)*(?=$|[\x00\t\r\n\"' ),;:])")
EXAMPLES = {
    "include/SDL3/SDL_filesystem.h": {b"/home/bob/.local"},
    "include/imstb_truetype.h": {b"c:/windows/fonts"},
    "bin/rexui.dll": {b"c:\\windows\\fonts"},
    "bin/SDL3.dll": {b"c:/windows/usb"},
}


def relocate(root):
    for path in root.rglob("*.pc"):
        content = path.read_text(encoding="utf-8")
        relative = Path(os.path.relpath(root, path.parent)).as_posix()
        content, count = re.subn(r"(?m)^prefix=.*$", lambda _, prefix=relative: "prefix=${pcfiledir}/" + prefix, content)
        if count != 1:
            raise ValueError(f"{path} must have exactly one prefix")
        path.write_text(content, encoding="utf-8", newline="\n")


def check(root, build_paths):
    if not root.is_dir():
        raise ValueError(f"package directory does not exist: {root}")
    markers = [str(path).encode() for path in build_paths if str(path)]
    violations = []
    for path in root.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        data = path.read_bytes()
        name = path.relative_to(root).as_posix()
        examples = EXAMPLES.get(name, set())
        def is_example(match, example_set=examples):
            return any(match.group().lower().startswith(example) for example in example_set)

        bad = any(not is_example(match) for match in ABSOLUTE.finditer(data))
        for offset in (0, 1):
            wide = data[offset::2]
            for match in ABSOLUTE.finditer(wide):
                start, end = offset + 2 * match.start(), offset + 2 * match.end()
                before = data[start - 1:end - 1:2] if start else b""
                after = data[start + 1:end:2]
                count = len(match.group())
                is_wide = (len(before) == count and not any(before)) or (len(after) == count and not any(after))
                if is_wide and not is_example(match):
                    bad = True
        if bad or any(marker in data or marker.decode().encode("utf-16le") in data
                      or marker.decode().encode("utf-16be") in data for marker in markers):
            violations.append(name)
    if violations:
        raise ValueError("absolute paths in package: " + ", ".join(violations))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("relocate", "check"))
    parser.add_argument("root", type=Path)
    parser.add_argument("build_paths", nargs="*")
    args = parser.parse_args()
    if args.action == "relocate":
        relocate(args.root)
    else:
        check(args.root, args.build_paths)


if __name__ == "__main__":
    main()
