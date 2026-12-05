#!/bin/bash
# win-check-image.sh - Have Windows check a UDF image written by our code.
#
#   tools/vm/win-check-image.sh [-p OUT.img] VMID WINDOWS_SSH DISK IMAGE [SHAFILE]
#
# With -p, after a clean check Windows also writes the reference test tree
# (win-populate.ps1) into the volume, chkdsk runs again, and the result is
# saved as OUT.img with OUT.sha (hashes as Windows read the files back), so
# the host can check what Windows wrote into our volume.
#
# Copies IMAGE over the partition of spare disk DISK (scsiDISK in the VM,
# Windows disk number DISK, as prepared by win-make-refs.sh: MBR + one
# partition of exactly the image size), brings it online, runs a read-only
# `chkdsk` and, with SHAFILE (sha256 + path lines), compares every file.
# Exit status 0 only if chkdsk finds no problems and every hash matches.
# The disk's previous contents are overwritten.

set -euo pipefail
OUTIMG=""
if [ "${1:-}" = "-p" ]; then OUTIMG="$2"; shift 2; fi
VMID="${1:?usage: $0 VMID WINDOWS_SSH DISK IMAGE [SHAFILE]}"
WIN="${2:?}"; n="${3:?}"; IMG="${4:?}"; SHA="${5:-}"
. "$(dirname "$0")/win-lib.sh"
trim() { tr -d '\r\n '; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

vol=$(sudo qm config "$VMID" | sed -n "s/^scsi$n: \([^,]*\),.*/\1/p")
lv=$(sudo pvesm path "$vol")
off=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).Offset" | trim)
size=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).Size" | trim)
[ "$(stat -c %s "$IMG")" = "$size" ] || { echo "image size $(stat -c %s "$IMG") != partition size $size" >&2; exit 2; }

log "writing $(basename "$IMG") to disk $n (offline)"
wsh "Set-Disk -Number $n -IsOffline \$true" >/dev/null
sudo dd if="$IMG" of="$lv" bs=1M oflag=seek_bytes seek="$off" conv=notrunc,fsync status=none
wsh "Set-Disk -Number $n -IsOffline \$false" >/dev/null
sleep 5
letter=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).DriveLetter" | trim)
log "mounted as ${letter}: ($(wsh "(Get-Volume -DriveLetter $letter).FileSystem" | trim))"

rc=0
chkdsk() {
    local out
    out=$(wsh "chkdsk ${letter}:; \"exit=\$LASTEXITCODE\"" | tr -d '\r')
    echo "$out" | sed -E 's/[0-9]+ percent completed.[ ]*//g; s/^/    chkdsk: /' | grep -v ': *$'
    grep -q '^exit=0$' <<<"$out" || { log "chkdsk reported problems"; return 1; }
}
chkdsk || rc=1

if [ -n "$SHA" ]; then
    got=$(wsh "[Console]::OutputEncoding = [Text.Encoding]::UTF8; Get-ChildItem -Recurse -File ${letter}:\\ | ForEach-Object {
        \$h = (Get-FileHash -Algorithm SHA256 -LiteralPath \$_.FullName).Hash.ToLower()
        \"\$h  \$(\$_.FullName.Substring(3).Replace([char]92, [char]47))\" }" | tr -d '\r' | sort)
    # Names with characters Windows does not allow (: \ * ? " < > |) are shown by
    # Windows translated as UDF specifies (illegal -> '_', then '#' + 4-digit CRC
    # before the extension); the name on the medium is unchanged. Those must
    # match by contents and translated stem; every other name exactly.
    illegal='[:\\*?"<>|]'
    # Names that differ only in case (nan.3.gz, NAN.3.gz) are listed by Windows
    # but both open the same file: their hashes cannot be checked from Windows.
    caseclash=$(cut -c67- "$SHA" | tr 'A-Z' 'a-z' | LC_ALL=C sort | uniq -d)
    drop_clash() { if [ -n "$caseclash" ]; then awk 'NR == FNR { c[$0] = 1; next } !(tolower(substr($0, 67)) in c)' <(echo "$caseclash") -; else cat; fi; }
    got=$(echo "$got" | drop_clash)
    exp_ok=$(LC_ALL=C sort "$SHA" | drop_clash | awk -v re="$illegal" '{ n = substr($0, 67) } n !~ re')
    exp_tr=$(LC_ALL=C sort "$SHA" | drop_clash | awk -v re="$illegal" '{ n = substr($0, 67) } n ~ re')
    got_ok=$(echo "$got" | grep -vE '#[0-9A-F]{4}(\.[^/]*)?$' | LC_ALL=C sort)
    got_tr=$(echo "$got" | grep -E '#[0-9A-F]{4}(\.[^/]*)?$' | LC_ALL=C sort)
    norm_exp() { awk '{ h = $1; n = substr($0, 67); gsub(/[:\\*?"<>|]+/, "_", n); print h "  " n }' | LC_ALL=C sort; }
    norm_got() { sed -E 's/#[0-9A-F]{4}(\.[^/]*)?$/\1/' | LC_ALL=C sort; }
    if diff <(echo "$exp_ok") <(echo "$got_ok") >/dev/null &&
       diff <(echo "$exp_tr" | grep . | norm_exp) <(echo "$got_tr" | grep . | norm_got) >/dev/null; then
        log "all $(wc -l <"$SHA") file hashes match ($(echo "$exp_tr" | grep -c .) names translated by Windows, $(echo "$caseclash" | grep -c .) case-only clashes not checkable from Windows)"
    else
        log "file hashes differ:"
        diff <(echo "$exp_ok") <(echo "$got_ok") | head -10
        diff <(echo "$exp_tr" | grep . | norm_exp) <(echo "$got_tr" | grep . | norm_got) | head -10
        rc=1
    fi
fi
if [ -n "$OUTIMG" ] && [ $rc -eq 0 ]; then
    log "Windows writes the test tree"
    if wsh_ps "$(dirname "$0")/win-populate.ps1" "$letter" >"${OUTIMG%.img}.sha"; then
        log "  $(wc -l <"${OUTIMG%.img}.sha") files written"
        chkdsk || rc=1
        wsh "Set-Disk -Number $n -IsOffline \$true" >/dev/null
        sleep 2
        sudo dd if="$lv" of="$OUTIMG" bs=1M iflag=skip_bytes,count_bytes skip="$off" count="$size" status=none
        sudo chown "$(id -u):$(id -g)" "$OUTIMG"
        wsh "Set-Disk -Number $n -IsOffline \$false" >/dev/null
        log "  saved $OUTIMG"
    else
        log "Windows could not write the test tree"; rc=1
    fi
fi
[ $rc -eq 0 ] && log "PASS" || log "FAIL"
exit $rc
