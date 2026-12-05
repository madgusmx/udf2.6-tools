#!/bin/bash
# t03_udf26fs_rsync.sh - Copy real trees through udf26fs and check them with
# our driver and with the Linux kernel's udf driver.
#
# For each case (revision, block size, source tree):
#   1. format an image with mkudf26 and mount it with udf26fs
#   2. rsync the source tree into it (contents, permissions, owners, times,
#      symlinks, hard links), then unmount: the volume must be closed
#   3. mount it again with udf26fs read-only and compare with the source
#   4. mount it with the kernel (read-only) and compare again
#   5. change the copy (delete, rename, append, truncate, new hard links) on
#      udf26fs and the same changes on a reference copy on the VM's disk;
#      unmount and compare through the kernel
# No step may leave UDF errors in the kernel log.
#
# Runs inside the test VM (see tests/run-in-vm.sh).
# Usage: t03_udf26fs_rsync.sh [case...]     cases: man201 man250 man260 usr260 (default: all)

set -u
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t03
CASES="${*:-man201 man250-512 man260 usr260}"
FAILS=0; TOTAL=0
mkdir -p "$WORK/mnt" "$WORK/kmnt"
fusermount3 -u "$WORK/mnt" 2>/dev/null
[ -z "$(ls -A "$WORK/mnt")" ] || { echo "$WORK/mnt is not empty (left over from a failed run?)"; exit 1; }

cleanup() {
    fusermount3 -u "$WORK/mnt" 2>/dev/null
    umount "$WORK/kmnt" 2>/dev/null
}
trap cleanup EXIT

pass() { echo "  PASS  $1"; }
fail() { echo "  FAIL  $1"; [ $# -gt 1 ] && printf '%s\n' "$2" | sed 's/^/        /' | head -30; FAILS=$((FAILS + 1)); }
step() { TOTAL=$((TOTAL + 1)); }
now()  { date +%s.%N; }
secs() { awk -v a="$1" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }'; }

# Wait until the udf26fs process for the image is gone (unmount finished).
wait_gone() {
    local img="$1" i
    for i in $(seq 1 600); do
        pgrep -f "^$BIN/udf26fs .* $img " >/dev/null || return 0
        sleep 0.5
    done
    return 1
}

mount_ours() {   # image [extra -o options]
    local img="$1" extra="${2:-}"
    "$BIN/udf26fs" -o "log=$WORK/udf26fs.log,cache=256${extra:+,$extra}" "$img" "$WORK/mnt" || return 1
    # never trust the exit status alone: writing into the bare directory would "pass"
    local fst; fst=$(findmnt -n -o FSTYPE --mountpoint "$WORK/mnt")
    [ "$fst" = fuse.udf26 ] || { echo "mount point is '$fst', not fuse.udf26"; return 1; }
    stat "$WORK/mnt" >/dev/null || return 1
}

umount_ours() {
    local img="$1"
    fusermount3 -u "$WORK/mnt" && wait_gone "$img"
}

# Metadata listing used to compare trees: path, type, mode, owner, size,
# mtime (seconds), link count (files) and symlink target.
listing() {
    (cd "$1" && timeout 1800 find . -printf '%P|%y|%m|%u|%g|%s|%TY%Tm%Td%TH%TM%TS|%l\n' |
        awk -F'|' -v since="${RECENT:-}" 'BEGIN{OFS="|"} {
            split($7, t, "."); $7 = t[1]; if ($2 == "d") $6 = "-"
            if (since != "" && $7 >= since) $7 = "(changed by the test)"
            print }' |
        LC_ALL=C sort)
}
links() {   # hard link groups: inode numbers differ, so compare group sizes per path
    (cd "$1" && timeout 1800 find . -type f -links +1 -printf '%n %P\n' | LC_ALL=C sort)
}

compare() {   # label src dst
    local label="$1" src="$2" dst="$3" d
    step
    # time limits: a bad directory can send the kernel's udf driver into a loop
    d=$( { timeout 1800 diff -r --no-dereference "$src" "$dst"; [ $? -eq 124 ] && echo "TIMEOUT (directory loop?)"; } 2>&1 | head -20)
    [ -z "$d" ] && pass "$label: contents" || fail "$label: contents" "$d"
    step
    d=$(diff <(listing "$src") <(listing "$dst") | head -20)
    [ -z "$d" ] && pass "$label: metadata" || fail "$label: metadata" "$d"
    step
    d=$(diff <(links "$src") <(links "$dst") | head -20)
    [ -z "$d" ] && pass "$label: hard links" || fail "$label: hard links" "$d"
}

kernel_errors() {   # since the marker
    dmesg | sed -n "/udf-t03-$1/,\$p" | grep -iE 'udf|fuse' |
        grep -viE "udf-t03|mounting volume|detected capacity|No anchor found|Scanning with blocksize" || true
}

# The same changes on the UDF copy and on the reference copy.
mutate() {   # dir
    local d="$1"
    (
        cd "$d" || exit 1
        # delete every 7th regular file, every 13th directory tree (by sorted order)
        find . -type f | LC_ALL=C sort | awk 'NR % 7 == 0' | tr '\n' '\0' | xargs -0 -r rm -f
        find . -mindepth 2 -type d | LC_ALL=C sort | awk 'NR % 13 == 0' | tr '\n' '\0' | xargs -0 -r rm -rf
        # rename every 11th remaining file within its directory, move a few directories
        find . -type f | LC_ALL=C sort | awk 'NR % 11 == 0' | while IFS= read -r f; do mv "$f" "$f.renamed"; done
        find . -mindepth 2 -maxdepth 3 -type d | LC_ALL=C sort | awk 'NR % 17 == 0' | head -20 |
            while IFS= read -r dd; do [ -d "$dd" ] && mv "$dd" "./moved-$(echo "$dd" | md5sum | cut -c1-8)"; done
        # append to some files, truncate others, hard links, a new big file
        find . -type f | LC_ALL=C sort | awk 'NR % 19 == 0' | while IFS= read -r f; do printf 'appended\n' >> "$f"; done
        find . -type f | LC_ALL=C sort | awk 'NR % 23 == 0' | while IFS= read -r f; do truncate -s 100 "$f"; done
        find . -type f | LC_ALL=C sort | awk 'NR % 29 == 0' | while IFS= read -r f; do ln "$f" "$f.hardlink"; done
        mkdir -p new-dir/sub
        head -c 50000000 /opt/udf-test/work/t03-random.bin > new-dir/sub/big.bin
        touch -d '2001-02-03 04:05:06' new-dir/sub/big.bin
    )
}

run_case() {   # name rev bs size_mb src
    local name="$1" rev="$2" bs="$3" size="$4" src="$5"
    local img="$WORK/$name.img" t r out
    echo "-- $name: UDF $rev, $bs-byte blocks, ${size} MB image, source $src ($(du -sh "$src" | cut -f1))"
    rm -f "$img" "$WORK/udf26fs.log"
    dmesg -C 2>/dev/null; echo "udf-t03-$name" > /dev/kmsg

    step
    out=$("$BIN/mkudf26" -q -r "$rev" -b "$bs" -l "t03 $name" "$img" $((size * 1024 * 1024 / bs)) 2>&1)
    [ $? -eq 0 ] && pass "mkudf26" || { fail "mkudf26" "$out"; return; }

    step
    out=$(mount_ours "$img" 2>&1)
    [ $? -eq 0 ] && pass "udf26fs mount" || { fail "udf26fs mount" "$out"; return; }

    step
    t=$(now)
    out=$(rsync -rlptgoH --numeric-ids "$src/" "$WORK/mnt/" 2>&1)
    r=$?
    local bytes; bytes=$(du -sb "$src" | cut -f1)
    [ $r -eq 0 ] && pass "rsync into udf26fs ($(secs "$t") s, $((bytes / 1048576)) MB)" || fail "rsync (exit $r)" "$out"

    step
    t=$(now)
    out=$(umount_ours "$img" 2>&1)
    [ $? -eq 0 ] && pass "unmount, final commit ($(secs "$t") s)" || fail "unmount" "$out"

    step
    out=$(udfinfo "$img" 2>&1)
    echo "$out" | grep -q '^integrity=closed' && pass "udfinfo: closed" || fail "udfinfo" "$out"

    # 3. read back with our driver
    step
    out=$(mount_ours "$img" ro 2>&1)
    if [ $? -eq 0 ]; then
        pass "udf26fs mount read-only"
        t=$(now)
        compare "udf26fs" "$src" "$WORK/mnt"
        echo "        (compare took $(secs "$t") s)"
        umount_ours "$img"
    else
        fail "udf26fs mount read-only" "$out"
    fi

    # 4. read back with the kernel
    step
    out=$(mount -t udf -o ro,loop,uid=0,gid=0 "$img" "$WORK/kmnt" 2>&1)
    if [ $? -eq 0 ]; then
        pass "kernel mount"
        compare "kernel" "$src" "$WORK/kmnt"
        umount "$WORK/kmnt"
    else
        fail "kernel mount" "$out"
    fi

    # 5. changes, compared through the kernel
    if [ "$name" != usr260 ]; then
        rm -rf "$WORK/ref"
        cp -a "$src" "$WORK/ref"
        local since; since=$(date +%Y%m%d%H%M%S)
        step
        out=$(mount_ours "$img" 2>&1) && mutate "$WORK/mnt" 2>&1 && umount_ours "$img" 2>&1
        r=$?
        mutate "$WORK/ref" >/dev/null 2>&1
        [ $r -eq 0 ] && pass "changes on udf26fs" || fail "changes on udf26fs" "$out"
        step
        out=$(udfinfo "$img" 2>&1)
        echo "$out" | grep -q '^integrity=closed' && pass "udfinfo after changes: closed" || fail "udfinfo after changes" "$out"
        if mount -t udf -o ro,loop,uid=0,gid=0 "$img" "$WORK/kmnt" 2>/dev/null; then
            RECENT="$since" compare "kernel after changes" "$WORK/ref" "$WORK/kmnt"
            umount "$WORK/kmnt"
        else
            step; fail "kernel mount after changes"
        fi
        rm -rf "$WORK/ref"
    fi

    step
    out=$(kernel_errors "$name")
    [ -z "$out" ] && pass "no UDF/FUSE errors in the kernel log" || fail "kernel log" "$out"
    step
    out=$(grep -vE 'metadata partition grown' "$WORK/udf26fs.log" 2>/dev/null)
    [ -z "$out" ] && pass "no udf26fs messages" || fail "udf26fs messages" "$out"
    [ -n "${KEEP:-}" ] || rm -f "$img"
}

[ -f "$WORK/../t03-random.bin" ] || head -c 60000000 /dev/urandom > "$WORK/../t03-random.bin"
modprobe udf 2>/dev/null

for c in $CASES; do
    case "$c" in
        man201)     run_case man201     2.01 2048 512   /usr/share/man ;;
        man250-512) run_case man250-512 2.50 512  512   /usr/share/man ;;
        man260)     run_case man260     2.60 2048 512   /usr/share/man ;;
        usr260)     run_case usr260     2.60 2048 10240 /usr ;;
        *) echo "unknown case $c"; FAILS=$((FAILS + 1)) ;;
    esac
done

echo "== t03: $((TOTAL - FAILS))/$TOTAL passed =="
[ "$FAILS" -eq 0 ]
