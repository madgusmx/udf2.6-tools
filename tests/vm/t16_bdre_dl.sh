#!/bin/bash
# t16_bdre_dl.sh - a dual-layer BD-RE filled to the last block, in the test
# VM. Takes most of a day at the slowest speed. THE DISC IS ERASED.
#
# Usage: t16_bdre_dl.sh [DRIVE]   (default: the USB MATSHITA BD-MLT UJ260)
#  - the drive registered again (the kernel sizes the disc anew) and what
#    the disc says about itself;
#  - spare areas on (the factory format)? format 31h without them first;
#  - mkudf26 --check: a test write every few MB across the disc, damaged
#    stretches set aside (a quick format otherwise: nothing else erased);
#  - udf26fs fills it with 1000 MB files of random data until the disc is
#    full, each file's hash taken as it is written; the time per file shows
#    the change from layer 0 to layer 1;
#  - the last, cut-short file is removed and a small one written in its
#    place (a full volume gives its space back);
#  - unmounted, registered again, read back by udf26fs and by the udf26
#    module: every file the same.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t16
KSRC=/opt/udf-test/kernel
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
DRIVE=${1:-$(ls /dev/disk/by-id/usb-MATSHITA_BD-MLT_UJ260* 2>/dev/null | head -1)}
[ -n "$DRIVE" ] && [ -e "$DRIVE" ] || { echo "  FAIL  no drive"; exit 1; }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null
mkdir -p f k
hashes()   { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq ${1:-600}); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; return 1; }
reregister() {   # only removing the device and scanning its host again resizes it
    local n h
    n=$(basename "$(readlink -f "$DRIVE")")
    h=$(readlink -f "/sys/block/$n/device" | grep -o 'host[0-9]*' | head -1)
    [ -n "$h" ] || return
    echo 1 > "/sys/block/$n/device/delete"; sleep 2
    echo "- - -" > "/sys/class/scsi_host/$h/scan"
    for _ in $(seq 30); do [ -e "$DRIVE" ] && break; sleep 1; done
    udevadm settle 2>/dev/null; sleep 2
}
stamp() { date +%T; }

echo "== $DRIVE"
reregister
d=$(readlink -f "$DRIVE")
"$BIN/udf-drive" "$d" 2>&1 | sed 's/^/        /'
# no hardware spare areas: the drive would verify every write too (half the
# speed, twice verified); the test erases the disc anyway
if "$BIN/udf-drive" "$d" 2>&1 | grep -q '^spare areas *ON'; then
    echo "== spare areas on: format 31h without them, started $(stamp)"
    if "$BIN/udf-drive" --noeject --format "$d" 2>&1 | sed 's/^/        /'; then
        reregister
        "$BIN/udf-drive" "$d" 2>&1 | grep -q '^spare areas *none' && ok "spare areas removed (format 31h)" \
            || bad "still spare areas after format 31h"
    else
        bad "format 31h"; exit 1
    fi
fi
blocks=$("$BIN/udf-drive" "$d" 2>&1 | awk '/^capacity/{print $2}')
echo "        the kernel sizes it at $(blockdev --getsize64 "$d") bytes; layer 0 ends near block $((blocks / 2))"

echo "== mkudf26 --check (a test write every few MB), started $(stamp)"
t0=$(date +%s)
if "$BIN/mkudf26" --check -r 2.60 -l "t16 BD-RE DL" "$d" >mk.out 2>&1; then
    ok "mkudf26 --check ($(( ($(date +%s) - t0) / 60 )) min)"
else
    bad "mkudf26 --check: $(tail -3 mk.out)"; exit 1
fi
grep -iE "damag|set aside|spare|bad|speed" mk.out | sed 's/^/        /' | head -20

echo "== udf26fs: filled with 1000 MB files, started $(stamp)"
rm -f fuse.log want.sha
if ! "$BIN/udf26fs" -o log=$WORK/fuse.log "$d" f 2>fuse.err; then
    bad "udf26fs: $(tail -2 fuse.err)"; exit 1
fi
mkdir -p f/d
df -B1M f | tail -1 | awk '{print "        free: " $4 " MB"}'
i=0; full=0
while :; do
    i=$((i + 1)); t1=$(date +%s)
    name=$(printf 'file-%03d' "$i")
    if head -c 1000M /dev/urandom | tee "f/d/$name" 2>tee.err | sha256sum > one.sha && [ ! -s tee.err ]; then
        echo "$(cut -d' ' -f1 one.sha)  ./d/$name" >> want.sha
        dt=$(( $(date +%s) - t1 ))
        echo "        $name at $(stamp): $dt s ($(awk -v t=$dt 'BEGIN{printf "%.2f", 1048.576 / (t ? t : 1)}') MB/s), $(df -B1M f | tail -1 | awk '{print $4}') MB free"
    else
        echo "        $name at $(stamp): $(head -1 tee.err)"
        full=1; break
    fi
done
[ "$full" = 1 ] && grep -qiE "No space|Sin espacio" tee.err && ok "filled: $((i - 1)) whole files, then no space left" ||
    bad "stopped by something else: $(head -1 tee.err)"
rm -f "f/d/$name" && printf 'after full\n' > f/after-full.txt && sync &&
    ok "the cut-short file removed, a small one written in its place" || bad "no room after a delete"
echo "$(sha256sum < f/after-full.txt | cut -d' ' -f1)  ./after-full.txt" >> want.sha
sort -k2 want.sha -o want.sha
echo "        unmounting (committing) at $(stamp)"
fusermount3 -u f; fusewait 28800 || bad "udf26fs still committing after 4 hours"
grep -E "error|fail|spare|retry|damag" fuse.log | sed 's/^/        /' | head -10
ok "unmounted at $(stamp)"

reregister; d=$(readlink -f "$DRIVE")
echo "== read back by udf26fs, started $(stamp)"
: > got.sha
"$BIN/udf26fs" -o ro "$d" f 2>fuse.err && { hashes f > got.sha; fusermount3 -u f; fusewait; }
diff -q want.sha got.sha >/dev/null && ok "udf26fs reads every file the same ($(wc -l < got.sha) files, $(stamp))" ||
    { bad "udf26fs reads differently ($(wc -l < got.sha) of $(wc -l < want.sha) files)"; diff want.sha got.sha | head -4 | sed 's/^/        /'; }

echo "== read back by the udf26 module, started $(stamp)"
modprobe crc-itu-t 2>/dev/null; rmmod udf26 2>/dev/null
: > mod.sha
if make -C "$KSRC" >build.log 2>&1 && insmod "$KSRC/udf26.ko"; then
    mount -t udf26 -o ro "$d" k 2>mnt.err && { hashes k > mod.sha; umount k; } || echo "        mount: $(cat mnt.err)"
    rmmod udf26
fi
diff -q want.sha mod.sha >/dev/null && ok "the module reads every file the same ($(wc -l < mod.sha) files, $(stamp))" ||
    { bad "the module reads differently ($(wc -l < mod.sha) of $(wc -l < want.sha) files)"; diff want.sha mod.sha | head -4 | sed 's/^/        /'; }

echo "== t16 BD-RE DL: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
