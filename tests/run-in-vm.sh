#!/bin/bash
# run-in-vm.sh - Copy the freshly built driver to the test VM and run a test there.
#
# The driver is always built on the host; tests that mount filesystems run in a
# disposable VM so a crash (or worse, a kernel panic) never affects the host.
#
# Usage: tests/run-in-vm.sh tests/vm/<test>.sh [args...]
# Env:   UDF_VM (required): user@host of the disposable test VM
#        UDF_SPEED: optical write speed passed to the media tests (default: the driver's: the slowest offered, at most 4x)
# Logs:  tests/results/<test>-<timestamp>.log

set -euo pipefail

VM="${UDF_VM:?set UDF_VM=user@host of the disposable test VM}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEST="$1"; shift || true
NAME="$(basename "$TEST" .sh)"
LOG="$ROOT/tests/results/${NAME}-$(date +%Y%m%d-%H%M%S).log"

[ -x "$ROOT/build/bin/udf26fs" ] && [ -x "$ROOT/build/bin/tools/mkudf26" ] ||
    { echo "build first: make all" >&2; exit 2; }

ssh "$VM" 'mkdir -p /opt/udf-test/bin /opt/udf-test/vm'
for b in "$ROOT/build/bin/udf26fs" "$ROOT"/build/bin/tools/*; do
    [ -x "$b" ] && scp -q "$b" "$VM:/opt/udf-test/bin/"
done
scp -q "$ROOT"/tests/vm/*.sh "$ROOT"/tests/vm/*.py "$VM:/opt/udf-test/vm/"
# kernel module sources (built in the VM against its own kernel)
ssh "$VM" 'rm -rf /opt/udf-test/kernel && mkdir -p /opt/udf-test/kernel/core'
scp -q "$ROOT"/kernel/*.c "$ROOT"/kernel/*.h "$ROOT"/kernel/Kbuild "$ROOT"/kernel/Makefile "$VM:/opt/udf-test/kernel/"
scp -q "$ROOT"/kernel/core/*.c "$ROOT"/kernel/core/*.h "$VM:/opt/udf-test/kernel/core/"

echo "== $NAME on $VM ($(git -C "$ROOT" rev-parse --short HEAD)) ==" | tee "$LOG"
set +e
ssh "$VM" "UDF_SPEED=${UDF_SPEED:-} bash /opt/udf-test/vm/$(basename "$TEST") $*" 2>&1 | tee -a "$LOG"
rc=${PIPESTATUS[0]}
echo "== exit $rc, log: $LOG ==" | tee -a "$LOG"
exit "$rc"
