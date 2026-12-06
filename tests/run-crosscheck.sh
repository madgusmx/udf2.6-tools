#!/bin/bash
# run-crosscheck.sh - Compare what our volume layer reads with udfinfo (udftools).
#
# For every image in the fixture set, the fields both tools report must match
# exactly. Images come from:
#   - mkudffs (udftools), generated here: UDF 2.01 with several block sizes;
#   - tests/fixtures/images/*.img: reference images (e.g. formatted by Windows)
#     with an optional <name>.expect file listing extra key=value checks, or a
#     <name>.reject file holding the error message the image must be rejected with
#     (tools/vm/win-make-refs.sh regenerates the Windows images).
#
# Usage: tests/run-crosscheck.sh [udf-inspect binary]
# Runs on the host: images are only read, nothing is mounted.

set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
INSPECT="${1:-build/udf-inspect}"
WORK=build/test-work/crosscheck
MKUDFFS=/usr/sbin/mkudffs
KEYS="blocksize blocks usedblocks freeblocks numfiles numdirs udfrev udfwriterev integrity accesstype"
mkdir -p "$WORK"
fails=0; total=0

check_image() {  # check_image NAME IMAGE
    local name="$1" img="$2" got want k a b bad=0
    total=$((total + 1))
    if ! got=$("$INSPECT" "$img" 2>"$WORK/$name.err"); then
        echo "  FAIL  $name: udf-inspect: $(tail -1 "$WORK/$name.err")"; fails=$((fails + 1)); return
    fi
    want=$(udfinfo "$img" 2>/dev/null)
    for k in $KEYS; do
        a=$(grep -m1 "^$k=" <<<"$got"); b=$(grep -m1 "^$k=" <<<"$want")
        if [ -n "$b" ] && [ "$a" != "$b" ]; then
            [ $bad -eq 0 ] && echo "  FAIL  $name"
            echo "        ours: ${a:-<missing>}   udfinfo: $b"; bad=1
        fi
    done
    if [ -f "${img%.img}.expect" ]; then
        while IFS= read -r line; do
            [ -z "$line" ] || [[ "$line" == \#* ]] && continue
            if ! grep -qxF "$line" <<<"$got"; then
                [ $bad -eq 0 ] && echo "  FAIL  $name"
                echo "        expected: $line"; bad=1
            fi
        done <"${img%.img}.expect"
    fi
    if [ $bad -eq 0 ]; then echo "  PASS  $name"; else fails=$((fails + 1)); fi
}

check_rejected() {  # check_rejected NAME IMAGE "expected message"
    local name="$1" img="$2" msg="$3"
    total=$((total + 1))
    if "$INSPECT" "$img" >/dev/null 2>"$WORK/$name.err"; then
        echo "  FAIL  $name: accepted, should be rejected ($msg)"; fails=$((fails + 1))
    elif grep -q "$msg" "$WORK/$name.err"; then
        echo "  PASS  $name (rejected: $msg)"
    else
        echo "  FAIL  $name: wrong error: $(head -1 "$WORK/$name.err")"; fails=$((fails + 1))
    fi
}

mk() {  # mk NAME BLOCKS mkudffs-options...
    local name="$1" blocks="$2"; shift 2
    rm -f "$WORK/$name.img"
    $MKUDFFS "$@" --new-file "$WORK/$name.img" "$blocks" >/dev/null 2>&1 ||
        { echo "  SKIP  $name: mkudffs failed"; return 1; }
}

echo "-- volume cross-check against udfinfo"
mk hd201-2k   65536  --media-type=hd --udfrev=2.01 --blocksize=2048 && check_image hd201-2k   "$WORK/hd201-2k.img"
mk hd201-512  262144 --media-type=hd --udfrev=2.01 --blocksize=512  && check_image hd201-512  "$WORK/hd201-512.img"
mk hd201-4k   32768  --media-type=hd --udfrev=2.01 --blocksize=4096 && check_image hd201-4k   "$WORK/hd201-4k.img"
mk hd201-big  1048576 --media-type=hd --udfrev=2.01 --blocksize=2048 && check_image hd201-big  "$WORK/hd201-big.img"
mk dvdram201  65536  --media-type=dvdram --udfrev=2.01             && check_image dvdram201  "$WORK/dvdram201.img"
mk bdr250     65536  --media-type=bdr --udfrev=2.50                && check_image bdr250     "$WORK/bdr250.img"
mk bdr260     65536  --media-type=bdr --udfrev=2.60                && check_image bdr260     "$WORK/bdr260.img"
mk dvdrw201   65536  --media-type=dvdrw --udfrev=2.01              && check_image dvdrw201   "$WORK/dvdrw201.img"   # sparable
mk cdrw201    65536  --media-type=cdrw --udfrev=2.01               && check_image cdrw201    "$WORK/cdrw201.img"    # sparable

for img in tests/fixtures/images/*.img; do
    [ -e "$img" ] || continue
    if [ -f "${img%.img}.reject" ]; then
        check_rejected "fixture:$(basename "$img" .img)" "$img" "$(head -1 "${img%.img}.reject")"
    else
        check_image "fixture:$(basename "$img" .img)" "$img"
    fi
done

echo "-- cross-check: $((total - fails))/$total passed"
[ $fails -eq 0 ]
