#!/bin/bash
# t15_kmod_resilience.sh - the udf26 module's packet layer when the disc goes
# away while it writes, in the test VM.
#
# Usage: [UDF_SPEED=N] t15_kmod_resilience.sh DRIVE    (an optical drive whose tray this
# test may open: the ASUS; the rewritable disc in it is ERASED)
#  - a plain disc, mount -t udf26 (the packet layer on any rewritable disc):
#    the tray forced open in the middle of writing 400 MB, closed 15 s
#    later: the same disc goes on, everything is there;
#  - the same on an encrypted disc (udf26-unlock);
#  - the drive unplugged in the middle of writing (SCSI device deleted, host
#    scanned 15 s later; it may come back under another name).
# Everything written is read back with udf26fs.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t15
KSRC=/opt/udf-test/kernel
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
[ $# -eq 1 ] || { echo "usage: $0 DRIVE"; exit 2; }
DRIVE=$1
MKSPD=""; [ -n "${UDF_SPEED:-}" ] && MKSPD="--speed $UDF_SPEED"

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null
mkdir -p k f
printf 'correct horse battery' > key
command -v sg_start >/dev/null || apt-get -qq install -y sg3-utils >/dev/null
modprobe crc-itu-t 2>/dev/null; rmmod udf26 2>/dev/null
make -C "$KSRC" >build.log 2>&1 && insmod "$KSRC/udf26.ko" && ok "udf26 loads" || { bad "module build/load"; tail -5 build.log; exit 1; }

hashes()   { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq ${1:-600}); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; return 1; }
writes()   { mkdir -p k/d; for i in $(seq 1 "$1"); do head -c 2000000 /dev/urandom > "k/d/file-$i"; done; }
tray()     { sg_prevent --allow "$1" 2>/dev/null; sg_start --eject "$1" 2>&1 | sed 's/^/        eject: /'
             echo "        tray opened at $(date +%T)"; sleep 15
             eject -t "$1" 2>/dev/null || sg_start --load "$1" 2>/dev/null; echo "        tray closed at $(date +%T)"; }
unplug()   { local n h; n=$(basename "$(readlink -f "$1")")
             h=$(readlink -f "/sys/block/$n/device" | grep -o 'host[0-9]*' | head -1)
             echo 1 > "/sys/block/$n/device/delete"; echo "        $n removed at $(date +%T)"; sleep 15
             echo "- - -" > "/sys/class/scsi_host/$h/scan"; udevadm settle 2>/dev/null
             echo "        back at $(date +%T) as $(readlink -f "$1")"; }

case_run() {    # name how(tray|unplug) crypt(0|1)
    local name=$1 how=$2 crypt=$3 d t0 mark
    d=$(readlink -f "$DRIVE")
    echo "== $name"
    if [ "$crypt" = 1 ]; then
        "$BIN/mkudf26" -q --encrypt --no-check $MKSPD --key-file key --argon-memory 128 -r 2.60 -l "t15 $name" "$d" 2>mk.err
    else
        "$BIN/mkudf26" -q --plain --no-check $MKSPD -r 2.60 -l "t15 $name" "$d" 2>mk.err
    fi || { bad "$name: mkudf26: $(grep -v 'write speed' mk.err | tail -2)"; return; }
    mark=$(dmesg | wc -l)
    if [ "$crypt" = 1 ]; then
        "$BIN/udf26-unlock" --key-file key "$d" k 2>mnt.err
    else
        mount -t udf26 "$d" k 2>mnt.err
    fi || { bad "$name: mount: $(cat mnt.err)"; return; }
    grep -q " $WORK/k udf26 rw" /proc/mounts || { bad "$name: not mounted read-write"; umount k; return; }
    echo "        $(dmesg | tail -n +$((mark + 1)) | grep -o 'pktwrite[0-9]*: on .*' | tail -1)"
    t0=$(date +%s)
    ( writes 200; sync ) 2>cp.err &
    local wp=$!
    sleep 8
    if [ "$how" = tray ]; then tray "$d"; else unplug "$DRIVE"; fi
    wait $wp
    hashes k > want.sha
    timeout 7200 umount k 2>umount.err || bad "$name: umount: $(cat umount.err)"
    for i in $(seq 120); do ls /dev/pktwrite* >/dev/null 2>&1 || break; sleep 1; done
    dmesg | tail -n +$((mark + 1)) | grep -E "is gone|is back|did not come|laid out|lost|removed;" | sed 's/^\[[^]]*\] /        /' | head -6
    [ -s cp.err ] && echo "        writer: $(sort cp.err | uniq -c | head -2 | tr '\n' ' ')"
    [ "$(dmesg | tail -n +$((mark + 1)) | grep -c "same disc is back")" -gt 0 ] && ok "$name: the same disc went on ($(( $(date +%s) - t0 )) s in all)" ||
        bad "$name: no comeback"
    d=$(readlink -f "$DRIVE")
    local opt=ro; [ "$crypt" = 1 ] && opt=ro,keyfile=key
    : > got.sha
    "$BIN/udf26fs" -o $opt "$d" f 2>fuse.err && { hashes f > got.sha; fusermount3 -u f; fusewait 2400; }
    diff -q want.sha got.sha >/dev/null && ok "$name: everything written is there ($(wc -l < got.sha) files, read by udf26fs)" ||
        bad "$name: differs ($(wc -l < got.sha) of $(wc -l < want.sha) files) $(tail -1 fuse.err)"
}

case_run "plain disc, tray" tray 0
case_run "encrypted disc, tray" tray 1
case_run "plain disc, unplugged" unplug 0

rmmod udf26 && ok "module unloads"
echo "== t15 kmod resilience: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
