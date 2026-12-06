#!/bin/bash
# t05_kernel_module.sh - the udf26 kernel module, read-only (phase K1), in the test VM.
#
# Builds the module against the running kernel and loads it; for UDF 2.01,
# 2.50 and 2.60 images made by mkudf26 and filled through udf26fs (regular
# files, a large one, a directory with many entries, a symbolic link, a
# Unicode name), mounts each with -t udf26 and compares every file's
# contents, every link target and the listing with what udf26fs reads.
# Unloads the module at the end.
set -uo pipefail
BIN=/opt/udf-test/bin
KSRC=/opt/udf-test/kernel
WORK=/opt/udf-test/work/t05
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; fusermount3 -uq f 2>/dev/null; rmmod udf26 2>/dev/null
mkdir -p f k

if make -C "$KSRC" >build.log 2>&1; then
    w=$(grep -c "warning:" build.log)
    [ "$w" -eq 0 ] && ok "module builds against $(uname -r)" || bad "module builds with $w warnings"
else
    bad "module build ($(uname -r))"; tail -20 build.log | sed 's/^/        /'; exit 1
fi
modprobe crc-itu-t 2>/dev/null
if insmod "$KSRC/udf26.ko" 2>insmod.err && grep -qw udf26 /proc/filesystems; then
    ok "module loads, file system udf26 registered"
else
    bad "insmod: $(cat insmod.err)"; exit 1
fi

listing() {   # path type size [link target] of everything under $1, sorted
    (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m %U:%G %T@ %l\n' | sort)
}
hashes() {
    (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum)
}

for v in 2.01 2.50 2.60 2.50-512 2.60-4096 2.50-w 2.60-w 2.01-S 2.60-S; do
    rev=${v%%-*}; bsz=${v#*-}; [ "$bsz" = "$v" ] && bsz=2048
    wo=; [ "$bsz" = w ] && { wo=-w; bsz=2048; }
    [ "$bsz" = S ] && { wo=--sparable; bsz=2048; }
    img=$WORK/k1-$v.img
    rm -f "$img"
    truncate -s 256M "$img"
    if ! "$BIN/mkudf26" -q $wo -r "$rev" -b "$bsz" -l "k1 $v" "$img" >/dev/null 2>&1; then
        bad "$v: mkudf26"; continue
    fi
    "$BIN/udf26fs" "$img" f || { bad "$v: udf26fs mount"; continue; }
    mkdir -p f/many f/sub/deeper
    cp -r /usr/share/doc/bash f/sub/deeper/ 2>/dev/null
    head -c 40000000 /dev/urandom > f/big.bin
    printf 'small\n' > f/small.txt
    : > f/empty
    for i in $(seq 1 1500); do printf '%s\n' "$i" > "f/many/entry-$i"; done
    printf 'unicode\n' > "f/añoñ-ü-日本-🙂.txt"
    ln -s sub/deeper/bash/README f/link-rel
    ln -s /etc/hostname f/link-abs
    fusermount3 -u f
    for i in $(seq 120); do pgrep -x udf26fs >/dev/null || break; sleep 0.5; done
    if [ -n "$wo" ]; then
        # write-once: a second session appends and removes (a newer VAT at the end)
        "$BIN/udf26fs" "$img" f || { bad "$v: second udf26fs mount"; continue; }
        printf 'second session\n' > f/second.txt
        rm -f f/many/entry-7
        fusermount3 -u f
        for i in $(seq 120); do pgrep -x udf26fs >/dev/null || break; sleep 0.5; done
    fi
    # the reference: what udf26fs reads back from the image (times as recorded)
    "$BIN/udf26fs" -o ro "$img" f || { bad "$v: udf26fs read-only mount"; continue; }
    listing f > fuse.list; hashes f > fuse.sha
    fusermount3 -u f
    for i in $(seq 120); do pgrep -x udf26fs >/dev/null || break; sleep 0.5; done

    dmesg -C 2>/dev/null
    if ! mount -t udf26 -o loop,ro "$img" k 2>mount.err; then
        bad "$v: mount -t udf26: $(cat mount.err) $(dmesg | tail -3)"; continue
    fi
    ok "$v: mount -t udf26"
    listing k > kmod.list; hashes k > kmod.sha
    if diff -q fuse.list kmod.list >/dev/null; then
        ok "$v: listing (names, types, sizes, modes, owners, times, link targets) identical ($(wc -l < kmod.list) entries)"
    else
        bad "$v: listing differs"; diff fuse.list kmod.list | head -10 | sed 's/^/        /'
    fi
    if diff -q fuse.sha kmod.sha >/dev/null; then
        ok "$v: contents of all $(wc -l < kmod.sha) files identical"
    else
        bad "$v: contents differ"; diff fuse.sha kmod.sha | head -10 | sed 's/^/        /'
    fi
    touch k/x 2>/dev/null && bad "$v: a write on a read-only mount succeeded" || ok "$v: read-only"
    umount k || bad "$v: umount"
    if dmesg | grep -iE "udf26.*(bad|error|cannot)|BUG|Oops|WARNING" | grep -v "mounted" >dmesg.bad; then
        bad "$v: kernel messages"; sed 's/^/        /' dmesg.bad | head -5
    fi
done

# Sparable partition (how Windows and mkudffs format CD-RW/DVD-RW), written by
# the in-tree udf, with a packet relocated as a drive would: both drivers must
# follow the sparing table.
if command -v mkudffs >/dev/null; then
    v=sparable
    img=$WORK/k1-sparable.img
    rm -f "$img"
    if mkudffs --media-type=cdrw --udfrev=0x0201 --label=sparable "$img" 300000 >/dev/null 2>&1 &&
       mount -t udf -o loop "$img" f; then
        cp -r /usr/share/doc/bash f/
        python3 -c "import sys
for i in range(200): sys.stdout.write(('SPARED-%06d' % i).ljust(2048, '.'))" > f/spared.bin
        sha_before=$(sha256sum < f/spared.bin)
        umount f
        if python3 /opt/udf-test/vm/spare_inject.py "$img" SPARED-000040 >inject.out 2>&1; then
            mount -t udf -o loop,ro "$img" f && listing f > fuse.list && hashes f > fuse.sha && umount f
            if mount -t udf26 -o loop,ro "$img" k 2>mount.err; then
                listing k > kmod.list; hashes k > kmod.sha
                [ "$(sha256sum < k/spared.bin)" = "$sha_before" ] &&
                    ok "$v: the relocated packet is read from the spare area" ||
                    bad "$v: spared.bin differs ($(cat inject.out))"
                diff -q fuse.list kmod.list >/dev/null && diff -q fuse.sha kmod.sha >/dev/null &&
                    ok "$v: listing and contents identical to the in-tree udf ($(wc -l < kmod.sha) files)" ||
                    bad "$v: differs from the in-tree udf"
                umount k
            else
                bad "$v: mount -t udf26: $(cat mount.err)"
            fi
        else
            bad "$v: spare_inject.py: $(cat inject.out)"
        fi
    else
        bad "$v: mkudffs or in-tree udf mount"
    fi
fi

rmmod udf26 && ok "module unloads" || bad "rmmod"
echo "== t05 kernel module: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
