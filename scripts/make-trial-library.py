#!/usr/bin/env python3
"""Write a package `sloplibc` for the trial of a release, never one to publish (D-261).

usage: make-trial-library.py STAGE2 OUT

slopcc needs the package sloplibc, so `release.py try` has to install one with it. OUT gets the
library and start.o that stage 2 built, and the headers in sloplibc/include, laid out as release.py
does it. The real package comes from sloplibc's own repository.
"""
from pathlib import Path
import sys

import release

MANIFEST = """[package]
name = "sloplibc"
version = "0.0.1"
description = "The C library in the trial of a slopcc release"
license = "MIT"
maintainer = "The Slopinux contributors"
architecture = ["x86_64"]

[dependencies]
runtime = []
build = []
optional = []
"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    stage2, out = map(Path, sys.argv[1:])
    include = Path("sloplibc/include")
    files = {f"include/{path.relative_to(include)}": path for path in include.rglob("*.h")}
    files["lib/libsloplibc.a"] = stage2 / "lib/libsloplibc.a"
    files["lib/start.o"] = stage2 / "obj/sloplibc/arch/x86_64/start.o"
    release.write_tree(out / "tree", MANIFEST, {},
                       {place: path.read_bytes() for place, path in files.items()})
    release.write(out / "SHA256SUMS", release.sums(out).encode())


if __name__ == "__main__":
    main()
