#!/bin/bash
# win7-install.sh - install Windows 7 from its ISO into a new Proxmox VM,
# unattended, ready for the tests:
#
#   tools/vm/win7-install.sh ISO VMID NAME [--template]
#
#   ISO     the Windows 7 DVD image (32-bit or 64-bit: told from the ISO, a
#           root bootmgr.efi means 64-bit; ARCH=x86|amd64 overrides). IMAGE= picks
#           the edition (default "Windows 7 PROFESSIONAL").
#
# Nothing is typed: an autounattend.xml on a small helper CD answers Setup
# (disk 0 wiped, one NTFS partition, account User with a generated password
# in investigacion/vm/w7-VMID-password.txt, logged on automatically,
# Central Standard Time (Mexico), no product key: the 30-day grace period,
# extended officially with slmgr /rearm). At the first logon setup7.cmd
# installs the VirtIO serial driver and the QEMU guest agent from virtio-win
# 0.1.173 (the last with Windows 7 drivers), so Proxmox runs commands inside
# (qm guest exec). The disk is SATA and the network card an e1000: Windows 7
# has drivers for both.
#
# Times (measured on pmg03): Setup copies and expands for 10-20 min, restarts
# twice, the first logon and setup7 take 2-5 min; 25-40 min in all. A
# screenshot every 2 minutes goes to investigacion/vm-setup/VMID/.
# --template: shuts it down, removes the CDs and makes it a template.
set -euo pipefail
[ $# -ge 3 ] || { sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
ISO=$1 VMID=$2 NAME=$3 TEMPLATE=${4:-}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
ISO_DIR=/var/lib/vz/template/iso
VIRTIO=virtio-win-0.1.173.iso
SHOTS=$ROOT/investigacion/vm-setup/$VMID
KEYS=$ROOT/tools/vm/qm-keys.sh
# the edition: IMAGE_INDEX (the 64-bit DVD with four editions: 1 Home Basic,
# 2 Home Premium, 3 Professional, 4 Ultimate) or IMAGE (its name, compared
# exactly: "Windows 7 PROFESSIONAL" on the 32-bit DVD)
IMAGE=${IMAGE:-Windows 7 PROFESSIONAL}
IMAGE_INDEX=${IMAGE_INDEX:-}
log() { echo "[$(date +%T)] $*"; }
shot() { "$KEYS" shot "$VMID" "$SHOTS/$1.png" >/dev/null 2>&1 || true; }
[ -f "$ISO" ] || { echo "no ISO $ISO"; exit 1; }
[ -f "$ISO_DIR/$VIRTIO" ] || { echo "missing $ISO_DIR/$VIRTIO (virtio-win archive 0.1.173-9)"; exit 1; }
if sudo qm status "$VMID" >/dev/null 2>&1; then echo "VM $VMID exists"; exit 1; fi

if [ -z "${ARCH:-}" ]; then
    if 7z l "$ISO" 2>/dev/null | awk '{print $NF}' | grep -qix 'bootmgr.efi'; then ARCH=amd64; else ARCH=x86; fi
fi
log "ISO $(basename "$ISO"): $ARCH, image \"$IMAGE\""

# the Windows ISO in the Proxmox ISO store
base=$(basename "$ISO")
[ -f "$ISO_DIR/$base" ] || { log "copying the ISO to the ISO store"; sudo cp "$ISO" "$ISO_DIR/$base"; }

# helper CD: autounattend.xml + setup7.cmd
mkdir -p "$SHOTS" "$ROOT/investigacion/vm"
work=$ROOT/investigacion/vm-setup/$VMID/cd
rm -rf "$work"; mkdir -p "$work"
pw=$ROOT/investigacion/vm/w7-$VMID-password.txt
[ -s "$pw" ] || (umask 077; echo "Udf26-$(openssl rand -hex 4)" > "$pw")
PASS=$(cat "$pw")
cname=UDF-W7-$VMID                      # at most 15 characters, one per VM
if [ -n "$IMAGE_INDEX" ]; then ikey=/IMAGE/INDEX ival=$IMAGE_INDEX; else ikey=/IMAGE/NAME ival=$IMAGE; fi
sed -e "s/@ARCH@/$ARCH/g" -e "s/@PASSWORD@/$PASS/g" -e "s/@NAME@/$cname/g" -e "s|@IMAGEKEY@|$ikey|g" -e "s/@IMAGE@/$ival/g" \
    "$ROOT/tools/vm/win7/autounattend.xml.in" > "$work/autounattend.xml"
sed 's/$/\r/' "$ROOT/tools/vm/win7/setup7.cmd" > "$work/setup7.cmd"
# Red Hat's driver signing certificate, from the catalog (Windows 7's
# PowerShell cannot take it out): trusted, no "install this device?" prompt
cat=$work/vioser.cat
7z e -so "$ISO_DIR/$VIRTIO" vioserial/w7/x86/vioser.cat > "$cat" 2>/dev/null
openssl pkcs7 -inform DER -in "$cat" -print_certs 2>/dev/null |
    awk '/^subject=.*CN *= *Red Hat/{p=1} p{print} /END CERTIFICATE/{if(p)exit}' |
    openssl x509 -outform DER -out "$work/redhat.cer"
rm -f "$cat"
[ -s "$work/redhat.cer" ] || { echo "no Red Hat certificate in $VIRTIO"; exit 1; }
sudo genisoimage -quiet -J -r -V W7SETUP -o "$ISO_DIR/w7setup-$VMID.iso" "$work"

log "creating VM $VMID ($NAME)"
sudo qm create "$VMID" --name "$NAME" --pool "${POOL:-udf26}" --ostype win7 --machine pc \
    --memory 2048 --cores 2 --sockets 1 --vga std --tablet 1 \
    --sata0 local-vms:32,discard=on --net0 e1000,bridge=vmbr1,firewall=1 \
    --ide2 "local:iso/$base,media=cdrom" --ide3 "local:iso/w7setup-$VMID.iso,media=cdrom" \
    --ide0 "local:iso/$VIRTIO,media=cdrom" --boot "order=sata0;ide2" --agent enabled=1 \
    --description "Windows 7 $ARCH test VM for udf2.6-tools (win7-install.sh). User's password: investigacion/vm/w7-$VMID-password.txt" >/dev/null
sudo qm start "$VMID"
t0=$(date +%s)
log "Setup running (unattended); waiting for the guest agent (25-40 min)"
n=0
until timeout 10 sudo qm agent "$VMID" ping >/dev/null 2>&1; do
    sleep 30; n=$((n + 1))
    [ $((n % 4)) -eq 0 ] && { shot "$(printf '%03d' $((n / 4)))"; log "  $(( ($(date +%s) - t0) / 60 )) min"; }
    [ $n -gt 180 ] && { log "ERROR: no guest agent after 90 min; see $SHOTS"; exit 1; }
done
log "guest agent up after $(( ($(date +%s) - t0) / 60 )) min"
for _ in $(seq 60); do
    out=$(sudo qm guest exec "$VMID" -- cmd /c "if exist C:\\setup7.done echo done" 2>/dev/null || true)
    echo "$out" | grep -q '"out-data" : "done' && break
    sleep 10
done
shot ready
ip=$(sudo qm guest cmd "$VMID" network-get-interfaces 2>/dev/null | python3 -c '
import json, sys
for i in json.load(sys.stdin):
    for a in i.get("ip-addresses", []):
        if a["ip-address-type"] == "ipv4" and not a["ip-address"].startswith(("127.", "169.254.")):
            print(a["ip-address"]); sys.exit()' 2>/dev/null || true)
log "VM $VMID ready: Windows 7 $ARCH, User (password in $pw), address ${ip:-unknown}, $(( ($(date +%s) - t0) / 60 )) min"

if [ "$TEMPLATE" = --template ]; then
    sudo qm shutdown "$VMID" --timeout 300
    sudo qm set "$VMID" --delete ide2,ide3,ide0 >/dev/null
    sudo qm template "$VMID"
    log "VM $VMID is now a template"
fi
