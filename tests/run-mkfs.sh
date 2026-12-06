#!/bin/bash
# run-mkfs.sh - Test mkudf26 on image files (host only: nothing is mounted).
#
# For every revision x block size x size (and with a duplicate metadata
# mirror), the new volume must:
#   - be accepted by udfinfo (udftools) with the expected revision, block
#     size, label, counts, closed integrity and the free space mkudf26 reported;
#   - be read by our volume layer exactly as udfinfo reads it, and be
#     accepted read-write (x-writable=yes);
#   - not be written at all by that read-write open (nothing changed).
# Bad options and impossible sizes must be refused.
#
# Usage: tests/run-mkfs.sh [mkudf26] [udf-inspect]

set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
MK="${1:-build/mkudf26}"
INSPECT="${2:-build/udf-inspect}"
WORK=build/test-work/mkfs
KEYS="blocksize blocks usedblocks freeblocks numfiles numdirs udfrev udfwriterev integrity accesstype"
mkdir -p "$WORK"
fails=0; total=0

fail() { [ "$bad" -eq 0 ] && echo "  FAIL  $name"; echo "        $*"; bad=1; }

check() {  # check NAME BLOCKS mkudf26-options...
    name="$1"; local blocks="$2"; shift 2
    local img="$WORK/$name.img" out info ours rev bs label free k a b sum
    bad=0; total=$((total + 1))
    rm -f "$img"
    if ! out=$("$MK" "$@" "$img" "$blocks" 2>&1); then
        fail "mkudf26 failed: $out"; fails=$((fails + 1)); return
    fi
    rev=$(sed -n 's/.*-r \([0-9.]*\).*/\1/p' <<<"$* ")
    bs=$(sed -n 's/.*-b \([0-9]*\).*/\1/p' <<<"$* ")
    label=$(sed -n 's/^.*-l \(.*\)$/\1/p' <<<"$*")
    free=$(sed -n 's/^  free  *\([0-9]*\) blocks.*/\1/p' <<<"$out")
    info=$(udfinfo "$img" 2>&1) || fail "udfinfo rejected it: $(tail -1 <<<"$info")"
    grep -qx "udfwriterev=$rev" <<<"$info" || fail "udfinfo: $(grep udfwriterev <<<"$info"), expected $rev"
    grep -qx "blocksize=$bs" <<<"$info" || fail "udfinfo: $(grep blocksize <<<"$info"), expected $bs"
    grep -qx "blocks=$blocks" <<<"$info" || fail "udfinfo: $(grep '^blocks=' <<<"$info"), expected $blocks"
    grep -qx "integrity=closed" <<<"$info" || fail "udfinfo: $(grep integrity <<<"$info")"
    grep -qx "numfiles=0" <<<"$info" && grep -qx "numdirs=1" <<<"$info" || fail "udfinfo: wrong counts"
    grep -qx "freeblocks=$free" <<<"$info" || fail "udfinfo: $(grep freeblocks <<<"$info"), mkudf26 said $free"
    [ -z "$label" ] || grep -qxF "label=$label" <<<"$info" || fail "udfinfo: $(grep '^label=' <<<"$info"), expected $label"

    sum=$(stat -c "%s %.9Y" "$img")   # any write (even of equal data) moves the mtime
    if ! ours=$("$INSPECT" --rw "$img" 2>&1); then
        fail "volume layer: $(tail -1 <<<"$ours")"
    else
        for k in $KEYS; do
            a=$(grep -m1 "^$k=" <<<"$ours"); b=$(grep -m1 "^$k=" <<<"$info")
            [ -n "$b" ] && [ "$a" != "$b" ] && fail "ours: ${a:-<missing>}   udfinfo: $b"
        done
        grep -qx "x-writable=yes" <<<"$ours" || fail "volume layer does not accept it read-write"
        case " $* " in *" -d "*) grep -q "duplicate:1" <<<"$ours" || fail "no duplicate mirror flag";; esac
    fi
    [ "$(stat -c "%s %.9Y" "$img")" = "$sum" ] || fail "a read-write open without changes wrote to the image"
    if [ "$bad" -eq 0 ]; then echo "  PASS  $name"; else fails=$((fails + 1)); fi
    rm -f "$img"
}

refuse() {  # refuse NAME "expected message" mkudf26-arguments...
    local name="$1" msg="$2" out; shift 2
    total=$((total + 1))
    if out=$("$MK" "$@" 2>&1); then
        echo "  FAIL  $name: accepted"; fails=$((fails + 1))
    elif grep -q "$msg" <<<"$out"; then
        echo "  PASS  $name (refused: $msg)"
    else
        echo "  FAIL  $name: wrong message: $out"; fails=$((fails + 1))
    fi
}

echo "-- mkudf26"
for rev in 2.01 2.50 2.60; do
    for bs in 512 1024 2048 4096; do
        check "r$rev-b$bs-64M" $((64 * 1024 * 1024 / bs)) -r $rev -b $bs -l "UDF $rev"
    done
    check "r$rev-min"  700 -r $rev -b 2048
    check "r$rev-4G-512" $((4 * 1024 * 1024 * 2)) -r $rev -b 512 -l "Cuatro gigas ñandú"
done
for rev in 2.50 2.60; do
    check "r$rev-dup"        $((256 * 1024 * 1024 / 2048)) -r $rev -b 2048 -d -l "Espejo"
    check "r$rev-meta4096"   $((256 * 1024 * 1024 / 512))  -r $rev -b 512 -m 4096
    check "r$rev-bigbitmap"  $((8 * 1024 * 1024 * 1024 / 512)) -r $rev -b 512 -l "日本語ラベル"
done
check "r2.60-25G-bdre-size" 12219392 -r 2.60 -b 2048 -d -l "BD-RE 25GB"
for rev in 2.01 2.50 2.60; do      # sparable (CD-RW/DVD-RW): spare packets, sparing tables
    check "r$rev-sparable-cdrw"  300000  -r $rev -b 2048 --sparable -l "CD-RW $rev"
    check "r$rev-sparable-big"   2295104 -r $rev -b 2048 --sparable --spare-blocks 4096 -l "DVD-RW $rev"
done
check "r2.60-sparable-dup" 300000 -r 2.60 -b 2048 --sparable -d -l "Sparable espejo"

surface() {  # surface NAME UDF_FAULTS expected-zones expected-blocks [mkudf26 options]: --check on a damaged image
    name="$1"; local faults="$2" zones="$3" want="$4" img="$WORK/$1.img" out info; shift 4
    bad=0; total=$((total + 1))
    rm -f "$img"; truncate -s 300M "$img"
    if ! out=$(UDF_FAULTS="$faults" "$MK" --check "$@" "$img" 2>&1); then
        fail "mkudf26 failed: $(tail -2 <<<"$out")"
    else
        [ "$zones" -eq 0 ] || grep -q "^WARNING: this disc is damaged" <<<"$out" || fail "no warning: $out"
        info=$(udfinfo "$img" 2>&1) || fail "udfinfo rejected it: $(tail -1 <<<"$info")"
        grep -q "^Created .*: $want blocks of" <<<"$out" || fail "volume: $(grep '^Created' <<<"$out"), expected $want blocks"
        grep -qx "integrity=closed" <<<"$info" || fail "udfinfo: $(grep integrity <<<"$info")"
        out=$("$INSPECT" "$img" 2>&1)
        if [ "$zones" -eq 0 ]; then
            ! grep -q "damaged zone" <<<"$out" || fail "zones recorded on a sound image: $out"
        else
            grep -q "^udf: $zones damaged zone(s) recorded" <<<"$out" || fail "volume layer: $(grep -i zone <<<"$out" || echo no zones)"
        fi
    fi
    if [ "$bad" -eq 0 ]; then echo "  PASS  $name"; else fails=$((fails + 1)); fi
    rm -f "$img"
}

echo "-- mkudf26 --check (surface test on damaged images)"
surface check-sound   ""                             0 153600
surface check-middle  "w:70000+10240"                1 153600
surface check-two     "w:40000+2000,w:100000+600"    2 153600 -r 2.01
surface check-end     "w:150000+3600"                0 149504
surface check-both    "w:60000+3000,w:152000+1600"   1 151552 -r 2.50

refuse bad-rev      "unsupported UDF revision" -r 1.50 "$WORK/x.img" 1000
refuse bad-bs       "block size must be"       -b 3000 "$WORK/x.img" 1000
refuse too-small    "too small"                -r 2.60 "$WORK/x.img" 300
refuse long-label   "label too long"           -l "$(printf 'L%.0s' {1..40})" "$WORK/x.img" 10000
refuse dup-201      "need UDF 2.50"            -r 2.01 -d "$WORK/x.img" 10000
refuse no-such-dev  "cannot open"              /nonexistent/dev
refuse spare-wo     "needs a medium rewritten" --sparable -w "$WORK/x.img" 10000
refuse spare-huge   "too large for the sparing" --spare-blocks 2000000 "$WORK/x.img" 3000000
rm -f "$WORK/x.img"

echo "-- mkudf26: $((total - fails))/$total passed"
[ $fails -eq 0 ]
