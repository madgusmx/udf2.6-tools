#!/bin/bash
# writeonce.sh - a blank write-once disc (CD-R, DVD-R, DVD+R, BD-R), as root,
# on this machine. It is used up.
#
#   sudo tests/writeonce.sh /dev/srN [SPEED]
#
# mkudf26, a first session through udf26fs, a second one that changes, adds
# and removes; each is read back by udf26fs, by the udf of the kernel and by
# fsck.udf26. Then the disc is closed and read once more.
set -uo pipefail
DEV=$1 SPEED=${2:-}; ROOT=$(cd "$(dirname "$0")/.." && pwd); BIN=${UDF_BIN:-$ROOT/build/bin}
W=$ROOT/build/writeonce-test; mkdir -p "$W/m" "$W/src"; cd "$W" || exit 2
P=0 F=0
ok() { P=$((P + 1)); echo "  PASS  $*"; }
bad() { F=$((F + 1)); echo "  FAIL  $*"; }
sums() { (cd "$1" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum); }
gone() { for _ in $(seq 1200); do pgrep -f "udf26fs.*$DEV" >/dev/null || return 0; sleep 0.5; done; return 1; }
opt() { echo "$1${SPEED:+${1:+,}speed=$SPEED}"; }
compare() {     # WHO
    if sums m > got.sha && cmp -s want.sha got.sha; then ok "$1 reads the same ($(wc -l < got.sha) files)"
    else bad "$1 reads differently"; diff want.sha got.sha | head -5; fi
}
read_all() {    # WHEN
    "$BIN/udf26fs" -o ro "$DEV" m && compare "$1: udf26fs" || bad "$1: udf26fs does not mount"
    fusermount3 -u m; gone
    # the kernel measured the disc when it went in, blank: have it measured again
    "$BIN/tools/udf-drive" --reread "$DEV" >/dev/null 2>&1; udevadm settle; sleep 2
    if mount -t udf -o ro "$DEV" m 2>err; then compare "$1: the kernel's udf"; umount m; else bad "$1: the kernel's udf: $(cat err)"; fi
    out=$("$BIN/tools/fsck.udf26" -n "$DEV" 2>&1); grep -q 'no problems' <<<"$out" && ok "$1: fsck.udf26: $(tail -1 <<<"$out")" || bad "$1: fsck.udf26: $(tail -2 <<<"$out")"
}
"$BIN/tools/udf-drive" "$DEV" | grep -E '^(profile|disc|track|writable)'
"$BIN/tools/mkudf26" ${SPEED:+--speed $SPEED} --plain -w -l "write once" "$DEV" && ok "mkudf26 -w" || { bad mkudf26; exit 1; }
rm -rf src; mkdir -p src/d; cp -r /usr/share/man/man1 src/d/ 2>/dev/null
head -c 30000000 /dev/urandom > src/big.bin; echo "session one" > src/one.txt; : > src/empty; sums src > want.sha
t=$(date +%s)
"$BIN/udf26fs" -o "$(opt rw,close)" "$DEV" m && cp -r src/. m/ && ok "first session: written" || bad "first session: $(ls m | head -3)"
fusermount3 -u m; gone && ok "first session: unmounted, $(($(date +%s) - t)) s" || bad "udf26fs does not end"
read_all "first session"
echo "session two" > src/two.txt; echo "more" >> src/one.txt; rm src/empty; mv src/big.bin src/d/moved.bin; sums src > want.sha
"$BIN/udf26fs" -o "$(opt rw,close)" "$DEV" m && cp src/two.txt m/ && echo more >> m/one.txt && rm m/empty && mv m/big.bin m/d/moved.bin && ok "second session: changed" || bad "second session"
fusermount3 -u m; gone
read_all "second session"
"$BIN/tools/udf-drive" --noeject --close "$DEV" >err 2>&1; "$BIN/tools/udf-drive" "$DEV" | grep -E '^disc'
read_all "closed"
echo "== write once: $P passed, $F failed =="
[ $F = 0 ]
