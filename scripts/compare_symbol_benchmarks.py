# Copyright 2026 Brett Wilson. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import argparse
from pathlib import Path
from statistics import median
import subprocess

parser = argparse.ArgumentParser(description="Compare Release builds on the same DWARF input.")
parser.add_argument("--cpus", required=True, help="taskset CPU list, e.g. 7, 4-7 or 0,2")
parser.add_argument("--runs", type=int, default=6, help="timed runs per build (default: 6)")
parser.add_argument("--compare-input", type=Path, help="alternate two inputs on one build")
parser.add_argument("input", type=Path)
parser.add_argument("builds", type=Path, nargs="+", help="Release build directories")
args = parser.parse_args()
if args.runs < 1:
    parser.error("--runs must be positive")

metrics = ("load_ms", "load_wall_ms", "index_ms", "index_wall_ms", "decode_ms", "decode_wall_ms",
           "peak_mib")
cases = [(build, args.input) for build in args.builds]
if args.compare_input:
    if len(args.builds) != 1:
        parser.error("--compare-input takes one build")
    cases.append((args.builds[0], args.compare_input))
samples = [[] for _ in cases]
expected = None
for run in range(args.runs + 1):
    for (build, path), rows in zip(cases, samples):
        benchmark = build.resolve() / "zxdb_symbol_benchmark"
        command = ["taskset", "-c", args.cpus, benchmark, path]
        output = subprocess.check_output(command, text=True)
        fields = dict(field.split("=") for field in output.split())
        # Older benchmark builds have only process CPU timings.
        values = [float(fields.pop(key, "nan") if key.endswith("_wall_ms") else fields.pop(key))
                  for key in metrics]
        if expected is None:
            expected = fields
        elif fields != expected:
            raise SystemExit(f"{build} on {path}: decoded results differ: {fields} (expected {expected})")
        if run:  # The first pass warms the filesystem cache.
            rows.append(values)

print(args.input, *(f"{key}={value}" for key, value in expected.items()))
print("input" if args.compare_input else "build", *metrics, sep="\t")
for (build, path), rows in zip(cases, samples):
    print(path if args.compare_input else build, *(f"{median(column):.3f}" for column in zip(*rows)), sep="\t")
