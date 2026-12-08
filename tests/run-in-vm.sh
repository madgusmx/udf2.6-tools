#!/bin/bash
# run-in-vm.sh - Copy the freshly built driver to the test VM and run a test there.
#
# The driver is always built on the host; tests that mount filesystems run in a
# disposable VM so a crash (or worse, a kernel panic) never affects the host.
#
# Usage: tests/run-in-vm.sh tests/vm/<test>.sh [args...]
# Env:   UDF_VM (required): user@host of the disposable test VM
#        UDF_VM_BUILD=1: build in the VM instead (another release or
#          architecture: Debian 12, i386): the sources are copied there and
#          built with ./build.sh, the module from the same copy
#        UDF_BDRE, UDF_DVDRW, UDF_DVDPRW, UDF_DVDRAM, UDF_CDRW: the drive of
#          t04_optical.sh (passed to the VM)
#        UDF_SPEED: optical write speed passed to the media tests (default: the driver's: the slowest offered, at most 4x)
# Logs:  tests/results/<test>-<timestamp>.log

set -euo pipefail

VM="${UDF_VM:?set UDF_VM=user@host of the disposable test VM}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEST="$1"; shift || true
NAME="$(basename "$TEST" .sh)"
LOG="$ROOT/tests/results/${NAME}-$(date +%Y%m%d-%H%M%S).log"

if [ "${UDF_VM_BUILD:-}" = 1 ]; then
    ssh "$VM" 'rm -rf /opt/udf-test/src && mkdir -p /opt/udf-test/src /opt/udf-test/bin /opt/udf-test/vm'
    git -C "$ROOT" ls-files -co --exclude-standard -- build.sh Makefile include src tools kernel man |
        tar -C "$ROOT" -cf - -T - | ssh "$VM" 'tar -C /opt/udf-test/src -xf -'
    ssh "$VM" 'cd /opt/udf-test/src && ./build.sh --clean >build.log 2>&1; rc=$?; tail -2 build.log; [ $rc -eq 0 ] &&
        cp -f build/bin/udf26fs build/bin/tools/* /opt/udf-test/bin/' ||
        { echo "the build in the VM failed" >&2; exit 2; }
else
[ -x "$ROOT/build/bin/udf26fs" ] && [ -x "$ROOT/build/bin/tools/mkudf26" ] ||
    { echo "build first: make all" >&2; exit 2; }

ssh "$VM" 'mkdir -p /opt/udf-test/bin /opt/udf-test/vm'
# copied under a temporary name and renamed: replacing a binary in place
# fails while the old one is busy (and that failure must not go unnoticed)
for b in "$ROOT/build/bin/udf26fs" "$ROOT"/build/bin/tools/*; do
    [ -x "$b" ] || continue
    n=$(basename "$b")
    scp -q "$b" "$VM:/opt/udf-test/bin/.$n.new" && ssh "$VM" "mv -f /opt/udf-test/bin/.$n.new /opt/udf-test/bin/$n" ||
        { echo "cannot install $n in the VM" >&2; exit 2; }
done
want=$(cd "$ROOT/build/bin" && md5sum udf26fs tools/* | sed 's|tools/||' | sort)
names="udf26fs $(cd "$ROOT/build/bin/tools" && ls | tr '\n' ' ')"
have=$(ssh "$VM" "cd /opt/udf-test/bin && md5sum $names" | sort)
[ "$want" = "$have" ] || { echo "binaries in the VM differ from build/bin after copying" >&2; exit 2; }
fi
scp -q "$ROOT"/tests/vm/*.sh "$ROOT"/tests/vm/*.py "$VM:/opt/udf-test/vm/"
# kernel module sources (built in the VM against its own kernel)
ssh "$VM" 'rm -rf /opt/udf-test/kernel && mkdir -p /opt/udf-test/kernel/core'
scp -q "$ROOT"/kernel/*.c "$ROOT"/kernel/*.h "$ROOT"/kernel/Kbuild "$ROOT"/kernel/Makefile "$VM:/opt/udf-test/kernel/"
scp -q "$ROOT"/kernel/core/*.c "$ROOT"/kernel/core/*.h "$VM:/opt/udf-test/kernel/core/"

echo "== $NAME on $VM ($(git -C "$ROOT" rev-parse --short HEAD)) ==" | tee "$LOG"
set +e
fwd=""; for v in UDF_BDRE UDF_DVDRW UDF_DVDPRW UDF_DVDRAM UDF_CDRW; do [ -n "${!v:-}" ] && fwd="$fwd $v=${!v}"; done
ssh "$VM" "UDF_SPEED=${UDF_SPEED:-}$fwd bash /opt/udf-test/vm/$(basename "$TEST") $*" 2>&1 | tee -a "$LOG"
rc=${PIPESTATUS[0]}
echo "== exit $rc, log: $LOG ==" | tee -a "$LOG"
exit "$rc"
