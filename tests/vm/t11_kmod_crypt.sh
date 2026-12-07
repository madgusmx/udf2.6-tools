#!/bin/bash
# t11_kmod_crypt.sh - the udf26 kernel module on encrypted media (LUKS2),
# with udf26-unlock, in the test VM.
#
# Usage: t11_kmod_crypt.sh [DEVICE...]   each DEVICE (optical drive) is ERASED.
#  - an image made by mkudf26 --encrypt, on a loop device: udf26-unlock
#    mounts it read-write with the module, a tree is written; cryptsetup +
#    the in-tree udf and udf26fs read the same; read-only mounts; a wrong
#    passphrase is refused; the key does not stay in the keyring;
#  - images made by cryptsetup (argon2id/2048, pbkdf2/512): the same;
#  - each optical drive: mkudf26 --encrypt, the module writes through its
#    packet layer (whole packets, verified) and cryptsetup reads the disc.
set -uo pipefail
BIN=/opt/udf-test/bin
KSRC=/opt/udf-test/kernel
WORK=/opt/udf-test/work/t11
MAP=udf26t11
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
command -v cryptsetup >/dev/null || { echo "cryptsetup is not installed"; exit 2; }
DISCS=("$@")

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null; cryptsetup close $MAP 2>/dev/null
for l in $(losetup -j "$WORK/a.img" -O NAME -n 2>/dev/null) $(losetup -j "$WORK/b.img" -O NAME -n 2>/dev/null); do losetup -d "$l"; done
rmmod udf26 2>/dev/null
mkdir -p f k
printf 'correct horse battery' > key
printf 'wrong' > badkey
modprobe dm-crypt 2>/dev/null; modprobe udf 2>/dev/null; modprobe crc-itu-t 2>/dev/null

make -C "$KSRC" >build.log 2>&1 && [ "$(grep -c 'warning:' build.log)" -eq 0 ] && ok "module builds without warnings" ||
    { bad "module build"; tail -20 build.log; exit 1; }
insmod "$KSRC/udf26.ko" && ok "udf26 loads" || { bad "insmod"; exit 1; }

listing() { (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m\n' | sort); }
hashes()  { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq 240); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }
kmsgs()   { dmesg | grep -iE "udf26.*(bad|error|cannot)|pktwrite.*(fail|unreadable|refused|could not)|BUG|Oops|WARNING|I/O error" |
            grep -viE "mounted|udf26: .*read-only"; }
pwgone()  { for i in $(seq 50); do [ -z "$(cat /sys/class/pktwrite/devices)" ] && return 0; sleep 0.2; done; return 1; }
tree() {
    local m=$1
    mkdir -p "$m/sub/deeper" "$m/many"
    cp -r /usr/share/doc/bash "$m/sub/deeper/" 2>/dev/null
    head -c ${2:-20000000} /dev/urandom > "$m/big.bin"
    for i in $(seq 1 300); do printf '%s\n' "$i" > "$m/many/entry-$i"; done
    printf 'unicode\n' > "$m/añoñ-ü-日本.txt"
    mv "$m/many/entry-7" "$m/many/entry-7-renamed"; rm -f "$m"/many/entry-2??
    head -c 3000000 /dev/urandom > "$m/trunc.bin"; truncate -s 1000001 "$m/trunc.bin"
    sync
}

# module writes on DEV (udf26-unlock), then cryptsetup + in-tree udf and udf26fs read the same
check_medium() {
    local what=$1 dev=$2 img=$3 size=${4:-20000000} ro=${5:-}
    dmesg -C
    local t0=$(date +%s)
    if "$BIN/udf26-unlock" --key-file key "$dev" k 2>unlock.err && grep -q " $WORK/k udf26 rw" /proc/mounts; then
        ok "$what: udf26-unlock mounted it read-write ($(dmesg | grep -o 'pktwrite[0-9]*: on .*' | tail -1))"
        keyctl show @s 2>/dev/null | grep -q udf26: && bad "$what: the key stayed in the session keyring"
        tree k "$size" 2>tree.err; [ -s tree.err ] && bad "$what: errors writing: $(head -2 tree.err)"
        hashes k > mod.sha
        umount k && ok "$what: tree written and unmounted ($(wc -l < mod.sha) files, $(( $(date +%s) - t0 )) s)" || bad "$what: umount"
        pwgone && ok "$what: the device went away: $(dmesg | grep -o 'removed; .*' | tail -1)" || bad "$what: device still there"
    else
        bad "$what: udf26-unlock: $(cat unlock.err) $(dmesg | grep -E 'udf26|pktwrite' | tail -2)"
        return
    fi
    kmsgs > dmesg.bad && { bad "$what: kernel messages"; sed 's/^/        /' dmesg.bad | head -5; }
    [ -b "$img" ] && { blockdev --flushbufs "$img"; echo 3 > /proc/sys/vm/drop_caches; }
    if cryptsetup open $ro --key-file key "$img" $MAP 2>cs.err; then
        if mount -t udf -o ro /dev/mapper/$MAP k 2>mnt.err; then
            hashes k > kern.sha; umount k
            diff -q mod.sha kern.sha >/dev/null && ok "$what: cryptsetup + the in-tree udf read the same" ||
                { bad "$what: the in-tree udf reads differently"; diff mod.sha kern.sha | head -4 | sed 's/^/        /'; }
        else
            bad "$what: in-tree udf mount: $(cat mnt.err)"
        fi
        udevadm settle; cryptsetup close $MAP
    else
        bad "$what: cryptsetup open: $(cat cs.err)"
    fi
    if "$BIN/udf26fs" -o ro,keyfile=key "$img" f 2>fuse.err; then
        hashes f > fuse.sha; fusermount3 -u f; fusewait
        diff -q mod.sha fuse.sha >/dev/null && ok "$what: udf26fs reads the same" || bad "$what: udf26fs reads differently"
    else
        bad "$what: udf26fs: $(tail -1 fuse.err)"
    fi
    if "$BIN/udf26-unlock" --key-file key -o ro "$dev" k 2>unlock.err && grep -q " $WORK/k udf26 ro" /proc/mounts; then
        hashes k > modro.sha; umount k; pwgone
        diff -q mod.sha modro.sha >/dev/null && ok "$what: the module read-only reads the same" || bad "$what: read-only differs"
    else
        bad "$what: udf26-unlock -o ro: $(cat unlock.err)"
    fi
}

echo "== image by mkudf26 --encrypt, loop device"
rm -f a.img
"$BIN/mkudf26" -q --encrypt --key-file key -r 2.60 -l kcrypt a.img 60000 2>mk.err && ok "mkudf26 --encrypt" || bad "mkudf26: $(cat mk.err)"
loop=$(losetup -f --show a.img)
check_medium "mkudf26 image" "$loop" "$loop"
"$BIN/udf26-unlock" --key-file badkey "$loop" k 2>unlock.err && { bad "a wrong passphrase was accepted"; umount k; } ||
    ok "a wrong passphrase is refused: $(tail -1 unlock.err)"
losetup -d "$loop"

echo "== mkudf26 --encrypt on a block device with 512-byte sectors (as a hard disk)"
rm -f h.img; truncate -s 120M h.img
loop=$(losetup -f --show h.img)
if "$BIN/mkudf26" -q --encrypt --key-file key -r 2.60 -l kdisk "$loop" 2>mk.err; then
    cryptsetup luksDump "$loop" | grep -q "sector: 2048" && ok "512-byte disk: encryption unit 2048" || bad "512-byte disk: $(cryptsetup luksDump "$loop" | grep sector)"
    check_medium "512-byte disk" "$loop" "$loop"
else
    bad "512-byte disk: mkudf26 --encrypt: $(cat mk.err)"
fi
losetup -d "$loop"; rm -f h.img

for variant in "argon2id 2048" "pbkdf2 512"; do
    set -- $variant
    echo "== image by cryptsetup ($1, sector $2), loop device"
    rm -f b.img; truncate -s 120M b.img
    cryptsetup luksFormat -q --type luks2 --pbkdf "$1" --pbkdf-memory 262144 --sector-size "$2" --key-file key b.img 2>cs.err ||
        cryptsetup luksFormat -q --type luks2 --pbkdf "$1" --sector-size "$2" --key-file key b.img 2>cs.err
    cryptsetup open --key-file key b.img $MAP && "$BIN/mkudf26" -q -r 2.60 /dev/mapper/$MAP 2>mk.err; r=$?   # 2048-byte blocks chosen by itself
    udevadm settle; cryptsetup close $MAP
    [ $r -eq 0 ] || bad "mkudf26 through dm-crypt: $(cat mk.err)"
    loop=$(losetup -f --show b.img)
    check_medium "cryptsetup $1/$2 image" "$loop" "$loop"
    losetup -d "$loop"
done

for disc in "${DISCS[@]}"; do
    d=$(readlink -f "$disc"); n=$(basename "$d")
    echo "== $disc ($d)"
    t0=$(date +%s)
    "$BIN/mkudf26" -q --encrypt --no-check --key-file key -r 2.60 -l "kcrypt $n" "$d" 2>mk.err &&
        ok "$n: mkudf26 --encrypt ($(( $(date +%s) - t0 )) s)" || { bad "$n: mkudf26 --encrypt: $(tail -2 mk.err)"; continue; }
    check_medium "$n" "$d" "$d" 50000000 --readonly
done

rm -f a.img b.img
rmmod udf26 && ok "module unloads" || bad "rmmod"
echo "== t11 kmod crypt: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
