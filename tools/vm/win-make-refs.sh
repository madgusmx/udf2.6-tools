#!/bin/bash
# win-make-refs.sh - Produce reference UDF images formatted and written by Windows.
#
#   tools/vm/win-make-refs.sh VMID WINDOWS_SSH [DISK_NAME...]
#
# The Windows VM needs the OpenSSH server with our key (win-virtio-setup.sh)
# and one spare disk per revision attached from LVM storage, e.g.:
#   qm set VMID --scsi1 local-vms:1 --scsi2 local-vms:1
# Disk N (scsiN) is formatted as UDF revision REVS[N-1].
#
# For every revision it writes into tests/fixtures/images/:
#   win<rev>-empty.img      right after `format /fs:UDF /r:<rev>`
#   win<rev>-populated.img  after copying the test tree (win-populate.ps1)
#   win<rev>-populated.sha  sha256 of every file as Windows wrote it
# Images contain only the partition (the MBR in front of it is stripped).

set -euo pipefail
VMID="${1:?usage: $0 VMID WINDOWS_SSH}"
WIN="${2:?usage: $0 VMID WINDOWS_SSH}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/tests/fixtures/images"
read -ra REVS <<<"${WIN_REVS:-2.50 2.60 2.01}"   # disk N gets REVS[N-1]
mkdir -p "$OUT"
log() { echo "[$(date +%H:%M:%S)] $*"; }
. "$(dirname "$0")/win-lib.sh"

POPULATE="$ROOT/tools/vm/win-populate.ps1"   # test tree written by Windows


dump() {  # dump DISKNUM FILE: copy the UDF partition of scsiDISKNUM to FILE
    local n="$1" file="$2" vol lv off size
    vol=$(sudo qm config "$VMID" | sed -n "s/^scsi$n: \([^,]*\),.*/\1/p")
    lv=$(sudo pvesm path "$vol")
    off=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).Offset")
    size=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).Size")
    off=${off//[$'\r\n ']/}; size=${size//[$'\r\n ']/}
    # Take the disk offline so Windows flushes and stops touching it
    wsh "Set-Disk -Number $n -IsOffline \$true" >/dev/null
    sleep 2
    sudo dd if="$lv" of="$file" bs=1M iflag=skip_bytes,count_bytes skip="$off" count="$size" status=none
    sudo chown "$(id -u):$(id -g)" "$file"
    wsh "Set-Disk -Number $n -IsOffline \$false" >/dev/null
    sleep 3
}

disks=$(wsh "(Get-Disk | Where-Object { \$_.Number -gt 0 } | Measure-Object).Count")
disks=${disks//[$'\r\n ']/}
for ((n = 1; n <= disks && n <= ${#REVS[@]}; n++)); do
    rev=${REVS[$((n - 1))]}; tag=${rev/./}
    log "disk $n: UDF $rev"
    letter=$(wsh "
        \$ErrorActionPreference = 'Stop'
        \$d = Get-Disk -Number $n
        if (\$d.IsOffline) { Set-Disk -Number $n -IsOffline \$false }
        if (\$d.PartitionStyle -ne 'RAW') { Clear-Disk -Number $n -RemoveData -RemoveOEM -Confirm:\$false }
        Initialize-Disk -Number $n -PartitionStyle MBR
        \$p = New-Partition -DiskNumber $n -UseMaximumSize -AssignDriveLetter
        cmd /c \"format \$(\$p.DriveLetter): /fs:UDF /r:$rev /q /y /v:WIN$tag\" | Out-Null
        \$p.DriveLetter")
    letter=${letter//[$'\r\n ']/}
    log "  formatted as ${letter}:"
    dump "$n" "$OUT/win$tag-empty.img"
    log "  populating"
    letter=$(wsh "(Get-Partition -DiskNumber $n | Select -First 1).DriveLetter"); letter=${letter//[$'\r\n ']/}
    wsh_ps "$POPULATE" "$letter" >"$OUT/win$tag-populated.sha"
    dump "$n" "$OUT/win$tag-populated.img"
    log "  $(wc -l <"$OUT/win$tag-populated.sha") files, images in $OUT"
done
ls -la "$OUT"
