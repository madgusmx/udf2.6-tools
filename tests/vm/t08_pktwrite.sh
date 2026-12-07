#!/bin/bash
# t08_pktwrite.sh - the udf26 module writing a DVD-RW in restricted overwrite
# or a CD-RW in fixed packets through its packet layer (pktwrite), in the
# test VM.
#
# ERASES THE DISC in each drive given. Usage: t08_pktwrite.sh DEVICE...
# (default: the ASUS DVD-RW by id). For each: mkudf26 --no-check, then
# mount -t udf26 DEVICE read-write (the module puts a packet device on top
# of the drive by itself), a tree, a large file, many small files, renames,
# deletions, truncation; unmount (the packet device goes away); then the
# module straight on the drive (read-only) and udf26fs must read the same;
# a second session through a packet device made by hand (sysfs); no kernel
# complaints.
set -uo pipefail
BIN=/opt/udf-test/bin
KSRC=/opt/udf-test/kernel
WORK=/opt/udf-test/work/t08
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
[ $# -gt 0 ] || set -- /dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null
for i in 0 1 2 3; do echo $i 2>/dev/null > /sys/class/pktwrite/remove; done
rmmod udf26 2>/dev/null
mkdir -p f k

if make -C "$KSRC" >build.log 2>&1; then
    w=$(grep -c "warning:" build.log)
    [ "$w" -eq 0 ] && ok "modules build against $(uname -r)" || bad "modules build with $w warnings"
else
    bad "module build"; tail -20 build.log | sed 's/^/        /'; exit 1
fi
modprobe crc-itu-t 2>/dev/null
insmod "$KSRC/udf26.ko" && [ -w /sys/class/pktwrite/add ] &&
    ok "udf26 loads (with its packet layer)" || { bad "insmod"; exit 1; }

listing() { (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m %U:%G %T@ %l\n' | sort); }
hashes()  { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
kmsgs()   { dmesg | grep -iE "udf26.*(bad|error|cannot)|pktwrite.*(fail|unreadable|refused)|BUG|Oops|WARNING|I/O error|critical" |
            grep -viE "mounted|udf26: .*read-only"; }
fusewait() { for i in $(seq 240); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }
pwdev()   { sed -n "s|^\(pktwrite[0-9]*\) .*|/dev/\1|p" /sys/class/pktwrite/devices | tail -1; }
pwidx()   { local d; d=$(pwdev); echo "${d#/dev/pktwrite}"; }

changes() {
    local m=$1
    mkdir -p "$m/many" "$m/sub/deeper" "$m/moved-from/inner" "$m/target"
    cp -r /usr/share/doc/bash /usr/share/doc/coreutils "$m/sub/deeper/" 2>/dev/null
    head -c 50000000 /dev/urandom > "$m/big.bin"
    for i in $(seq 1 600); do printf '%s\n' "$i" > "$m/many/entry-$i"; done
    printf 'unicode\n' > "$m/añoñ-ü-日本.txt"
    ln -s sub/deeper/bash/README "$m/link-rel"
    ln "$m/many/entry-1" "$m/hardlink"
    printf 'inner\n' > "$m/moved-from/inner/file"
    mv "$m/moved-from" "$m/target/moved-to"
    mv "$m/many/entry-10" "$m/many/entry-10-renamed"
    rm -f "$m"/many/entry-2?? "$m/many/entry-599"
    rm -rf "$m/sub/deeper/coreutils"
    head -c 3000000 /dev/urandom > "$m/trunc.bin"
    truncate -s 1000001 "$m/trunc.bin"
    head -c 1000000 /dev/urandom > "$m/over.bin"
    printf 'OVERWRITTEN IN THE MIDDLE' | dd of="$m/over.bin" bs=1 seek=500000 conv=notrunc status=none
    sync
}

for dev in "$@"; do
    d=$(readlink -f "$dev"); n=$(basename "$d")
    echo "== $dev ($d)"
    dmesg -C
    "$BIN/mkudf26" -q --plain --no-check -r 2.60 -l "pktwrite $n" "$d" >mkfs.out 2>&1 &&
        ok "$n: mkudf26 --no-check" || { bad "$n: mkudf26: $(tail -2 mkfs.out)"; continue; }

    t0=$(date +%s)
    if ! mount -t udf26 "$d" k 2>mount.err || ! grep -q " $WORK/k udf26 rw" /proc/mounts; then
        bad "$n: mount -t udf26 $d read-write: $(cat mount.err) $(dmesg | grep -E 'udf26|pktwrite' | tail -3)"
        umount -q k; continue
    fi
    pw=$(pwdev)
    [ -n "$pw" ] && ok "$n: mounted read-write, $(dmesg | grep -o 'pktwrite[0-9]*: on .*' | tail -1)" ||
        bad "$n: mounted read-write without a packet device"
    changes k 2>changes.err
    [ -s changes.err ] && bad "$n: errors while writing: $(head -3 changes.err | tr '\n' ' ')" || ok "$n: tree written"
    listing k > live.list; hashes k > live.sha
    umount k && ok "$n: unmounted ($(( $(date +%s) - t0 )) s with the copy)" || bad "$n: umount"
    for i in $(seq 50); do [ -z "$(pwdev)" ] && break; sleep 0.2; done     # removed just after the unmount
    [ -z "$(pwdev)" ] && ok "$n: the packet device went away: $(dmesg | grep -o 'removed; .*' | tail -1)" ||
        { bad "$n: packet device still there"; cat /sys/class/pktwrite/devices | sed 's/^/        /'; }
    kmsgs > dmesg.bad && { bad "$n: kernel messages"; sed 's/^/        /' dmesg.bad | head -6; }

    # the module straight on the drive, read-only
    blockdev --flushbufs "$d" 2>/dev/null; echo 3 > /proc/sys/vm/drop_caches
    if mount -t udf26 -o ro "$d" k 2>mount.err; then
        listing k > again.list; hashes k > again.sha; umount k
        diff -q live.list again.list >/dev/null && diff -q live.sha again.sha >/dev/null &&
            ok "$n: the module on $n reads what it wrote ($(wc -l < again.sha) files)" ||
            { bad "$n: the module on $n reads differently"; diff live.list again.list | head -6 | sed 's/^/        /'
              diff live.sha again.sha | head -4 | sed 's/^/        /'; }
    else
        bad "$n: mount -t udf26 -o ro $d: $(cat mount.err) $(dmesg | tail -2)"
    fi

    # udf26fs
    if "$BIN/udf26fs" -o ro "$d" f 2>fuse.err; then
        listing f > fuse.list; hashes f > fuse.sha
        fusermount3 -u f; fusewait
        diff -q live.list fuse.list >/dev/null && diff -q live.sha fuse.sha >/dev/null &&
            ok "$n: udf26fs reads the same" ||
            { bad "$n: udf26fs differs"; diff live.list fuse.list | head -6 | sed 's/^/        /'
              diff live.sha fuse.sha | head -4 | sed 's/^/        /'; }
    else
        bad "$n: udf26fs: $(cat fuse.err)"
    fi

    # a second session through pktwrite
    dmesg -C
    if echo "$d" > /sys/class/pktwrite/add && pw=$(pwdev) && mount -t udf26 "$pw" k; then
        printf 'second session\n' > k/second.txt && rm -f k/many/entry-5 && mv k/big.bin k/sub/big-moved.bin
        umount k; echo "$(pwidx)" > /sys/class/pktwrite/remove
        blockdev --flushbufs "$d" 2>/dev/null
        "$BIN/udf26fs" -o ro "$d" f && [ "$(cat f/second.txt)" = "second session" ] && [ ! -e f/many/entry-5 ] &&
            [ "$(sha256sum < f/sub/big-moved.bin | cut -d' ' -f1)" = "$(grep ' ./big.bin$' live.sha | cut -d' ' -f1)" ] &&
            ok "$n: second session, read by udf26fs" || bad "$n: second session"
        fusermount3 -u f; fusewait
        kmsgs > dmesg.bad && { bad "$n: kernel messages (second session)"; sed 's/^/        /' dmesg.bad | head -6; }
    else
        bad "$n: second session: pktwrite or mount"; umount -q k
        echo "$(pwidx)" > /sys/class/pktwrite/remove 2>/dev/null
    fi
done

rmmod udf26 && ok "module unloads" || bad "rmmod"
echo "== t08 pktwrite: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
