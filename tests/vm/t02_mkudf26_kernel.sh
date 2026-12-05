#!/bin/bash
# t02_mkudf26_kernel.sh - Volumes made by mkudf26, checked with the Linux kernel.
#
# For each revision and block size: format an image with mkudf26 and mount it
# with the kernel's udf driver.
#   2.01        mounted read-write by the kernel (it writes UDF up to 2.01):
#               copy a tree, unmount, remount read-only and compare; then
#               udfinfo and our volume layer must agree on the result.
#   2.50, 2.60  the kernel mounts them read-only (it does not write > 2.01):
#               root must be empty and the free space must match.
# Every step must leave no UDF errors in the kernel log.
#
# Runs inside the test VM (see tests/run-in-vm.sh).
# Usage: t02_mkudf26_kernel.sh [revisions...]   (default: 2.01 2.50 2.60)
# Env:   SRC (default /usr/share/man, ~46 MB, 8000 files), SIZE_MB (default 256)

set -u
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t02
SRC="${SRC:-/usr/share/man}"
SIZE_MB="${SIZE_MB:-256}"
REVS="${*:-2.01 2.50 2.60}"
FAILS=0; TOTAL=0
mkdir -p "$WORK/kmnt"
cleanup() { umount "$WORK/kmnt" 2>/dev/null; }
trap cleanup EXIT

pass() { echo "  PASS  $1"; }
fail() { echo "  FAIL  $1"; [ $# -gt 1 ] && printf '%s\n' "$2" | sed 's/^/        /' | head -20; FAILS=$((FAILS + 1)); }

kernel_log_ok() {  # kernel_log_ok LABEL: no UDF errors since the last dmesg -C
    local bad
    bad=$(dmesg | grep -i 'udf' | grep -iE 'error|corrupt|bad|fail|invalid|mismatch' || true)
    if [ -n "$bad" ]; then fail "$1: kernel log" "$bad"; else pass "$1: kernel log clean"; fi
}

for rev in $REVS; do
    for bs in 512 2048 4096; do
        name="r$rev-b$bs"; img="$WORK/$name.img"; TOTAL=$((TOTAL + 1))
        echo "-- $name"
        rm -f "$img"
        if ! out=$("$BIN/mkudf26" -q -r "$rev" -b "$bs" -l "t02 $rev" "$img" $((SIZE_MB * 1048576 / bs)) 2>&1); then
            fail "$name: mkudf26" "$out"; continue
        fi
        free=$(udfinfo "$img" | sed -n 's/^freeblocks=//p')
        dmesg -C
        opts="loop,bs=$bs"
        [ "$rev" = 2.01 ] || opts="$opts,ro"
        if ! out=$(mount -t udf -o "$opts" "$img" "$WORK/kmnt" 2>&1); then
            fail "$name: kernel mount" "$out$(dmesg | tail -5)"; continue
        fi
        pass "$name: kernel mount ($(findmnt -no OPTIONS "$WORK/kmnt" | cut -d, -f1))"
        [ -z "$(ls -A "$WORK/kmnt")" ] && pass "$name: root is empty" || fail "$name: root not empty" "$(ls -A "$WORK/kmnt")"
        kfree=$(stat -f -c %f "$WORK/kmnt")
        [ "$kfree" = "$free" ] && pass "$name: kernel free blocks $kfree = udfinfo" ||
            fail "$name: kernel free blocks $kfree, udfinfo $free"

        if [ "$rev" = 2.01 ]; then
            if cp -a "$SRC/." "$WORK/kmnt/" 2>"$WORK/cp.err" && sync; then
                pass "$name: kernel wrote $(find "$WORK/kmnt" -type f | wc -l) files"
            else
                fail "$name: kernel copy" "$(head -5 "$WORK/cp.err")"
            fi
        fi
        umount "$WORK/kmnt"

        if [ "$rev" = 2.01 ]; then
            mount -t udf -o "loop,ro,bs=$bs" "$img" "$WORK/kmnt" &&
                { out=$(timeout 300 diff -r "$SRC" "$WORK/kmnt" 2>&1) && pass "$name: remount matches source" ||
                      fail "$name: remount differs" "$out"; umount "$WORK/kmnt"; }
            info=$(udfinfo "$img" 2>&1)
            ours=$("$BIN/udf-inspect" "$img" 2>&1)
            bad=""
            for k in blocksize freeblocks usedblocks numfiles numdirs integrity; do
                a=$(grep -m1 "^$k=" <<<"$ours"); b=$(grep -m1 "^$k=" <<<"$info")
                [ "$a" = "$b" ] || bad="$bad ours:$a udfinfo:$b;"
            done
            [ -z "$bad" ] && pass "$name: after kernel writes, our volume layer = udfinfo ($(grep -E '^num(files|dirs)=' <<<"$info" | tr '\n' ' '))" ||
                fail "$name: volume layer vs udfinfo" "$bad"
        fi
        kernel_log_ok "$name"
        rm -f "$img"
    done
done
echo "== t02: $FAILS failure(s) =="
[ $FAILS -eq 0 ]
