#!/bin/bash
# t09_pktwrite_luks.sh - LUKS2 on the udf26 packet device, a UDF volume
# inside (docs/ENCRYPTION.md, step 1), in the test VM.
#
# ERASES THE DISC. Usage: t09_pktwrite_luks.sh [DEVICE [SECTOR_SIZE]]
# (default: the ASUS DVD-RW by id, 4096). A packet device on the drive,
# cryptsetup luksFormat on it, mkudf26 on the mapped device, the udf26
# module writes a tree there; then, with no packet device, cryptsetup opens
# the drive itself read-only (what any Linux would do) and the module and
# udf26fs read the same; a second session; no kernel complaints.
set -uo pipefail
BIN=/opt/udf-test/bin
KSRC=/opt/udf-test/kernel
WORK=/opt/udf-test/work/t09
MAP=udf26t09
KEY=$WORK/key
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
dev=${1:-/dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203}
ss=${2:-4096}
command -v cryptsetup >/dev/null || { echo "cryptsetup is not installed"; exit 2; }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null
cryptsetup close $MAP 2>/dev/null
for i in 0 1 2 3; do echo $i 2>/dev/null > /sys/class/pktwrite/remove; done
rmmod udf26 2>/dev/null
mkdir -p f k
head -c 64 /dev/urandom > "$KEY"

make -C "$KSRC" >build.log 2>&1 || { bad "module build"; tail -20 build.log; exit 1; }
modprobe crc-itu-t 2>/dev/null; modprobe dm-crypt 2>/dev/null
insmod "$KSRC/udf26.ko" && ok "udf26 loads" || { bad "insmod"; exit 1; }

listing() { (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m %U:%G %T@ %l\n' | sort); }
hashes()  { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
kmsgs()   { dmesg | grep -iE "udf26.*(bad|error|cannot)|pktwrite.*(fail|unreadable|refused)|BUG|Oops|WARNING|I/O error|critical|device-mapper.*error" |
            grep -viE "mounted|udf26: .*read-only"; }
fusewait() { for i in $(seq 240); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }
pwdev()   { sed -n "s|^\(pktwrite[0-9]*\) .*|/dev/\1|p" /sys/class/pktwrite/devices | tail -1; }
pwidx()   { local d; d=$(pwdev); echo "${d#/dev/pktwrite}"; }
pwoff()   { echo "$(pwidx)" > /sys/class/pktwrite/remove; }

d=$(readlink -f "$dev"); n=$(basename "$d")
echo "== $dev ($d), LUKS2 sector size $ss"
dmesg -C
echo "$d" > /sys/class/pktwrite/add && pw=$(pwdev) && [ -b "$pw" ] &&
    ok "$n: packet device $pw: $(dmesg | grep -o 'pktwrite[0-9]*: on .*' | tail -1)" || { bad "$n: pktwrite add"; exit 1; }

t0=$(date +%s)
cryptsetup luksFormat -q --type luks2 --cipher aes-xts-plain64 --key-size 512 --sector-size "$ss" \
    --pbkdf argon2id --pbkdf-memory 262144 --key-file "$KEY" "$pw" >luks.out 2>&1 &&
    ok "$n: luksFormat on $pw ($(( $(date +%s) - t0 )) s)" || { bad "$n: luksFormat: $(tail -2 luks.out)"; pwoff; exit 1; }
cryptsetup open --key-file "$KEY" "$pw" $MAP && ok "$n: opened" || { bad "$n: open"; pwoff; exit 1; }
off=$(cryptsetup luksDump "$pw" | sed -n 's/^\s*offset:\s*\([0-9]*\) \[bytes\].*/\1/p' | head -1)
echo "        data offset $off bytes, mapped device $(blockdev --getss /dev/mapper/$MAP)-byte sectors, $(( $(blockdev --getsize64 /dev/mapper/$MAP) / 1048576 )) MiB"

"$BIN/mkudf26" -q --plain --no-check -r 2.60 -l "luks $n" /dev/mapper/$MAP >mkfs.out 2>&1 &&
    ok "$n: mkudf26 inside" || bad "$n: mkudf26: $(tail -2 mkfs.out)"

t1=$(date +%s)
if mount -t udf26 /dev/mapper/$MAP k 2>mount.err && grep -q " $WORK/k udf26 rw" /proc/mounts; then
    mkdir -p k/many k/sub
    cp -r /usr/share/doc/bash /usr/share/doc/coreutils k/sub/ 2>/dev/null
    head -c 50000000 /dev/urandom > k/big.bin
    for i in $(seq 1 600); do printf '%s\n' "$i" > "k/many/entry-$i"; done
    printf 'unicode\n' > "k/añoñ-ü-日本.txt"
    rm -f k/many/entry-2??; mv k/many/entry-10 k/many/entry-10-renamed
    head -c 3000000 /dev/urandom > k/trunc.bin; truncate -s 1000001 k/trunc.bin
    sync
    listing k > live.list; hashes k > live.sha
    umount k && ok "$n: tree written and unmounted ($(( $(date +%s) - t1 )) s)" || bad "$n: umount"
else
    bad "$n: mount -t udf26 /dev/mapper/$MAP: $(cat mount.err) $(dmesg | tail -2)"
fi
cryptsetup close $MAP; pwoff
dmesg | grep -o 'removed; .*' | tail -1 | sed 's/^/        /'
kmsgs > dmesg.bad && { bad "$n: kernel messages"; sed 's/^/        /' dmesg.bad | head -6; }

# what any Linux does: cryptsetup on the drive itself, no packet layer
blockdev --flushbufs "$d" 2>/dev/null; echo 3 > /proc/sys/vm/drop_caches
if cryptsetup open --readonly --key-file "$KEY" "$d" $MAP; then
    ok "$n: cryptsetup opens the drive itself (read-only)"
    if mount -t udf26 -o ro /dev/mapper/$MAP k 2>mount.err; then
        listing k > again.list; hashes k > again.sha; umount k
        diff -q live.list again.list >/dev/null && diff -q live.sha again.sha >/dev/null &&
            ok "$n: the module reads what it wrote ($(wc -l < again.sha) files)" ||
            { bad "$n: the module reads differently"; diff live.list again.list | head -6 | sed 's/^/        /'; }
    else
        bad "$n: mount -o ro: $(cat mount.err)"
    fi
    if "$BIN/udf26fs" -o ro /dev/mapper/$MAP f 2>fuse.err; then
        listing f > fuse.list; hashes f > fuse.sha; fusermount3 -u f; fusewait
        diff -q live.list fuse.list >/dev/null && diff -q live.sha fuse.sha >/dev/null &&
            ok "$n: udf26fs reads the same" || { bad "$n: udf26fs differs"; diff live.list fuse.list | head -6 | sed 's/^/        /'; }
    else
        bad "$n: udf26fs: $(cat fuse.err)"
    fi
    if mount -t udf -o ro /dev/mapper/$MAP k 2>/dev/null; then
        hashes k > intree.sha; umount k
        diff -q live.sha intree.sha >/dev/null && ok "$n: the in-tree udf reads the same files" || bad "$n: the in-tree udf differs"
    else
        echo "        (the in-tree udf does not mount it)"
    fi
    cryptsetup close $MAP
else
    bad "$n: cryptsetup open on $d"
fi

# a second session
dmesg -C
if echo "$d" > /sys/class/pktwrite/add && pw=$(pwdev) && cryptsetup open --key-file "$KEY" "$pw" $MAP &&
   mount -t udf26 /dev/mapper/$MAP k; then
    printf 'second session\n' > k/second.txt && rm -f k/many/entry-5 && mv k/big.bin k/sub/big-moved.bin
    umount k; cryptsetup close $MAP; pwoff
    blockdev --flushbufs "$d" 2>/dev/null; echo 3 > /proc/sys/vm/drop_caches
    cryptsetup open --readonly --key-file "$KEY" "$d" $MAP &&
    "$BIN/udf26fs" -o ro /dev/mapper/$MAP f && [ "$(cat f/second.txt)" = "second session" ] && [ ! -e f/many/entry-5 ] &&
        [ "$(sha256sum < f/sub/big-moved.bin | cut -d' ' -f1)" = "$(grep ' ./big.bin$' live.sha | cut -d' ' -f1)" ] &&
        ok "$n: second session, read by udf26fs" || bad "$n: second session"
    fusermount3 -u f 2>/dev/null; fusewait; cryptsetup close $MAP 2>/dev/null
    kmsgs > dmesg.bad && { bad "$n: kernel messages (second session)"; sed 's/^/        /' dmesg.bad | head -6; }
else
    bad "$n: second session: pktwrite, open or mount"; umount -q k; cryptsetup close $MAP 2>/dev/null; pwoff 2>/dev/null
fi

rm -f "$KEY"
rmmod udf26 && ok "module unloads" || bad "rmmod"
echo "== t09 pktwrite luks: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
