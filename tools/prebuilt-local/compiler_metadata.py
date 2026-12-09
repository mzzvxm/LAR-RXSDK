#!/usr/bin/env python3
"""Record the compilers and packaged runtimes used to build an SDK."""

import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

VERSION = re.compile(r"^clang version 23\.1\.7(?:\s|$)")


def version_line(executable):
    output = subprocess.check_output([str(executable), "--version"], text=True, stderr=subprocess.STDOUT)
    return output.splitlines()[0].strip()


def check_compilers(clang, clangxx):
    versions = [version_line(clang), version_line(clangxx)]
    if any(not VERSION.match(line) for line in versions):
        raise ValueError("both C and C++ compilers must be clang 23.1.7: " + "; ".join(versions))
    return versions


def record(bundle, clang, clangxx, runtimes):
    versions = check_compilers(clang, clangxx)
    root = bundle.parent.resolve()
    hashes = {}
    for name in runtimes:
        path = (root / name).resolve()
        if not path.is_relative_to(root) or not path.is_file():
            raise ValueError("missing or out-of-bundle runtime: " + name)
        hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest()
    info = json.loads(bundle.read_text(encoding="utf-8-sig"))
    info["compiler"] = {"c": versions[0], "cxx": versions[1], "runtimeFiles": hashes}
    bundle.write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--check":
        for line in check_compilers(sys.argv[2], sys.argv[3]):
            print(line)
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("clang")
    parser.add_argument("clangxx")
    parser.add_argument("runtimes", nargs="+")
    args = parser.parse_args()
    record(args.bundle, args.clang, args.clangxx, args.runtimes)


if __name__ == "__main__":
    main()
