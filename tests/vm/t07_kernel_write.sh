#!/bin/bash
# t07_kernel_write.sh - the udf26 kernel module writing (phase K2), in the test VM.
#
# For UDF 2.01, 2.50 and 2.60 images made by mkudf26 (2048, 512 and 4096-byte
# blocks), mounts each read-write with -t udf26 and changes it as people do:
# trees copied, a large file, a directory of 1500 entries, Unicode names,
# symbolic links (short, absolute, and one too long to embed), a hard link,
# renames within and across directories (a directory moved), deletions,
# truncation down and up, an overwrite in the middle, a sparse file, chmod.
# The listing and contents seen through the module are then compared with
# what the module reads after a remount, what udf26fs reads, and what the
# in-tree udf reads; udfinfo must find the volume closed and its free space
# consistent. Also: remount read-only to read-write, a second session, and a
# write-once volume that must fall back to read-only. Unloads the module.
set -uo pipefail
BIN=/opt/udf-test/bin
KSRC=/opt/udf-test/kernel
WORK=/opt/udf-test/work/t07
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null; umount -q u 2>/dev/null; fusermount3 -uq f 2>/dev/null; rmmod udf26 2>/dev/null
mkdir -p f k u

if make -C "$KSRC" >build.log 2>&1; then
    w=$(grep -c "warning:" build.log)
    [ "$w" -eq 0 ] && ok "module builds against $(uname -r)" || bad "module builds with $w warnings"
else
    bad "module build ($(uname -r))"; tail -20 build.log | sed 's/^/        /'; exit 1
fi
modprobe crc-itu-t 2>/dev/null
insmod "$KSRC/udf26.ko" 2>insmod.err && grep -qw udf26 /proc/filesystems &&
    ok "module loads" || { bad "insmod: $(cat insmod.err)"; exit 1; }

listing() {   # path type size mode owner mtime [link target], sorted
    (cd "$1" && find . -mindepth 1 -printf '%p %y %s %m %U:%G %T@ %l\n' | sort)
}
names() {     # what any reader must agree on (the in-tree udf rounds times its own way)
    (cd "$1" && find . -mindepth 1 -printf '%p %y %s %l\n' | sort)
}
hashes() {
    (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum)
}
kmsgs() {     # kernel complaints since the last dmesg -C
    dmesg | grep -iE "udf26.*(bad|error|cannot)|BUG|Oops|WARNING|udf: |UDF-fs" | grep -viE "mounted|udf26: .*read-only"
}
fusewait() { for i in $(seq 240); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; }

changes() {   # the work, in mount point $1
    local m=$1
    mkdir -p "$m/many" "$m/sub/deeper" "$m/moved-from/inner" "$m/target"
    cp -r /usr/share/doc/bash /usr/share/doc/coreutils "$m/sub/deeper/" 2>/dev/null
    head -c 40000000 /dev/urandom > "$m/big.bin"
    printf 'small\n' > "$m/small.txt"
    : > "$m/empty"
    for i in $(seq 1 1500); do printf '%s\n' "$i" > "$m/many/entry-$i"; done
    printf 'unicode\n' > "$m/añoñ-ü-日本-🙂.txt"
    ln -s sub/deeper/bash/README "$m/link-rel"
    ln -s /etc/hostname "$m/link-abs"
    ln -s "$(printf 'd%.0s/' $(seq 1 700))end" "$m/link-long"        # 2.1 KB: not embedded
    ln "$m/small.txt" "$m/hardlink.txt"
    printf 'inner\n' > "$m/moved-from/inner/file"
    mv "$m/moved-from" "$m/target/moved-to"                          # a directory changes parent
    mv "$m/many/entry-10" "$m/many/entry-10-renamed"
    mv "$m/many/entry-11" "$m/sub/entry-11-moved"
    rm -f "$m"/many/entry-2?? "$m/many/entry-1499"
    rm -rf "$m/sub/deeper/coreutils"
    head -c 3000000 /dev/urandom > "$m/trunc.bin"
    truncate -s 1000001 "$m/trunc.bin"
    truncate -s 5000000 "$m/trunc.bin"                               # grows with a hole
    head -c 1000000 /dev/urandom > "$m/over.bin"
    printf 'OVERWRITTEN IN THE MIDDLE' | dd of="$m/over.bin" bs=1 seek=500000 conv=notrunc status=none
    dd if=/dev/urandom of="$m/sparse.bin" bs=4096 count=3 seek=2000 status=none
    chmod 600 "$m/small.txt"; chmod 2755 "$m/sub"
    sync
}

for v in 2.01 2.50 2.60 2.50-512 2.60-4096; do
    rev=${v%%-*}; bsz=${v#*-}; [ "$bsz" = "$v" ] && bsz=2048
    img=$WORK/k2-$v.img
    rm -f "$img"
    truncate -s 300M "$img"
    "$BIN/mkudf26" -q -r "$rev" -b "$bsz" -l "k2 $v" "$img" >/dev/null 2>&1 || { bad "$v: mkudf26"; continue; }
    dmesg -C 2>/dev/null
    if ! mount -t udf26 -o loop "$img" k 2>mount.err; then
        bad "$v: mount -t udf26 rw: $(cat mount.err) $(dmesg | tail -2)"; continue
    fi
    grep -q " $WORK/k udf26 rw" /proc/mounts && ok "$v: mounted read-write" ||
        { bad "$v: not read-write: $(dmesg | grep udf26 | tail -2)"; umount k; continue; }
    changes k 2>changes.err
    [ -s changes.err ] && bad "$v: errors while writing: $(head -3 changes.err | tr '\n' ' ')" || ok "$v: tree written"
    listing k > live.list; hashes k > live.sha
    df_free=$(df -B"$bsz" --output=avail k | tail -1)
    umount k || bad "$v: umount"
    kmsgs > dmesg.bad && { bad "$v: kernel messages"; sed 's/^/        /' dmesg.bad | head -5; }

    # the module, after a remount
    mount -t udf26 -o loop,ro "$img" k 2>mount.err || { bad "$v: remount: $(cat mount.err)"; continue; }
    listing k > again.list; hashes k > again.sha
    umount k
    diff -q live.list again.list >/dev/null && diff -q live.sha again.sha >/dev/null &&
        ok "$v: the module reads back what it wrote ($(wc -l < again.sha) files)" ||
        { bad "$v: differs after remount"; diff live.list again.list | head -6 | sed 's/^/        /'; }

    # udf26fs
    "$BIN/udf26fs" -o ro "$img" f 2>fuse.err || { bad "$v: udf26fs: $(cat fuse.err)"; continue; }
    listing f > fuse.list; hashes f > fuse.sha
    fusermount3 -u f; fusewait
    diff -q live.list fuse.list >/dev/null && diff -q live.sha fuse.sha >/dev/null &&
        ok "$v: udf26fs reads the same (listing with modes, owners, times; contents)" ||
        { bad "$v: udf26fs differs"; diff live.list fuse.list | head -6 | sed 's/^/        /'
          diff live.sha fuse.sha | head -4 | sed 's/^/        /'; }

    # the in-tree udf (2048-byte blocks; it reads the others too, given bs=)
    if mount -t udf -o loop,ro,bs="$bsz" "$img" u 2>udf.err; then
        names u > intree.names; hashes u > intree.sha
        umount u
        # link-long's contents take two blocks: valid ECMA-167, but the in-tree
        # udf reads symlinks of one block only (it skips the entry)
        names_live=$(awk '{ print $1, $2, $3, $7 }' live.list | sed 's/ $//' | grep -v '^./link-long ')
        sed 's/ $//' intree.names | grep -v '^./link-long ' > intree.n
        [ "$names_live" = "$(cat intree.n)" ] && diff -q live.sha intree.sha >/dev/null &&
            ok "$v: the in-tree udf reads the same" ||
            { bad "$v: the in-tree udf differs"; diff <(echo "$names_live") intree.n | head -4 | sed 's/^/        /'
              diff live.sha intree.sha | head -4 | sed 's/^/        /'; }
    else
        bad "$v: in-tree udf mount: $(cat udf.err) $(dmesg | tail -2)"
    fi

    # udfinfo: closed, free space as statfs said
    info=$(udfinfo "$img" 2>&1)
    integ=$(sed -n 's/^integrity=//p' <<<"$info"); fb=$(sed -n 's/^freeblocks=//p' <<<"$info")
    [ "$integ" = closed ] && ok "$v: udfinfo: closed" || bad "$v: udfinfo integrity '$integ'"
    [ "$fb" = "$df_free" ] && ok "$v: free space $fb blocks, as statfs said" || bad "$v: udfinfo freeblocks $fb, statfs $df_free"

    # read-only, then remount read-write, a second session
    dmesg -C 2>/dev/null
    loopdev=$(losetup -f --show "$img")        # a writable loop device, mounted read-only first
    if mount -t udf26 -o ro "$loopdev" k && mount -o remount,rw k 2>rem.err &&
       grep -q " $WORK/k udf26 rw" /proc/mounts; then
        printf 'second session\n' > k/second.txt && rm -f k/many/entry-5 && mv k/big.bin k/sub/big-moved.bin
        umount k
        "$BIN/udf26fs" -o ro "$img" f && [ "$(cat f/second.txt)" = "second session" ] && [ ! -e f/many/entry-5 ] &&
            [ "$(sha256sum < f/sub/big-moved.bin | cut -d' ' -f1)" = "$(grep ' ./big.bin$' live.sha | cut -d' ' -f1)" ] &&
            ok "$v: remount rw, second session read by udf26fs" || bad "$v: second session"
        fusermount3 -u f; fusewait
        kmsgs > dmesg.bad && { bad "$v: kernel messages (second session)"; sed 's/^/        /' dmesg.bad | head -5; }
    else
        bad "$v: remount rw: $(cat rem.err 2>/dev/null) $(dmesg | tail -2)"; umount -q k
    fi
    losetup -d "$loopdev" 2>/dev/null
done

# write-once (VAT): not written by the module yet, so it must mount read-only
img=$WORK/k2-wo.img
rm -f "$img"; truncate -s 100M "$img"
if "$BIN/mkudf26" -q -w -r 2.60 "$img" >/dev/null 2>&1 && mount -t udf26 -o loop "$img" k 2>/dev/null; then
    grep -q " $WORK/k udf26 ro" /proc/mounts && ! touch k/x 2>/dev/null &&
        ok "write-once volume falls back to read-only" || bad "write-once volume mounted writable"
    umount k
else
    bad "write-once: mkudf26 or mount"
fi

rmmod udf26 && ok "module unloads" || bad "rmmod"
echo "== t07 kernel write: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
