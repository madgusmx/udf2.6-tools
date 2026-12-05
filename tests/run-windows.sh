#!/bin/bash
# run-windows.sh - Interoperability battery with Windows (and the Linux kernel).
#
#   1. A populated Windows volume rewritten by our space code
#      (build/test-work/space-win250-roundtrip.img, from test_space): chkdsk
#      clean, every file hash intact.
#   2. For UDF 2.50 and 2.60: mkudf26 formats a volume; Windows chkdsks it,
#      writes the reference test tree into it and chkdsks it again; on the
#      host udfinfo and our volume layer must agree on the result; in the
#      Linux test VM the kernel must read every file Windows wrote, intact.
#   3. For UDF 2.50 and 2.60: udf26fs (in the Linux VM) writes a real tree
#      (/usr/share/man, ~10000 files, plus hard links) into a fresh volume
#      whose metadata partition starts at 32 blocks and has to grow; Windows
#      chkdsks it and checks every file hash, writes its own test tree into
#      it and chkdsks again; udf26fs then reads back every file Windows wrote.
#
# Usage: tests/run-windows.sh [case...]      (default: all cases, in this order)
#   roundtrip          1. our space code on the populated Windows volume
#   mk2.50 mk2.60      2. mkudf26 volume -> Windows writes -> Linux reads
#   ours2.50 ours2.60  3. udf26fs writes (growing metadata) -> Windows checks and writes -> udf26fs reads
#   mk ours            shorthands for both revisions of 2. or 3.
#   --list             print the cases and exit
#
# Env:  WIN_VMID (Proxmox id of the Windows VM), WIN (user@host of it, SSH),
#       WIN_DISK (1: a spare 1 GiB disk prepared by tools/vm/win-make-refs.sh),
#       UDF_VM (user@host of the Linux test VM); all required but WIN_DISK
# Log:  tests/results/windows-<timestamp>.log

set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
VMID="${WIN_VMID:?set WIN_VMID}"; WIN="${WIN:?set WIN=user@host of the Windows VM}"; DISK="${WIN_DISK:-1}"
LVM="${UDF_VM:?set UDF_VM=user@host of the Linux test VM}"
W=build/test-work/win
LOG="tests/results/windows-$(date +%Y%m%d-%H%M%S).log"
mkdir -p "$W" tests/results
fails=0; total=0
step() { echo "-- $*" | tee -a "$LOG"; }
result() { total=$((total + 1)); if [ "$1" -eq 0 ]; then echo "  PASS  $2" | tee -a "$LOG"; else echo "  FAIL  $2" | tee -a "$LOG"; fails=$((fails + 1)); fi; }

ALL_CASES="roundtrip mk2.50 mk2.60 ours2.50 ours2.60"
CASES=""
for a in "$@"; do
    case "$a" in
        --list) echo "$ALL_CASES"; exit 0 ;;
        mk|ours) CASES="$CASES ${a}2.50 ${a}2.60" ;;
        roundtrip|mk2.50|mk2.60|ours2.50|ours2.60) CASES="$CASES $a" ;;
        *) echo "unknown case '$a' (cases: $ALL_CASES; shorthands: mk ours)" >&2; exit 2 ;;
    esac
done
[ -n "$CASES" ] || CASES="$ALL_CASES"
want() { [[ " $CASES " == *" $1 "* ]]; }

echo "== Windows interoperability $(date -Is), commit $(git rev-parse --short HEAD)$(git diff --quiet || echo '+dirty') ==" | tee "$LOG"
echo "   cases:$CASES" | tee -a "$LOG"
make -s tools >/dev/null || { echo "build failed" | tee -a "$LOG"; exit 2; }
size=$(ssh -o BatchMode=yes "$WIN" "(Get-Partition -DiskNumber $DISK | Select -First 1).Size" | tr -d '\r\n ')
[ -n "$size" ] || { echo "Windows VM not reachable or disk $DISK not prepared" | tee -a "$LOG"; exit 2; }
blocks=$((size / 512))

rt=build/test-work/space-win250-roundtrip.img
if want roundtrip && [ -f "$rt" ]; then
    step "our space code on a Windows volume"
    tools/vm/win-check-image.sh "$VMID" "$WIN" "$DISK" "$rt" tests/fixtures/images/win250-populated.sha >>"$LOG" 2>&1
    result $? "Windows round trip: chkdsk + 315 file hashes"
fi

for rev in 2.50 2.60; do
    want "mk$rev" || continue
    img="$W/mk$rev.img"; out="$W/mk$rev-win.img"
    step "mkudf26 UDF $rev ($blocks blocks of 512 bytes)"
    rm -f "$img"
    build/bin/tools/mkudf26 -q -r "$rev" -b 512 -l "mkudf26 $rev" "$img" "$blocks" >>"$LOG" 2>&1
    tools/vm/win-check-image.sh -p "$out" "$VMID" "$WIN" "$DISK" "$img" >>"$LOG" 2>&1
    result $? "$rev: Windows chkdsk, writes 315 files, chkdsk again"
    [ -f "$out" ] || continue
    k="^(blocksize|freeblocks|usedblocks|numfiles|numdirs|integrity|udfwriterev)="
    diff <(udfinfo "$out" | grep -E "$k") <(build/bin/tools/udf-inspect --rw "$out" | grep -E "$k") >>"$LOG" 2>&1
    result $? "$rev: after Windows writes, our volume layer = udfinfo"
    ssh "$LVM" 'mkdir -p /opt/udf-test/work/win/m' &&
        rsync -S --inplace "$out" "${out%.img}.sha" "$LVM:/opt/udf-test/work/win/" &&
        ssh "$LVM" "cd /opt/udf-test/work/win && mk=win-\$\$-\$(date +%s) && echo \$mk > /dev/kmsg &&
            mount -t udf -o loop,ro,bs=512 $(basename "$out") m &&
            (cd m && timeout 300 sha256sum -c --quiet ../$(basename "${out%.img}.sha")); r=\$?; umount m
            ! dmesg | sed -n \"/\$mk/,\\\$p\" | grep -i udf | grep -iE 'error|corrupt|bad|fail' && exit \$r" >>"$LOG" 2>&1
    result $? "$rev: Linux kernel reads every file Windows wrote, intact, clean kernel log"
done

# 3. written by udf26fs
lw=/opt/udf-test/work/win
if want ours2.50 || want ours2.60; then
    make -s all >/dev/null || { echo "build failed" | tee -a "$LOG"; exit 2; }
    ssh "$LVM" "mkdir -p $lw/m /opt/udf-test/bin" && scp -q build/bin/udf26fs build/bin/tools/mkudf26 "$LVM:/opt/udf-test/bin/"
fi
for rev in 2.50 2.60; do
    want "ours$rev" || continue
    img="ours$rev.img"; out="$W/ours$rev-win.img"
    step "udf26fs writes /usr/share/man into a fresh UDF $rev volume (metadata partition 32 blocks)"
    ssh "$LVM" "set -e; cd $lw; B=/opt/udf-test/bin
        fusermount3 -u m 2>/dev/null || true
        rm -f $img; \$B/mkudf26 -q -r $rev -b 512 -m 32 -l 'udf26fs $rev' $img $blocks
        \$B/udf26fs -o log=$lw/udf26fs.log $img m
        [ \"\$(findmnt -n -o FSTYPE --mountpoint m)\" = fuse.udf26 ]
        rsync -rtL /usr/share/man/ m/man/
        mkdir -p m/links; for f in m/man/man1/ls.1.gz m/man/man8/mount.8.gz; do ln \$f m/links/; done
        (cd m && find . -type f -printf '%P\\0' | xargs -0 sha256sum | sed 's|  \\./|  |') > ours$rev.sha
        echo \"\$(wc -l < ours$rev.sha) files\"
        fusermount3 -u m; while pgrep -f \"^\$B/udf26fs .* $img \" >/dev/null; do sleep 0.5; done
        udfinfo $img | grep -E '^(integrity|numfiles|numdirs|freeblocks)='" >>"$LOG" 2>&1
    result $? "$rev: udf26fs wrote the tree and closed the volume"
    rsync -S "$LVM:$lw/$img" "$LVM:$lw/ours$rev.sha" "$W/" >>"$LOG" 2>&1
    k="^(blocksize|freeblocks|usedblocks|numfiles|numdirs|integrity|udfwriterev)="
    diff <(udfinfo "$W/$img" | grep -E "$k") <(build/bin/tools/udf-inspect --rw "$W/$img" | grep -E "$k") >>"$LOG" 2>&1
    result $? "$rev: udfinfo = our volume layer"
    grep -q "metadata partition grown" <(ssh "$LVM" "cat $lw/udf26fs.log") && echo "    (metadata partition grew)" | tee -a "$LOG"
    tools/vm/win-check-image.sh -p "$out" "$VMID" "$WIN" "$DISK" "$W/$img" "$W/ours$rev.sha" >>"$LOG" 2>&1
    result $? "$rev: Windows chkdsk + every hash, writes its tree, chkdsk again"
    [ -f "$out" ] || continue
    # Windows' listing covers the whole volume, our files under the names it shows
    # (translated): keep only its own tree (outside man/ and links/), and check
    # our files separately under their real names.
    grep -vE '^[0-9a-f]{64}  (man|links)/' "${out%.img}.sha" > "${out%.img}-own.sha"
    rsync -S --inplace "$out" "${out%.img}-own.sha" "$LVM:$lw/" &&
        ssh "$LVM" "cd $lw && B=/opt/udf-test/bin && \$B/udf26fs -o ro $(basename "$out") m &&
            (cd m && timeout 300 sha256sum -c --quiet ../$(basename "${out%.img}-own.sha") &&
             timeout 600 sha256sum -c --quiet ../ours$rev.sha); r=\$?
            echo \"\$(wc -l < $(basename "${out%.img}-own.sha")) files by Windows, \$(wc -l < ours$rev.sha) of ours checked\"
            fusermount3 -u m; exit \$r" >>"$LOG" 2>&1
    result $? "$rev: udf26fs reads every file Windows wrote, and all of ours, after Windows wrote"
    rm -f "$W/$img"
done

echo "== windows: $((total - fails))/$total passed, log: $LOG ==" | tee -a "$LOG"
[ $fails -eq 0 ]
