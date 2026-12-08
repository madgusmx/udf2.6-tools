#!/bin/bash
# t18_dvdrw_seq.sh - a DVD-RW in sequential mode is quick-formatted to
# restricted overwrite by mkudf26 itself, in the test VM. THE DISC IS ERASED.
#
# Usage: t18_dvdrw_seq.sh [DRIVE]   (default: the USB Slimtype ES1)
#  - the disc is put in sequential mode first when it is not
#    (udf-drive --blank: a quick blank leaves it sequential);
#  - mkudf26 --noeject: says so, formats it (15h), the kernel reads the disc
#    anew, and the UDF file system is made;
#  - udf-drive shows "DVD-RW (restricted overwrite)";
#  - udf26fs mounts it, writes 100 MB, unmounts; read back the same.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t18
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
DRIVE=${1:-$(ls /dev/disk/by-id/usb-Slimtype_ES1* 2>/dev/null | head -1)}
[ -n "$DRIVE" ] && [ -e "$DRIVE" ] || { echo "  FAIL  no drive"; exit 1; }
SPD=${UDF_SPEED:+-o speed=$UDF_SPEED}
mkdir -p "$WORK/f" && cd "$WORK" || exit 1
fusermount3 -uq f 2>/dev/null
fusewait() { for i in $(seq 600); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; return 1; }

echo "== the disc"
"$BIN/udf-drive" "$DRIVE" 2>&1 | sed 's/^/    /'
if ! "$BIN/udf-drive" "$DRIVE" 2>&1 | grep -q 'DVD-RW (sequential)'; then
    "$BIN/udf-drive" "$DRIVE" 2>&1 | grep -q 'DVD-RW' || { bad "not a DVD-RW"; exit 1; }
    echo "== quick blank to sequential mode"
    t=$(date +%s); "$BIN/udf-drive" --noeject --blank "$DRIVE" 2>&1 | sed 's/^/    /'
    echo "    $(( $(date +%s) - t )) s"
fi
"$BIN/udf-drive" "$DRIVE" 2>&1 | grep -q 'DVD-RW (sequential)' && ok "sequential mode to start with" \
    || { bad "not in sequential mode"; "$BIN/udf-drive" "$DRIVE" 2>&1 | sed 's/^/    /'; exit 1; }

echo "== mkudf26 --noeject"
t=$(date +%s)
"$BIN/mkudf26" --noeject --label T18 "$DRIVE" > mk.out 2>&1; rc=$?
sed 's/^/    /' mk.out; echo "    $(( $(date +%s) - t )) s"
[ $rc -eq 0 ] && ok "mkudf26 exit 0" || bad "mkudf26 exit $rc"
grep -q 'sequential mode' mk.out && ok "the user is told" || bad "no message about sequential mode"
"$BIN/udf-drive" "$DRIVE" 2>&1 | grep -q 'restricted overwrite' && ok "restricted overwrite now" \
    || { bad "not restricted overwrite"; "$BIN/udf-drive" "$DRIVE" 2>&1 | sed 's/^/    /'; }

echo "== udf26fs: 100 MB"
head -c 100M /dev/urandom > data.bin; want=$(sha256sum < data.bin)
if "$BIN/udf26fs" $SPD "$DRIVE" f; then
    t=$(date +%s); cp data.bin f/ && sync; fusermount3 -u f; fusewait
    echo "    $(( $(date +%s) - t )) s to write and close"
    "$BIN/udf26fs" -o ro "$DRIVE" f && { got=$(sha256sum < f/data.bin); fusermount3 -u f; fusewait; }
    [ "${got:-}" = "$want" ] && ok "100 MB read back the same" || bad "read back differs"
else bad "udf26fs mount"; fi
rm -f data.bin
echo "== t18: $pass passed, $fail failed"
[ $fail -eq 0 ]
