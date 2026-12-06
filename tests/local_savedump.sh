#!/bin/sh
# Copyright 2026 The Fuchsia Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
set -eu
zxdb=$1
inferior=$2
nonpie=$3
plugin=$4
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
cd "$dir"

run_zxdb() {
  "$zxdb" --enable-debug-adapter --debug-adapter-port=0 --symbol-cache="$dir/cache" \
    --symbol-path="$inferior" "$@"
}

# Remove this copy after capture to exercise adding symbols to an already open dump.
cp "$nonpie" ./program
cp "$plugin" ./partial.so
cat > capture.script <<END
[zxdb] set console-mode = shell
[zxdb] status
Connected to
[zxdb] break FaultFirst
Created Breakpoint
[zxdb] run "$inferior" fault-step
on bp 1
[zxdb] process 1 pause
Paused
[zxdb] break --type execute HardwareTarget
Created Breakpoint 2
[zxdb] savedump stopped.dmp
Minidump written
[zxdb] stepi
Linux signal 4
[zxdb] process 1 pause
Paused
[zxdb] savedump fault.dmp
Minidump written
[zxdb] continue --forward
exited with code 7
[zxdb] break StepFirst
Created Breakpoint
[zxdb] run "$inferior" clone-vm-breakpoint
on bp 3
[zxdb] process 1 pause
Paused
[zxdb] savedump shared.dmp
Minidump written
[zxdb] continue
on bp 3
[zxdb] continue
exited with code 7
[zxdb] run "$inferior" signal "$plugin" "$dir/partial.so"
from PID
[zxdb] savedump signal.dmp
Minidump written
[zxdb] continue --forward
exited with code 7
[zxdb] break UnwindLeaf
Created Breakpoint
[zxdb] run "$dir/program"
on bp 4
[zxdb] savedump unwind.dmp
Minidump written
[zxdb] continue
exited with code 7
[zxdb] quit
END
run_zxdb --local --script-file=capture.script

cat > inspect.script <<'END'
[zxdb] set console-mode = shell
[zxdb] thread
2 Core Dump
[zxdb] thread 1 regs
General Purpose Registers
[zxdb] thread 1 bt
FaultFirst()
main(
END
if [ "$(uname -m)" = x86_64 ]; then
  printf '%s\n' '[zxdb] thread 1 regs --debug' 'L0=1' >> inspect.script
fi
echo '[zxdb] quit --force' >> inspect.script
for dump in stopped fault; do
  run_zxdb --core="$dump.dmp" --script-file=inspect.script > "$dump.log" 2>&1 || {
    cat "$dump.log"
    exit 1
  }
done
# Startup reports the saved exception before the script starts.
grep -q 'Linux signal 4 (si_code' fault.log
if grep -q 'Linux signal' stopped.log; then
  cat stopped.log
  exit 1
fi

cat > shared.script <<'END'
[zxdb] set console-mode = shell
[zxdb] thread
2 Core Dump
[zxdb] thread 2 bt
StepFirst()
[zxdb] quit --force
END
run_zxdb --core=shared.dmp --script-file=shared.script

cat > signal.script <<END
[zxdb] set console-mode = shell
[zxdb] libs
${plugin##*/}
[zxdb] quit --force
END
if ! run_zxdb --core=signal.dmp --script-file=signal.script > signal.log 2>&1 ||
   ! grep -Eq 'Linux signal [0-9]+ .*from PID [1-9][0-9]*' signal.log ||
   grep -q 'partial.so' signal.log; then
  cat signal.log
  exit 1
fi

rm ./program
cat > unwind.script <<END
[zxdb] set console-mode = shell
[zxdb] bt --unwinder cfi
0x
[zxdb] set symbol-paths += "$nonpie"
symbol-paths
[zxdb] libs --reload
Load address
[zxdb] bt --unwinder cfi
UnwindLeaf()
UnwindCaller()
UnwindOuter()
3 main
[zxdb] bt --force-remote-unwind --unwinder cfi
3 main
[zxdb] quit --force
END
run_zxdb --core=unwind.dmp --script-file=unwind.script
