#!/bin/bash
# run.sh - Run tests by name or by group, from one catalog.
#
#   tests/run.sh --list                 every test with its groups
#   tests/run.sh --groups               every group with its tests
#   tests/run.sh SELECTOR...            run what the selectors match (union)
#   tests/run.sh -n SELECTOR...         show what would run, run nothing
#
# A selector is a test id (unit.fs), a group (windows), a glob over ids
# ('vm.t03.*'), or several of those joined by commas, meaning "all of them"
# (windows,udf260 = the Windows tests for UDF 2.60). A leading '-' excludes:
#   tests/run.sh vm -slow               the VM tests except the slow ones
#   tests/run.sh udf260                 everything about UDF 2.60, any machine
#   tests/run.sh fast                   the quick sanity set
#
# Env: UNIT_VARIANTS ("plain asan tsan" by default) for unit.* tests.
# tests/local.env (gitignored), if present, is sourced first: set UDF_VM etc.
# there. If tests/notify.local is executable (gitignored), it is called with a short
# message at the start, after each test and with the summary (e.g. a chat bot).
# Each test writes its own log in tests/results/; this run adds a summary
# log tests/results/run-<timestamp>.log.

set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
# local settings (gitignored): UDF_VM, WIN_VMID, WIN... for the VM tests
[ -f tests/local.env ] && . tests/local.env
UV="${UNIT_VARIANTS:-plain asan tsan}"

# ---------------------------------------------------------------------------
# Catalog: id | groups | where | description | command
#   where: host (image files only), vm (Debian test VM), windows (Windows VM
#   plus the Debian VM), media (real optical drives, through the VM)
# ---------------------------------------------------------------------------
CATALOG=$(cat <<EOF
unit.bcache|unit fast engine cache|host|block cache: epochs, commit order, spill, throttle, errors|tests/run-unit.sh --only test_bcache $UV
unit.space|unit fast engine space metadata-growth udf201 udf250|host|space bitmaps, integrity descriptor, metadata partition growth|tests/run-unit.sh --only test_space $UV
unit.fs|unit fs driver udf201 udf250 udf260|host|file system layer: files, directories, links, holes, random ops vs model|tests/run-unit.sh --only test_fs $UV
unit.crypt|unit fast crypt|host|encryption: SHA-256, PBKDF2, BLAKE2b, Argon2id, AES-XTS known answers; LUKS2 header written and opened|tests/run-unit.sh --only test_crypt $UV
unit.kcore|unit fast kernel udf201 udf250 udf260|host|kernel module core: descriptor encoders, bitmaps, extents vs the K1 decoders|tests/run-unit.sh --only test_kcore $UV
unit.kwrite|unit kernel driver udf201 udf250 udf260|host|kernel module core writes mkudf26 images; userspace driver and udfinfo check them|tests/run-unit.sh --only test_kwrite $UV
unit.crosscheck|unit fast volume interop|host|volume layer vs udfinfo on reference images (incl. Windows)|tests/run-unit.sh --only crosscheck
unit.mkfs|unit fast mkfs formatter udf201 udf250 udf260|host|mkudf26: 25 formats + 6 refusals vs udfinfo and our volume layer|tests/run-unit.sh --only mkfs
vm.t02|vm kernel mkfs formatter udf201 udf250 udf260|vm|Linux kernel mounts every mkudf26 revision/block size; 2.01 written by the kernel|tests/run-in-vm.sh tests/vm/t02_mkudf26_kernel.sh
vm.t03.man201|vm kernel driver rsync udf201|vm|udf26fs: rsync /usr/share/man, changes, checked by udf26fs and kernel|tests/run-in-vm.sh tests/vm/t03_udf26fs_rsync.sh man201
vm.t03.man250|vm kernel driver rsync udf250 metadata-growth|vm|same, UDF 2.50 with 512-byte blocks|tests/run-in-vm.sh tests/vm/t03_udf26fs_rsync.sh man250-512
vm.t03.man260|vm kernel driver rsync udf260 metadata-growth|vm|same, UDF 2.60|tests/run-in-vm.sh tests/vm/t03_udf26fs_rsync.sh man260
vm.t03.usr260|vm kernel driver rsync udf260 metadata-growth slow big|vm|all of /usr (7 GB, 370000 entries) through udf26fs, checked by kernel|tests/run-in-vm.sh tests/vm/t03_udf26fs_rsync.sh usr260
vm.t05.kmod|vm kmod kernel module read|vm|udf26 kernel module (K1, read-only): 2.01/2.50/2.60 images, every file and link vs udf26fs|tests/run-in-vm.sh tests/vm/t05_kernel_module.sh
vm.t06.sparable|vm sparable cdrw|vm|udf26fs on sparable partitions (mkudffs CD-RW layout): write, read by in-tree udf, relocated packet followed and rewritten|tests/run-in-vm.sh tests/vm/t06_sparable.sh
vm.t07.kwrite|vm kmod kernel module write udf201 udf250 udf260|vm|udf26 kernel module (K2) writing: trees, renames, truncation, symlinks, links; read back by the module, udf26fs and the in-tree udf; udfinfo closed|tests/run-in-vm.sh tests/vm/t07_kernel_write.sh
win.roundtrip|windows interop space udf250|windows|populated Windows volume rewritten by our space code: chkdsk + hashes|tests/run-windows.sh roundtrip
win.mk250|windows interop mkfs formatter udf250 kernel|windows|mkudf26 2.50 -> Windows chkdsk/writes -> udfinfo, kernel read|tests/run-windows.sh mk2.50
win.mk260|windows interop mkfs formatter udf260 kernel|windows|mkudf26 2.60 -> Windows chkdsk/writes -> udfinfo, kernel read|tests/run-windows.sh mk2.60
win.ours250|windows interop driver udf250 metadata-growth|windows|udf26fs writes /usr/share/man -> Windows chkdsk + hashes, writes -> udf26fs reads|tests/run-windows.sh ours2.50
win.ours260|windows interop driver udf260 metadata-growth|windows|same, UDF 2.60|tests/run-windows.sh ours2.60
media.bdre|media optical driver kernel udf260|media|real BD-RE: mkudf26, udf26fs rsync + changes, checked by udf26fs and kernel (ERASES the disc)|tests/run-in-vm.sh tests/vm/t04_optical.sh bdre
media.dvdrw|media optical driver udf260|media|real quick-formatted DVD-RW: same, grows as written (ERASES the disc)|tests/run-in-vm.sh tests/vm/t04_optical.sh dvdrw
media.dvdplusrw|media optical driver udf260|media|real DVD+RW: same (ERASES the disc)|tests/run-in-vm.sh tests/vm/t04_optical.sh dvdplusrw
media.dvdram|media optical driver udf260|media|real DVD-RAM: same (ERASES the disc)|tests/run-in-vm.sh tests/vm/t04_optical.sh dvdram
media.cdrw|media optical driver udf260|media|real CD-RW formatted in fixed packets: same (ERASES the disc)|tests/run-in-vm.sh tests/vm/t04_optical.sh cdrw
media.pktwrite|media optical kmod kernel udf260|media|udf26 module writing a real DVD-RW (restricted overwrite) through its packet layer, mounted straight from the drive; read back by the module and udf26fs (ERASES the disc)|tests/run-in-vm.sh tests/vm/t08_pktwrite.sh
media.pktluks|media optical kmod kernel udf260 crypt|media|LUKS2 on the packet device of a real DVD-RW with a UDF volume inside, written by udf26; cryptsetup opens the drive itself and the module, udf26fs and the in-tree udf read the same (ERASES the disc; needs cryptsetup in the VM)|tests/run-in-vm.sh tests/vm/t09_pktwrite_luks.sh
vm.t10.crypt|vm crypt udf260|vm|native encryption: mkudf26 --encrypt and udf26fs against cryptsetup both ways (image files)|tests/run-in-vm.sh tests/vm/t10_crypt.sh
media.crypt|media optical crypt udf260|media|native encryption on a real DVD-RW: mkudf26 --encrypt, udf26fs writes, cryptsetup + the in-tree udf read it (ERASES the disc)|tests/run-in-vm.sh tests/vm/t10_crypt.sh /dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203
vm.t11.kcrypt|vm kmod kernel crypt udf260|vm|udf26 module on encrypted images (udf26-unlock, loop devices) against cryptsetup and udf26fs|tests/run-in-vm.sh tests/vm/t11_kmod_crypt.sh
media.kcrypt|media optical kmod kernel crypt udf260|media|udf26 module on an encrypted real DVD-RW and CD-RW through its packet layer (ERASES both discs)|tests/run-in-vm.sh tests/vm/t11_kmod_crypt.sh /dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203 /dev/sr2
vm.t13.mount|vm kmod kernel crypt mount|vm|one mount: /sbin/mount.udf26 (encrypted and plain images, fstab, no terminal, wrong passphrase)|tests/run-in-vm.sh tests/vm/t13_mount_helper.sh
media.cryptwo|media optical crypt writeonce udf260|media|encrypted write-once discs (BD-R in the UJ260; a blank disc is USED UP) with sessions, read by cryptsetup + udf and the module|tests/run-in-vm.sh tests/vm/t12_crypt_writeonce.sh /dev/sr2
vm.t14.resil|vm resilience crypt udf260|vm|a medium gone while udf26fs writes: back and going on (plain and encrypted images), another medium not taken|tests/run-in-vm.sh tests/vm/t14_resilience.sh
vm.t17.top|vm top kmod|vm|udf26top: sees udf26fs (speed, waiting, messages, others kept out) and a packet device of the module|tests/run-in-vm.sh tests/vm/t17_udf26top.sh
media.dvdrwseq|media optical dvdrw udf260|media|a sequential DVD-RW (blanked to it first) quick-formatted to restricted overwrite by mkudf26 (USB Slimtype ES1), 100 MB written and read back (ERASES the disc)|tests/run-in-vm.sh tests/vm/t18_dvdrw_seq.sh
media.resil|media optical resilience udf260|media|the ASUS tray forced open while writing, then the drive unplugged (SCSI device removed, host scanned): the same disc goes on (ERASES the disc)|env UDF_SPEED=8 tests/run-in-vm.sh tests/vm/t14_resilience.sh /dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203
media.kresil|media optical kmod kernel resilience crypt udf260|media|udf26 module: the ASUS tray forced open mid-write (plain and encrypted disc), then the drive unplugged; the same disc goes on (ERASES the disc)|env UDF_SPEED=8 tests/run-in-vm.sh tests/vm/t15_kmod_resilience.sh /dev/disk/by-id/ata-ASUS_DRW-24F1ST_c_GAD0CL000203
media.bdredl|media optical bdre udf260|media|a dual-layer BD-RE in the UJ260: surface test-written (mkudf26 --check), filled to the last block with udf26fs across the layer change, read back by udf26fs and the module (ERASES the disc; most of a day)|tests/run-in-vm.sh tests/vm/t16_bdre_dl.sh
EOF
)

ids=();    declare -A GROUPS_OF WHERE DESC CMD
while IFS='|' read -r id groups where desc cmd; do
    [ -n "$id" ] || continue
    ids+=("$id")
    [[ " $groups " == *" $where "* ]] || groups="$groups $where"
    GROUPS_OF[$id]="$groups all"
    WHERE[$id]="$where"; DESC[$id]="$desc"; CMD[$id]="$cmd"
done <<<"$CATALOG"

# does one comma-joined term match test $1?
matches() {
    local id="$1" term="$2" part
    IFS=',' read -ra parts <<<"$term"
    for part in "${parts[@]}"; do
        # shellcheck disable=SC2053
        [[ "$id" == $part ]] && continue
        [[ " ${GROUPS_OF[$id]} " == *" $part "* ]] && continue
        return 1
    done
    return 0
}

usage() { sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; }

case "${1:-}" in
    ""|-h|--help) usage; exit 0 ;;
    --list)
        printf '%-16s %-8s %s\n' TEST WHERE "DESCRIPTION [groups]"
        for id in "${ids[@]}"; do
            printf '%-16s %-8s %s\n' "$id" "${WHERE[$id]}" "${DESC[$id]}"
            printf '%-16s %-8s [%s]\n' "" "" "${GROUPS_OF[$id]% all}"
        done
        exit 0 ;;
    --groups)
        declare -A members
        for id in "${ids[@]}"; do for g in ${GROUPS_OF[$id]}; do members[$g]+=" $id"; done; done
        for g in $(printf '%s\n' "${!members[@]}" | sort); do printf '%-16s%s\n' "$g" "${members[$g]}"; done
        exit 0 ;;
esac

DRY=0
[ "${1:-}" = "-n" ] && { DRY=1; shift; }
declare -A selected
inc=0
for sel in "$@"; do
    neg=0; term="$sel"
    [[ "$sel" == -* ]] && { neg=1; term="${sel#-}"; }
    [ $neg -eq 0 ] && inc=1
    hit=0
    for id in "${ids[@]}"; do
        if matches "$id" "$term"; then
            hit=1
            if [ $neg -eq 1 ]; then selected[$id]=no; elif [ "${selected[$id]:-}" != no ]; then selected[$id]=yes; fi
        fi
    done
    [ $hit -eq 1 ] || { echo "no test matches '$term' (see --list / --groups)" >&2; exit 2; }
done
[ $inc -eq 1 ] || for id in "${ids[@]}"; do [ "${selected[$id]:-}" = no ] || selected[$id]=yes; done

run=()
for id in "${ids[@]}"; do [ "${selected[$id]:-}" = yes ] && run+=("$id"); done
[ ${#run[@]} -gt 0 ] || { echo "nothing selected" >&2; exit 2; }

if [ $DRY -eq 1 ]; then
    for id in "${run[@]}"; do printf '%-16s %s\n' "$id" "${CMD[$id]}"; done
    exit 0
fi

notify() { [ -x tests/notify.local ] && tests/notify.local "$1" </dev/null & }
LOG="tests/results/run-$(date +%Y%m%d-%H%M%S).log"
mkdir -p tests/results
echo "== tests/run.sh $* : ${run[*]} ($(git rev-parse --short HEAD)$(git diff --quiet || echo '+dirty')) ==" | tee "$LOG"
# VM and Windows tests run the binaries built here
for id in "${run[@]}"; do
    if [ "${WHERE[$id]}" != host ]; then ./build.sh | tail -15 | tee -a "$LOG"; [ "${PIPESTATUS[0]}" -eq 0 ] || { echo "build failed or incoherent" | tee -a "$LOG"; exit 2; }; break; fi
done
# durations of the last runs, for the progress line (build/, not committed)
DUR=build/test-durations
declare -A LAST
[ -f "$DUR" ] && while read -r k v; do LAST[$k]=$v; done <"$DUR"
eta() {   # seconds still expected for tests $1.. of run[]
    local i t=0 unknown=0
    for ((i = $1; i < ${#run[@]}; i++)); do
        if [ -n "${LAST[${run[$i]}]:-}" ]; then t=$((t + LAST[${run[$i]}])); else unknown=1; fi
    done
    printf '%d min%s' $(( (t + 59) / 60 )) "$([ $unknown -eq 1 ] && echo ' + tests never timed')"
}
declare -A RES; rc=0; n=0
echo "   ${#run[@]} tests, expected about $(eta 0)" | tee -a "$LOG"
notify "UDF tests started ($(git rev-parse --short HEAD)): ${run[*]}. Expected about $(eta 0)."
for id in "${run[@]}"; do
    n=$((n + 1))
    echo "== [$n/${#run[@]}] $id: ${CMD[$id]}   (left after this one: about $(eta $n))" | tee -a "$LOG"
    t0=$(date +%s)
    # shellcheck disable=SC2086
    ${CMD[$id]}
    r=$?
    el=$(( $(date +%s) - t0 ))
    RES[$id]="$([ $r -eq 0 ] && echo PASS || echo "FAIL (exit $r)") ${el}s"
    LAST[$id]=$el
    mkdir -p build && for k in "${!LAST[@]}"; do echo "$k ${LAST[$k]}"; done | sort > "$DUR"
    [ $r -eq 0 ] || rc=1
    notify "UDF [$n/${#run[@]}] $id: ${RES[$id]}. Left: about $(eta $n)."
done
{
    echo "== summary =="
    for id in "${run[@]}"; do printf '   %-16s %s\n' "$id" "${RES[$id]}"; done
    echo "   log: $LOG (each test has its own log in tests/results/)"
} | tee -a "$LOG"
notify "UDF tests $([ $rc -eq 0 ] && echo 'ALL PASSED' || echo 'FAILED'):
$(for id in "${run[@]}"; do echo "$id ${RES[$id]}"; done)"
wait
exit $rc
