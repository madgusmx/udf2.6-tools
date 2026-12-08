#!/bin/bash
# t14_resilience.sh - a medium that goes away while udf26fs writes, in the
# test VM.
#
# Usage: [UDF_SPEED=N] t14_resilience.sh [DRIVE]
#  - an image whose medium vanishes for 8 s in the middle of writing
#    (UDF_TEST_GONE=WRITES:SECONDS): udf26fs releases it, waits, recognizes
#    the same medium and goes on; nothing written is lost;
#  - the same on an encrypted image;
#  - another medium comes back instead (UDF_TEST_GONE=...:other) with a
#    short wait_medium: writes fail with an error after the wait, udf26fs
#    exits, and the volume still mounts with what was committed before;
#  - DRIVE (an optical drive whose tray this test may open: the ASUS): the
#    tray is forced open in the middle of writing (ALLOW MEDIUM REMOVAL +
#    START STOP UNIT), closed again 15 s later: udf26fs goes on with the
#    same disc; then the drive is unplugged (SCSI device deleted, host
#    scanned 15 s later: it may come back under another name) and udf26fs
#    finds the disc again. The disc in it is ERASED.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t14
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
DRIVE=${1:-}
SPD=""; MKSPD=""
[ -n "${UDF_SPEED:-}" ] && { SPD="speed=$UDF_SPEED,"; MKSPD="--speed $UDF_SPEED"; }

mkdir -p "$WORK" && cd "$WORK" || exit 1
fusermount3 -uq f 2>/dev/null; mkdir -p f
printf 'correct horse battery' > key
hashes()   { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq ${1:-600}); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; return 1; }
writes()   { mkdir -p f/d; for i in $(seq 1 "$1"); do head -c 2000000 /dev/urandom > "f/d/file-$i"; done; }

comeback() {    # what image [extra mount options]
    local what=$1 img=$2 extra=${3:-}
    rm -f fuse.log
    if UDF_TEST_GONE=5:8 "$BIN/udf26fs" -o log=$WORK/fuse.log$extra "$img" f 2>fuse.err; then
        local t0=$(date +%s)
        writes 30; sync; hashes f > want.sha
        fusermount3 -u f; fusewait
        local t=$(( $(date +%s) - t0 ))
        grep -q "is gone" fuse.log && grep -q "is back" fuse.log &&
            ok "$what: gone and back ($(grep -o 'back (after [0-9]* s)' fuse.log | head -1); $t s in all)" ||
            bad "$what: no gone/back in the log: $(grep -E 'gone|back|fail' fuse.log | head -3)"
        "$BIN/udf26fs" -o ro$extra "$img" f 2>fuse.err && { hashes f > got.sha; fusermount3 -u f; fusewait; }
        diff -q want.sha got.sha >/dev/null && ok "$what: everything written is there ($(wc -l < got.sha) files)" ||
            bad "$what: differs after the comeback"
    else
        bad "$what: mount: $(tail -2 fuse.err)"
    fi
}

echo "== image: the medium goes away for 8 s while writing, then comes back"
rm -f a.img; "$BIN/mkudf26" -q -r 2.60 -l t14 a.img 200000
comeback "plain image" a.img

echo "== encrypted image"
rm -f e.img; "$BIN/mkudf26" -q --encrypt --key-file key --argon-memory 128 -r 2.60 -l t14e e.img 200000
comeback "encrypted image" e.img ",keyfile=$WORK/key"

echo "== another medium comes back: not taken, writes fail after the wait"
rm -f a.img fuse.log; "$BIN/mkudf26" -q -r 2.60 -l t14 a.img 200000
"$BIN/udf26fs" a.img f && { printf 'before\n' > f/before.txt; fusermount3 -u f; fusewait; }
if UDF_TEST_GONE=3:3:other "$BIN/udf26fs" -o wait_medium=15,log=$WORK/fuse.log a.img f 2>fuse.err; then
    t0=$(date +%s)
    ( writes 40 ) 2>cp.err; sync
    fusermount3 -u f
    if fusewait 2400; then
        ok "udf26fs exits after the wait ($(( $(date +%s) - t0 )) s); writes: $(grep -c 'Input/output error\|Error de entrada' cp.err) failed with an I/O error"
    else
        bad "udf26fs still running after 10 minutes"; pkill -x udf26fs
    fi
    grep -q "another disc\|is gone" fuse.log && ok "the log says why: $(grep -m1 'is gone' fuse.log | cut -c1-90)" || bad "nothing in the log"
    if "$BIN/udf26fs" -o ro a.img f 2>fuse.err; then
        [ "$(cat f/before.txt 2>/dev/null)" = before ] && ok "the volume mounts again with what was committed before" || bad "before.txt lost"
        fusermount3 -u f; fusewait
    else
        bad "the volume does not mount again: $(tail -1 fuse.err)"
    fi
else
    bad "mount: $(tail -2 fuse.err)"
fi

if [ -n "$DRIVE" ]; then
    d=$(readlink -f "$DRIVE"); n=$(basename "$d")
    echo "== $DRIVE ($d): the tray forced open while writing, closed 15 s later"
    command -v sg_start >/dev/null || apt-get -qq install -y sg3-utils >/dev/null
    if "$BIN/mkudf26" -q --plain --no-check $MKSPD -r 2.60 -l "t14 $n" "$d" 2>mk.err; then
        rm -f fuse.log
        "$BIN/udf26fs" -o ${SPD}log=$WORK/fuse.log "$d" f 2>fuse.err || bad "$n: mount: $(tail -1 fuse.err)"
        ( writes 200; sync ) 2>cp.err &
        wp=$!
        sleep 8
        sg_prevent --allow "$d" 2>&1 | sed 's/^/        prevent: /'
        sg_start --eject "$d" 2>&1 | sed 's/^/        eject: /'
        sleep 2
        echo "        tray opened at $(date +%T): $(sg_turs "$d" 2>&1 | tr '\n' ' ' | cut -c1-80)"
        sleep 15
        eject -t "$d" 2>/dev/null || sg_start --load "$d" 2>&1 | sed 's/^/        load: /'
        echo "        tray closed at $(date +%T)"
        wait $wp
        hashes f > want.sha
        fusermount3 -u f; fusewait 7200 || bad "udf26fs still committing after an hour"
        grep -E "is gone|is back|another disc|next writable" fuse.log | sed 's/^/        /' | head -5
        grep -q "is back" fuse.log && ok "$n: the same disc went on after the tray was closed" || bad "$n: no comeback"
        "$BIN/udf26fs" -o ro "$d" f 2>fuse.err && { hashes f > got.sha; fusermount3 -u f; fusewait; } || : > got.sha
        diff -q want.sha got.sha >/dev/null && ok "$n: everything written is there ($(wc -l < got.sha) files)" ||
            bad "$n: differs after the comeback ($(wc -l < got.sha 2>/dev/null) of $(wc -l < want.sha) files)"
    else
        bad "$n: mkudf26: $(tail -2 mk.err)"
    fi

    echo "== $DRIVE: the drive unplugged while writing (as a loose USB cable), back 15 s later"
    d=$(readlink -f "$DRIVE"); n=$(basename "$d")
    h=$(readlink -f "/sys/block/$n/device" | grep -o 'host[0-9]*' | head -1)
    rm -f fuse-unplug.log
    if [ -n "$h" ] && "$BIN/udf26fs" -o ${SPD}log=$WORK/fuse-unplug.log "$d" f 2>fuse.err; then
        rm -rf f/d
        ( writes 200; sync ) 2>cp.err &
        wp=$!
        sleep 8
        echo 1 > "/sys/block/$n/device/delete"; echo "        $n removed at $(date +%T)"
        sleep 15
        echo "- - -" > "/sys/class/scsi_host/$h/scan"; udevadm settle 2>/dev/null
        echo "        back at $(date +%T) as $(readlink -f "$DRIVE")"
        wait $wp
        hashes f > want.sha
        fusermount3 -u f; fusewait 7200 || bad "udf26fs still committing after an hour"
        grep -E "is gone|is back|now in|another disc|next writable" fuse-unplug.log | sed 's/^/        /' | head -5
        grep -q "is back" fuse-unplug.log && ok "unplugged: the same disc went on" || bad "unplugged: no comeback"
        d=$(readlink -f "$DRIVE")
        "$BIN/udf26fs" -o ro "$d" f 2>fuse.err && { hashes f > got.sha; fusermount3 -u f; fusewait; } || : > got.sha
        diff -q want.sha got.sha >/dev/null && ok "unplugged: everything written is there ($(wc -l < got.sha) files)" ||
            bad "unplugged: differs ($(wc -l < got.sha) of $(wc -l < want.sha) files) $(tail -1 fuse.err)"
    else
        bad "unplugged: mount: $(tail -1 fuse.err)"
    fi
fi

rm -f a.img e.img
echo "== t14 resilience: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
