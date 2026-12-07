#!/bin/bash
# t04_optical.sh - udf26fs on a real rewritable optical disc (in the test VM).
#
#   t04_optical.sh bdre|dvdrw|dvdplusrw|dvdram|cdrw
#
# Formats the disc with mkudf26 (quick: nothing beyond what UDF needs),
# rsyncs /usr/share/man into it through udf26fs, unmounts, and checks every
# file back through udf26fs and through the kernel (a DVD-RW is mounted with
# -o close, so it is closed at unmount and reopened at the next read-write
# mount). Then changes files, unmounts, and checks again. THE DISC IS ERASED.
#
# Drives are found by name, not by /dev/srN (the numbering changes):
#   bdre   UDF_BDRE  (default: the USB MATSHITA BD-MLT UJ260)
#   dvdrw  UDF_DVDRW (default: the ASUS DRW-24F1ST)
#   dvdplusrw UDF_DVDPRW (default: the ASUS DRW-24F1ST)
#   dvdram UDF_DVDRAM (default: the ASUS DRW-24F1ST)
#   cdrw   UDF_CDRW (default: the UJ260), formatted in fixed packets (udf-drive --format)
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t04
SRC=/usr/share/man
case "${1:-}" in
    bdre)  DEV="${UDF_BDRE:-$(ls /dev/disk/by-id/usb-MATSHITA_BD-MLT_UJ260* 2>/dev/null | head -1)}" ;;
    dvdrw) DEV="${UDF_DVDRW:-$(ls /dev/disk/by-id/ata-ASUS_DRW-24F1ST* 2>/dev/null | head -1)}" ;;
    dvdplusrw) DEV="${UDF_DVDPRW:-$(ls /dev/disk/by-id/ata-ASUS_DRW-24F1ST* 2>/dev/null | head -1)}" ;;
    dvdram) DEV="${UDF_DVDRAM:-$(ls /dev/disk/by-id/ata-ASUS_DRW-24F1ST* 2>/dev/null | head -1)}" ;;
    cdrw) DEV="${UDF_CDRW:-$(ls /dev/disk/by-id/usb-MATSHITA_BD-MLT_UJ260* 2>/dev/null | head -1)}" ;;
    *) echo "usage: $0 bdre|dvdrw|dvdplusrw|dvdram|cdrw" >&2; exit 2 ;;
esac
[ -n "$DEV" ] && [ -e "$DEV" ] || { echo "  FAIL  no drive for '$1' in this VM"; exit 1; }

# write speed (multiples of the base speed); the driver's default is 4
SPD=""; MKSPD=""
[ -n "${UDF_SPEED:-}" ] && { SPD="speed=$UDF_SPEED,"; MKSPD="--speed $UDF_SPEED"; }

FAILS=0 TOTAL=0
pass() { TOTAL=$((TOTAL + 1)); echo "  PASS  $1"; }
fail() { TOTAL=$((TOTAL + 1)); FAILS=$((FAILS + 1)); echo "  FAIL  $1"; [ $# -gt 1 ] && printf '%s\n' "$2" | sed 's/^/        /' | head -20; }
check() { local what="$1"; shift; local out; if out=$("$@" 2>&1); then pass "$what"; else fail "$what" "$out"; fi; }
now()  { date +%s.%N; }
secs() { awk -v a="$1" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }'; }
wait_gone() { local i; for ((i = 0; i < 1800; i++)); do pgrep -f "^$BIN/udf26fs .* $DEV " >/dev/null || return 0; sleep 1; done; return 1; }
umount_ours() { fusermount3 -u "$WORK/m" 2>/dev/null; wait_gone; }
cleanup() { umount "$WORK/k" 2>/dev/null; umount_ours; }
trap cleanup EXIT

mkdir -p "$WORK/m" "$WORK/k"
cd "$WORK" || exit 1
rm -f udf26fs.log
echo "-- $1: $DEV"
"$BIN/udf-drive" "$DEV" | sed 's/^/   /'
RW=""
[ "$1" = dvdrw ] && RW="close,"

# expected contents
(cd "$SRC" && find . -type f -print0 | sort -z | xargs -0 sha256sum) > src.sha
verify() {   # dir label
    (cd "$1" && sha256sum -c --quiet "$WORK/src.sha" 2>&1 | head -5; exit "${PIPESTATUS[0]}")
}

t=$(now)
check "mkudf26 (quick)" "$BIN/mkudf26" -q --plain $MKSPD -r 2.60 -l "t04 $1" "$DEV"
echo "        ($(secs "$t") s)"

t=$(now)
if "$BIN/udf26fs" -o "${SPD}${RW}log=$WORK/udf26fs.log" "$DEV" m && [ "$(findmnt -no FSTYPE m)" = fuse.udf26 ]; then
    pass "udf26fs mount"
    check "rsync $SRC into udf26fs" rsync -rtL "$SRC/" m/man/
    echo "        ($(secs "$t") s)"
    t=$(now)
    umount_ours && pass "unmount, final commit ($(secs "$t") s)" || fail "udf26fs did not exit"
else
    fail "udf26fs mount"
fi

"$BIN/udf26fs" -o ro "$DEV" m && { check "udf26fs: every file" verify m/man; umount_ours; } || fail "udf26fs read-only mount"

kernel_check() {   # what: label; files: sha list (relative to the mount point)
    # the drive may have been reformatted or closed since the kernel last sized
    # it; only removing the device and scanning its host again resizes it
    local n h
    n=$(basename "$(readlink -f "$DEV")")
    h=$(readlink -f "/sys/block/$n/device" | grep -o 'host[0-9]*' | head -1)
    if [ -n "$h" ]; then
        echo 1 > "/sys/block/$n/device/delete"
        sleep 2
        echo "- - -" > "/sys/class/scsi_host/$h/scan"
        for _ in $(seq 30); do [ -e "$DEV" ] && break; sleep 1; done
        udevadm settle 2>/dev/null
    fi
    sleep 2
    if mount -t udf -o ro "$DEV" k; then
        check "kernel: $1" bash -c "cd k && sha256sum -c --quiet $2"
        umount k
    else
        fail "kernel mount ($1)"
    fi
}
(cd "$SRC" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sed 's|  \./|  man/|') > src-k.sha
kernel_check "every file" "$WORK/src-k.sha"

# changes: delete a third, rewrite some, add a big file; check through udf26fs again
t=$(now)
if "$BIN/udf26fs" -o "${SPD}${RW}log=$WORK/udf26fs.log" "$DEV" m; then
    find m/man -type f | awk 'NR % 3 == 0' | xargs rm -f
    head -c 50000000 /dev/urandom > m/big.bin
    sha256sum m/big.bin | sed "s|m/big.bin|big.bin|" > big.sha
    (cd m && find man -type f | sort | xargs sha256sum) > after.sha
    umount_ours && pass "changes, unmount ($(secs "$t") s)" || fail "udf26fs did not exit after changes"
    if "$BIN/udf26fs" -o ro "$DEV" m; then
        check "udf26fs after changes: remaining files" bash -c "cd m && sha256sum -c --quiet $WORK/after.sha"
        check "udf26fs after changes: new 50 MB file" bash -c "cd m && sha256sum -c --quiet $WORK/big.sha"
        umount_ours
    else
        fail "udf26fs read-only mount after changes"
    fi
    kernel_check "after changes" "$WORK/after.sha"
    kernel_check "new 50 MB file" "$WORK/big.sha"
else
    fail "udf26fs mount for changes"
fi

msgs=$(grep -v "^udf: I/O " udf26fs.log 2>/dev/null | grep -iE "error|fail")
if [ -n "$msgs" ]; then fail "udf26fs messages" "$msgs"; else pass "no udf26fs errors"; fi
grep "^udf: I/O " udf26fs.log | tail -1 | sed "s/^/   /"
"$BIN/udf-drive" "$DEV" | grep "^track 1" | sed 's/^/   /'
echo "== t04 $1: $((TOTAL - FAILS))/$TOTAL passed =="
[ $FAILS -eq 0 ]
