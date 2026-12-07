#!/bin/bash
# t12_crypt_writeonce.sh - encrypted write-once discs (DVD±R, BD-R, CD-R)
# on real drives, in the test VM.
#
# Usage: [UDF_SPEED=N] t12_crypt_writeonce.sh DEVICE...   a BLANK disc is
# encrypted (and used up); a disc this test already encrypted gets more
# sessions. UDF_SPEED: when the drive offers nothing at 4x or slower.
#  - mkudf26 -w --encrypt: the LUKS2 header, key slot and zeros in one
#    ordered pass, then the volume with its VAT inside the encryption;
#  - udf26fs writes a tree (session 1), then appends: a new file, a file
#    removed, one renamed (session 2, closed with -o close);
#  - the drive is registered again (the kernel sized the disc while it was
#    blank or open);
#  - udf26fs, cryptsetup + the in-tree udf and the udf26 module (read-only,
#    through udf26-unlock) read the same;
#  - a wrong passphrase is refused.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t12
KSRC=/opt/udf-test/kernel
MAP=udf26t12
SPD=""; MKSPD=""
[ -n "${UDF_SPEED:-}" ] && { SPD="speed=$UDF_SPEED,"; MKSPD="--speed $UDF_SPEED"; }
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
[ $# -ge 1 ] || { echo "usage: $0 DEVICE..."; exit 2; }
command -v cryptsetup >/dev/null || { echo "cryptsetup is not installed"; exit 2; }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null; cryptsetup close $MAP 2>/dev/null
mkdir -p f k
printf 'correct horse battery' > key
printf 'wrong' > badkey
modprobe dm-crypt 2>/dev/null; modprobe udf 2>/dev/null
modprobe crc-itu-t 2>/dev/null; rmmod udf26 2>/dev/null
make -C "$KSRC" >build.log 2>&1 && insmod "$KSRC/udf26.ko" || { bad "udf26 module build/load"; tail -5 build.log; }

hashes()  { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq 600); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }
pwgone()   { for i in $(seq 120); do ls /dev/pktwrite* >/dev/null 2>&1 || return 0; sleep 0.5; done; }
reregister() {   # only removing the device and scanning its host again resizes it
    local n=$1 h dev=/dev/$1
    h=$(readlink -f "/sys/block/$n/device" | grep -o 'host[0-9]*' | head -1)
    [ -n "$h" ] || return
    echo 1 > "/sys/block/$n/device/delete"; sleep 2
    echo "- - -" > "/sys/class/scsi_host/$h/scan"
    for _ in $(seq 30); do [ -e "$dev" ] && break; sleep 1; done
    udevadm settle 2>/dev/null; sleep 2
}
same() {    # what file
    diff -q want.sha "$2" >/dev/null && ok "$1 ($(wc -l < "$2") files)" ||
        { bad "$1: differs"; diff want.sha "$2" | head -4 | sed 's/^/        /'; }
}

for DISC in "$@"; do
    d=$(readlink -f "$DISC"); n=$(basename "$d")
    echo "== $DISC ($d)"
    "$BIN/udf-drive" "$d" 2>&1 | grep -E '^(profile|disc) ' | sed 's/^/        /'
    t0=$(date +%s)
    if "$BIN/udf-drive" "$d" 2>&1 | grep -q '^disc *empty'; then
        if ! "$BIN/mkudf26" -q -w --encrypt --no-check $MKSPD --key-file key -r 2.60 -l "crypt-r $n" "$d" 2>mk.err; then
            bad "$n: mkudf26 -w --encrypt: $(grep -v 'write speed' mk.err | tail -3)"; continue
        fi
        ok "$n: mkudf26 -w --encrypt ($(( $(date +%s) - t0 )) s)"
    elif ! "$BIN/udf-inspect" --key-file key "$d" >/dev/null 2>&1; then
        # encrypted, but the volume was not made: inside the same encryption
        if ! "$BIN/mkudf26" -q -w --no-check $MKSPD --key-file key -r 2.60 -l "crypt-r $n" "$d" 2>mk.err; then
            bad "$n: mkudf26 -w inside the encryption: $(grep -v 'write speed' mk.err | tail -3)"; continue
        fi
        ok "$n: mkudf26 -w made the volume inside the existing encryption ($(( $(date +%s) - t0 )) s)"
    else
        echo "        not blank: more sessions on the encrypted disc"
    fi

    # session 1
    t0=$(date +%s)
    if "$BIN/udf26fs" -o ${SPD}keyfile=key "$d" f 2>fuse.err; then
        mkdir -p f/sub/deeper f/many
        cp -r /usr/share/doc/bash f/sub/deeper/ 2>/dev/null
        head -c 30000000 /dev/urandom > f/big.bin
        for i in $(seq 1 100); do printf '%s\n' "$i" > "f/many/entry-$i"; done
        printf 'unicode\n' > "f/añoñ-ü-日本.txt"
        sync; fusermount3 -u f; fusewait
        ok "$n: session 1 written ($(( $(date +%s) - t0 )) s)"
    else
        bad "$n: udf26fs: $(tail -2 fuse.err | tr '\n' ' ')"; continue
    fi
    # session 2
    t0=$(date +%s)
    if "$BIN/udf26fs" -o ${SPD}close,keyfile=key "$d" f 2>fuse.err; then
        printf 'second session %s\n' "$(date +%s)" >> f/second.txt
        rm -f f/many/entry-7; [ -e f/big.bin ] && mv f/big.bin "f/big-moved-$(date +%s).bin"
        hashes f > want.sha
        sync; fusermount3 -u f; fusewait
        ok "$n: session 2 appended and closed ($(( $(date +%s) - t0 )) s): $("$BIN/udf-drive" "$d" 2>&1 | grep '^disc' | tr -s ' ')"
    else
        bad "$n: udf26fs again: $(tail -2 fuse.err | tr '\n' ' ')"; continue
    fi
    reregister "$n"
    echo "        the kernel now sizes it at $(blockdev --getsize64 "$d") bytes"
    cryptsetup luksDump "$d" > dump.out 2>&1 && ok "$n: cryptsetup accepts the header ($(grep -m1 -o 'sector: *[0-9]*' dump.out))" ||
        bad "$n: luksDump: $(head -2 dump.out)"

    "$BIN/udf26fs" -o ro,keyfile=key "$d" f 2>fuse.err && { hashes f > fuse.sha; fusermount3 -u f; fusewait; } || : > fuse.sha
    same "$n: udf26fs reads both sessions" fuse.sha

    : > kern.sha
    if cryptsetup open --readonly --key-file key "$d" $MAP 2>cs.err; then
        mount -t udf -o ro /dev/mapper/$MAP k 2>mnt.err && { hashes k > kern.sha; umount k; } || echo "        in-tree udf: $(cat mnt.err)"
        udevadm settle 2>/dev/null; cryptsetup close $MAP
    else
        echo "        cryptsetup: $(cat cs.err)"
    fi
    same "$n: cryptsetup + the in-tree udf read the same" kern.sha

    : > mod.sha
    if "$BIN/udf26-unlock" --key-file key -o ro "$d" k 2>unlock.err; then
        hashes k > mod.sha; umount k; pwgone
    else
        echo "        udf26-unlock: $(cat unlock.err) $(dmesg | grep -E 'udf26|pktwrite' | tail -2)"
    fi
    same "$n: the udf26 module reads the same" mod.sha

    "$BIN/udf26fs" -o ro,keyfile=badkey "$d" f 2>fuse.err && { bad "$n: a wrong passphrase was accepted"; fusermount3 -u f; fusewait; } ||
        ok "$n: a wrong passphrase is refused"
done

echo "== t12 crypt write-once: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
