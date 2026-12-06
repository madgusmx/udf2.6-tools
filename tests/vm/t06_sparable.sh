#!/bin/bash
# t06_sparable.sh - udf26fs on sparable partitions (CD-RW/DVD-RW as Windows
# and mkudffs format them), in the test VM.
#
# An image made by mkudffs (--media-type=cdrw: sparable partition, sparing
# tables, spare area) is filled by udf26fs, read back by the in-tree udf; a
# packet holding a file is then relocated as a drive would (copied to a free
# spare packet, recorded in every copy of the table, the original
# overwritten with garbage): udf26fs must read the file intact, and a file
# rewritten through udf26fs must land in the spare packet, where the in-tree
# udf reads it too.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t06
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }
fuse_down() { fusermount3 -u f; for i in $(seq 120); do pgrep -x udf26fs >/dev/null || break; sleep 0.5; done; }
hashes() { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
pattern() { python3 -c "import sys
for i in range($2): sys.stdout.write(('$1-%06d' % i).ljust(2048, '.'))"; }

command -v mkudffs >/dev/null || { echo "  SKIP  mkudffs not installed"; exit 0; }
mkdir -p "$WORK" && cd "$WORK" || exit 1
fusermount3 -uq f 2>/dev/null; umount -q u 2>/dev/null
mkdir -p f u

# mkudffs makes sparable volumes up to 2.01 only; mkudf26 --sparable also 2.50 and 2.60
# (spare packets under the metadata partition)
mkfs() {   # variant image
    case $1 in
        mkudffs-2.01) mkudffs --media-type=cdrw --udfrev=0x0201 --label=t06 "$2" 300000 ;;
        mkudf26-*)    "$BIN/mkudf26" -q --sparable -r "${1#mkudf26-}" -l t06 "$2" 300000 ;;
    esac >mkfs.log 2>&1
}
for v in mkudffs-2.01 mkudf26-2.01 mkudf26-2.50 mkudf26-2.60; do
    img=$WORK/$v.img
    rm -f "$img"
    if ! mkfs $v "$img"; then
        bad "$v: format: $(tail -2 mkfs.log)"; continue
    fi
    # 1. udf26fs writes, the in-tree udf reads
    if ! "$BIN/udf26fs" "$img" f 2>fuse.err; then bad "$v: udf26fs mount: $(tail -2 fuse.err)"; continue; fi
    if mount | grep -q " $WORK/f .*\bro\b"; then bad "$v: udf26fs mounted read-only"; fuse_down; continue; fi
    cp -r /usr/share/doc/bash f/
    pattern SPARED 200 > f/spared.bin
    pattern OTHER 300 > f/other.bin
    fuse_down
    mount -t udf -o loop,ro "$img" u && hashes u > intree.sha && umount u
    (cd /usr/share/doc && find bash -type f -print0 | sort -z | xargs -0 sha256sum) | sed 's|  bash/|  ./bash/|' > want.sha
    pattern SPARED 200 | sha256sum | sed 's|-$|./spared.bin|' >> want.sha
    pattern OTHER 300 | sha256sum | sed 's|-$|./other.bin|' >> want.sha
    sort -k2 want.sha -o want.sha; sort -k2 intree.sha -o intree.sha
    diff -q want.sha intree.sha >/dev/null && ok "$v: written by udf26fs, read intact by the in-tree udf ($(wc -l < intree.sha) files)" ||
        bad "$v: the in-tree udf reads something else"

    # 2. a packet relocated by the drive
    if ! python3 /opt/udf-test/vm/spare_inject.py "$img" SPARED-000040 >inject.out 2>&1; then
        bad "$v: spare_inject.py: $(cat inject.out)"; continue
    fi
    "$BIN/udf26fs" -o ro "$img" f 2>fuse.err || { bad "$v: udf26fs mount after relocation"; continue; }
    hashes f | sort -k2 > fuse.sha
    fuse_down
    diff -q want.sha fuse.sha >/dev/null && ok "$v: udf26fs follows the sparing table ($(cut -d';' -f1 inject.out))" ||
        bad "$v: udf26fs reads the relocated packet wrong"
    grep -q "relocated to spare packets" fuse.err && ok "$v: udf26fs reports the relocated packet" ||
        bad "$v: no report of the relocated packet"

    # 3. rewriting the relocated file through udf26fs: the new data goes to the spare packet
    "$BIN/udf26fs" "$img" f 2>fuse.err || { bad "$v: udf26fs rw mount after relocation"; continue; }
    python3 - f/spared.bin <<'PY'
import sys
with open(sys.argv[1], 'r+b') as f:
    for i in range(30, 60):
        f.seek(i * 2048)
        f.write(('REWRITTEN-%06d' % i).ljust(2048, '#').encode())
PY
    sha_new=$(sha256sum < f/spared.bin)
    fuse_down
    mount -t udf -o loop,ro "$img" u && sha_u=$(sha256sum < u/spared.bin) && hashes u | sort -k2 > intree2.sha && umount u
    [ "$sha_u" = "$sha_new" ] && ok "$v: data rewritten in place in a relocated packet, read back by the in-tree udf" ||
        bad "$v: the in-tree udf reads the rewritten file differently"
    grep -v spared.bin want.sha > w2; grep -v spared.bin intree2.sha > i2
    diff -q w2 i2 >/dev/null && ok "$v: the other files are untouched" || bad "$v: other files changed"
    # the garbage at the original place must still be there: the write went to the spare packet
    python3 - "$img" <<'PY' && ok "$v: the original (relocated) packet was not written" || bad "$v: the original packet was written"
import sys
d = open(sys.argv[1], 'rb').read()
sys.exit(0 if b'\xEE' * 65536 in d else 1)
PY

    # 4. a write that fails: the packet moves to a spare packet (the medium's own mechanism)
    rm -f "$img"
    mkfs $v "$img" || { bad "$v: format (4)"; continue; }
    pstart=$("$BIN/udf-inspect" "$img" 2>/dev/null | sed -n 's/^x-partition0=.* start:\([0-9]*\) .*/\1/p')
    badblk=$((pstart + 2048 + 5))
    rm -f fuse.log; UDF_FAULTS="w:$badblk+1/0x100000" "$BIN/udf26fs" -o log=$WORK/fuse.log "$img" f 2>fuse.err || { bad "$v: udf26fs mount (4)"; continue; }
    pattern BIG 10240 > f/big.bin
    sha_big=$(sha256sum < f/big.bin)
    fuse_down
    if grep -q "packet .* moved to spare packet" fuse.log; then
        ok "$v: write failure at block $badblk: $(grep -o 'packet [0-9]* moved to spare packet at [0-9]*' fuse.log | head -1)"
    else
        bad "$v: no packet moved"; grep udf: fuse.log | tail -5 | sed 's/^/        /'
    fi
    "$BIN/udf-inspect" "$img" 2>/dev/null | grep -q "x-pmap0=sparable.* relocated:1 " &&
        ok "$v: udf-inspect: $("$BIN/udf-inspect" "$img" 2>/dev/null | grep -o 'spares:.*')" ||
        bad "$v: udf-inspect does not show the relocation: $("$BIN/udf-inspect" "$img" 2>&1 | grep pmap)"
    mount -t udf -o loop,ro "$img" u && sha_u=$(sha256sum < u/big.bin); umount u
    [ "$sha_u" = "$sha_big" ] && ok "$v: the in-tree udf reads the file through the new sparing table" ||
        bad "$v: the in-tree udf reads big.bin differently"
    "$BIN/udf26fs" -o ro "$img" f 2>fuse.err && sha_f=$(sha256sum < f/big.bin); fuse_down
    [ "$sha_f" = "$sha_big" ] && grep -q "1 packet(s) of 32 blocks relocated" fuse.err &&
        ok "$v: udf26fs remounts and reads it the same" || bad "$v: udf26fs after the move: $(grep udf: fuse.err | head -2)"

    # 5. 2.50+: a write that fails inside the metadata partition (file entries,
    # directories): damaged zones cannot move these yet, spare packets can
    case $v in *-2.5*|*-2.6*) ;; *) continue ;; esac
    mkfs $v "$img" || { bad "$v: format (5)"; continue; }
    mstart=32         # the metadata extent mkudf26 makes (FSD and root at its start)
    badblk=$((pstart + mstart + 3))
    rm -f fuse.log; UDF_FAULTS="w:$badblk+1/0x100000" "$BIN/udf26fs" -o log=$WORK/fuse.log "$img" f 2>fuse.err ||
        { bad "$v: udf26fs mount (5)"; continue; }
    mkdir -p f/d1 f/d2; for i in $(seq 200); do echo "file $i" > f/d$((i % 2 + 1))/n$i; done
    fuse_down
    grep -q "packet .* moved to spare packet" fuse.log &&
        ok "$v: metadata write failure at block $badblk: $(grep -o 'packet [0-9]* moved to spare packet at [0-9]*' fuse.log | head -1)" ||
        { bad "$v: no packet moved (metadata)"; grep udf: fuse.log | tail -4 | sed 's/^/        /'; }
    "$BIN/udf26fs" -o ro "$img" f 2>fuse.err
    n=$(find f/d1 f/d2 -type f | wc -l); c=$(cat f/d1/n2 f/d2/n101 2>/dev/null | tr '\n' ' ')
    fuse_down
    [ "$n" = 200 ] && [ "$c" = "file 2 file 101 " ] && ok "$v: all 200 entries readable after remounting" ||
        bad "$v: after remounting: $n entries, '$c'"
    mount -t udf -o loop,ro "$img" u 2>/dev/null && n=$(find u/d1 u/d2 -type f | wc -l) && umount u
    [ "$n" = 200 ] && ok "$v: the in-tree udf reads all 200 entries" || bad "$v: the in-tree udf sees $n entries"
done

echo "t06: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
