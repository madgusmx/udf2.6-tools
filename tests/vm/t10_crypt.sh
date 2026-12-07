#!/bin/bash
# t10_crypt.sh - native encryption (LUKS2) in udf26fs and mkudf26, against
# cryptsetup both ways, in the test VM.
#
# Usage: t10_crypt.sh [DEVICE]   with DEVICE (an optical drive) the disc in
# it is ERASED and the same is done on it; without, image files only.
#  - mkudf26 --encrypt: cryptsetup accepts the header, opens it, and the
#    in-tree udf mounts the volume inside;
#  - udf26fs writes a tree into it; cryptsetup + the in-tree udf read the same;
#  - cryptsetup luksFormat (argon2id, sector 2048; pbkdf2, sector 512) with a
#    UDF volume made inside through dm-crypt: udf26fs opens the image itself
#    with the passphrase, writes, and cryptsetup + the in-tree udf read it;
#  - a wrong passphrase is refused; mkudf26 on an encrypted medium makes the
#    volume again inside the same encryption.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t10
MAP=udf26t10
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
DISC=${1:-}
command -v cryptsetup >/dev/null || { echo "cryptsetup is not installed"; exit 2; }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null; cryptsetup close $MAP 2>/dev/null
mkdir -p f k
printf 'correct horse battery' > key
printf 'wrong' > badkey
modprobe dm-crypt 2>/dev/null; modprobe udf 2>/dev/null

listing() { (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m\n' | sort); }
hashes()  { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
fusewait() { for i in $(seq 240); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }
tree() {
    local m=$1
    mkdir -p "$m/sub/deeper" "$m/many"
    cp -r /usr/share/doc/bash "$m/sub/deeper/" 2>/dev/null
    head -c ${2:-20000000} /dev/urandom > "$m/big.bin"
    for i in $(seq 1 200); do printf '%s\n' "$i" > "$m/many/entry-$i"; done
    printf 'unicode\n' > "$m/añoñ-ü-日本.txt"
    ln -s sub/deeper/bash/README "$m/link"
    sync
}
# the in-tree udf on cryptsetup's mapping must read what udf26fs wrote
kernel_reads() {
    local what=$1 img=$2 ro=${3:-}
    if cryptsetup open $ro --key-file key "$img" $MAP 2>cs.err; then
        if mount -t udf -o ro /dev/mapper/$MAP k 2>mnt.err; then
            hashes k > kern.sha; umount k
            diff -q fuse.sha kern.sha >/dev/null && ok "$what: cryptsetup + the in-tree udf read the same ($(wc -l < kern.sha) files)" ||
                { bad "$what: the in-tree udf reads differently"; diff fuse.sha kern.sha | head -4 | sed 's/^/        /'; }
        else
            bad "$what: the in-tree udf does not mount /dev/mapper/$MAP: $(cat mnt.err)"
        fi
        command -v udfinfo >/dev/null && udfinfo /dev/mapper/$MAP > udfinfo.out 2>&1 &&
            echo "        udfinfo: $(grep -E '^(udfrev|integrity)=' udfinfo.out | tr '\n' ' ')"
        udevadm settle 2>/dev/null; cryptsetup close $MAP
    else
        bad "$what: cryptsetup open: $(cat cs.err)"
    fi
}
udf26fs_write() {
    local what=$1 img=$2 size=${3:-20000000}
    local t0=$(date +%s)
    if "$BIN/udf26fs" -o keyfile=key "$img" f 2>fuse.err; then
        tree f "$size"; hashes f > fuse.sha
        fusermount3 -u f; fusewait
        ok "$what: udf26fs wrote a tree ($(wc -l < fuse.sha) files, $(( $(date +%s) - t0 )) s)"
        "$BIN/udf26fs" -o ro,keyfile=key "$img" f 2>fuse.err && { hashes f > again.sha; fusermount3 -u f; fusewait; }
        diff -q fuse.sha again.sha >/dev/null && ok "$what: udf26fs reads it back after a new mount" || bad "$what: udf26fs reads back differently"
    else
        bad "$what: udf26fs mount: $(tail -2 fuse.err | tr "\n" " ")"
    fi
}

echo "== image made by mkudf26 --encrypt"
rm -f a.img
if "$BIN/mkudf26" -q --encrypt --key-file key -r 2.60 -l crypt-a a.img 60000 2>mk.err; then
    ok "mkudf26 --encrypt on an image"
    cryptsetup luksDump a.img > dump.out 2>&1 && ok "cryptsetup accepts the header: $(grep -E 'Version|Cipher:|PBKDF:|sector' dump.out | tr -s ' \t' ' ' | tr '\n' ';' | head -c 160)" ||
        { bad "cryptsetup luksDump: $(head -3 dump.out)"; }
    : > fuse.sha
    kernel_reads "empty volume" a.img
    udf26fs_write "mkudf26 image" a.img
    kernel_reads "mkudf26 image" a.img
    if "$BIN/udf26fs" -o ro,keyfile=badkey a.img f 2>fuse.err; then bad "a wrong passphrase was accepted"; fusermount3 -u f
    else ok "a wrong passphrase is refused: $(tail -1 fuse.err)"; fi
    u1=$(cryptsetup luksUUID a.img)
    "$BIN/mkudf26" -q --key-file key -r 2.50 -l again a.img 2>mk.err && [ "$(cryptsetup luksUUID a.img)" = "$u1" ] &&
        ok "mkudf26 on the encrypted image remakes the volume inside the same encryption" || bad "mkudf26 again: $(cat mk.err)"
else
    bad "mkudf26 --encrypt: $(cat mk.err)"
fi

echo "== write-once image by mkudf26 -w --encrypt (VAT inside the encryption)"
rm -f w.img
if "$BIN/mkudf26" -q -w --encrypt --key-file key -r 2.60 -l crypt-w w.img 120000 2>mk.err; then
    ok "mkudf26 -w --encrypt on an image ($(stat -c %s w.img) bytes written)"
    udf26fs_write "write-once image" w.img 8000000
    if "$BIN/udf26fs" -o keyfile=key w.img f 2>fuse.err; then
        printf 'second session\n' > f/second.txt; rm -f f/many/entry-5; mv f/big.bin f/big-moved.bin
        hashes f > fuse.sha; fusermount3 -u f; fusewait
        "$BIN/udf26fs" -o ro,keyfile=key w.img f && { hashes f > again.sha; fusermount3 -u f; fusewait; }
        diff -q fuse.sha again.sha >/dev/null && ok "write-once image: appended again, read back" || bad "write-once image: second append"
    else
        bad "write-once image: second mount: $(tail -1 fuse.err)"
    fi
    kernel_reads "write-once image" w.img
else
    bad "mkudf26 -w --encrypt: $(cat mk.err)"
fi
rm -f w.img

for variant in "argon2id 2048" "pbkdf2 512"; do
    set -- $variant
    echo "== image made by cryptsetup luksFormat --pbkdf $1 --sector-size $2"
    rm -f b.img; truncate -s 120M b.img
    if cryptsetup luksFormat -q --type luks2 --pbkdf "$1" --pbkdf-memory 262144 --sector-size "$2" --key-file key b.img 2>cs.err ||
       cryptsetup luksFormat -q --type luks2 --pbkdf "$1" --sector-size "$2" --key-file key b.img 2>cs.err; then
        cryptsetup open --key-file key b.img $MAP && "$BIN/mkudf26" -q -r 2.60 /dev/mapper/$MAP 2>mk.err; r=$?
        udevadm settle 2>/dev/null; cryptsetup close $MAP
        [ $r -eq 0 ] && ok "cryptsetup $1/$2 + mkudf26 through dm-crypt" || bad "mkudf26 on the mapping: $(cat mk.err)"
        udf26fs_write "cryptsetup $1/$2 image" b.img
        kernel_reads "cryptsetup $1/$2 image" b.img
    else
        bad "cryptsetup luksFormat $variant: $(cat cs.err)"
    fi
done

if [ -n "$DISC" ]; then
    d=$(readlink -f "$DISC"); n=$(basename "$d")
    echo "== $DISC ($d): mkudf26 --encrypt on the disc, udf26fs writes through its own drive handling"
    t0=$(date +%s)
    if "$BIN/mkudf26" -q --encrypt --no-check --key-file key -r 2.60 -l "crypt $n" "$d" 2>mk.err; then
        ok "$n: mkudf26 --encrypt ($(( $(date +%s) - t0 )) s)"
        udf26fs_write "$n" "$d" 50000000
        blockdev --flushbufs "$d" 2>/dev/null; echo 3 > /proc/sys/vm/drop_caches
        kernel_reads "$n" "$d" --readonly
    else
        bad "$n: mkudf26 --encrypt: $(tail -3 mk.err)"
    fi
fi

rm -f a.img b.img
echo "== t10 crypt: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
