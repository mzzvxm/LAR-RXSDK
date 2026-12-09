#!/usr/bin/env python3
"""Relocate pkg-config files and check an extracted SDK for absolute paths."""

import argparse
import os
import re
from pathlib import Path

ABSOLUTE = re.compile(rb"(?i)(?<![a-z0-9])(?:[a-z]:[/\\]|/home/)[a-z0-9_. -]+[/\\][a-z0-9_. -]+")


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
        narrow = (data, data[::2], data[1::2])
        if any(ABSOLUTE.search(part) or any(marker in part for marker in markers) for part in narrow):
            violations.append(path.relative_to(root).as_posix())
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
