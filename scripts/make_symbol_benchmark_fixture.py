# Copyright 2026 Brett Wilson. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import argparse
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser(description="Build large-split.so and its 64 DWOs with Clang 19.")
parser.add_argument("directory", type=Path, help="output directory")
parser.add_argument("--package", action="store_true",
                    help="also create packaged/large-split.so and its .dwp")
args = parser.parse_args()
directory = args.directory
directory.mkdir(parents=True, exist_ok=True)

objects = []
for unit in range(64):
    stem = f"unit_{unit:02}"
    source = stem + ".cc"
    with (directory / source).open("w") as out:
        out.write("""namespace {
inline __attribute__((always_inline)) unsigned mix(unsigned x, unsigned k) {
  unsigned value = (x ^ k) * 0x45d9f3bu;
  asm volatile("" : "+r"(value));
  return value ^ (value >> 11);
}
}

""")
        for i in range(400):
            out.write(f"""extern "C" __attribute__((noinline)) unsigned {stem}_{i}(unsigned x) {{
  unsigned first = mix(x, {i + 5});
  return mix(first, {2 * i + 7});
}}
""")
    obj = stem + ".o"
    subprocess.run(["clang++-19", "-gdwarf-5", "-gsplit-dwarf", "-fdebug-compilation-dir=.",
                    "-O2", "-fPIC", "-c", source, "-o", obj], cwd=directory, check=True)
    objects.append(obj)

subprocess.run(["clang++-19", "-shared", "-o", "large-split.so", *objects], cwd=directory,
               check=True)

if args.package:
    packaged = directory / "packaged"
    packaged.mkdir(exist_ok=True)
    shutil.copyfile(directory / "large-split.so", packaged / "large-split.so")
    dwos = [Path(obj).with_suffix(".dwo") for obj in objects]
    subprocess.run(["llvm-dwp-19", *dwos, "-o", "packaged/large-split.so.dwp"],
                   cwd=directory, check=True)
