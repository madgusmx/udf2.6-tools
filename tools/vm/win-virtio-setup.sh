#!/bin/bash
# win-virtio-setup.sh - Install VirtIO drivers + QEMU guest agent in a fresh
# Windows clone on Proxmox, unattended. One command for every new clone:
#
#   tools/vm/win-virtio-setup.sh VMID
#
# What it does:
#   1. downloads virtio-win.iso to the Proxmox ISO store if missing;
#   2. builds a small helper ISO (label WINSETUP) holding win-setup.ps1;
#   3. attaches both ISOs and starts the VM if needed;
#   4. waits for the desktop, opens an elevated PowerShell through the Run
#      dialog (keystrokes over the QEMU monitor) and runs win-setup.ps1;
#   5. waits for the guest agent and for win-setup.ps1 to finish (VirtIO,
#      QEMU guest agent, OpenSSH server with our public key), then detaches
#      the ISOs and prints the VM's address.
#
# The guest must log on automatically (as the Windows dev/eval templates do).
# Screenshots of each step go to investigacion/vm-setup/<VMID>/.

set -euo pipefail

VMID="${1:?usage: $0 VMID}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ISO_DIR=/var/lib/vz/template/iso
VIRTIO_URL="https://fedorapeople.org/groups/virt/virtio-win/direct-downloads/stable-virtio/virtio-win.iso"
SHOTS="$ROOT/investigacion/vm-setup/$VMID"
KEYS="$HERE/qm-keys.sh"
mkdir -p "$SHOTS"

log()  { echo "[$(date +%H:%M:%S)] $*"; }
shot() { "$KEYS" shot "$VMID" "$SHOTS/$1.png"; }
agent_up() { timeout 10 sudo qm agent "$VMID" ping >/dev/null 2>&1; }

if sudo qm status "$VMID" | grep -q running && agent_up; then
    log "guest agent already answers on VM $VMID: nothing to do"
    exit 0
fi

# 1. virtio-win ISO
if [ ! -s "$ISO_DIR/virtio-win.iso" ]; then
    log "downloading virtio-win.iso"
    sudo curl -sSLf -o "$ISO_DIR/virtio-win.iso.part" "$VIRTIO_URL"
    sudo mv "$ISO_DIR/virtio-win.iso.part" "$ISO_DIR/virtio-win.iso"
fi

# 2. helper ISO
work="$(mktemp -d)"
cp "$HERE/win-setup.ps1" "$work/setup.ps1"
cat ~/.ssh/id_*.pub > "$work/authorized_keys" 2>/dev/null || true
sudo genisoimage -quiet -J -r -V WINSETUP -o "$ISO_DIR/winsetup.iso" "$work"
rm -rf "$work"

# 3. attach and start
sudo qm set "$VMID" --ide2 local:iso/virtio-win.iso,media=cdrom --ide0 local:iso/winsetup.iso,media=cdrom >/dev/null
if ! sudo qm status "$VMID" | grep -q running; then
    log "starting VM $VMID"
    sudo qm start "$VMID"
fi

# 4. wait for the desktop: the screen stops changing for 30 s and is not black
log "waiting for the desktop"
prev=""; stable=0
for _ in $(seq 1 120); do
    sleep 10
    shot current
    mean=$(convert "$SHOTS/current.png" -colorspace gray -format '%[fx:mean]' info:)
    if [ -n "$prev" ] && awk "BEGIN{exit !($mean > 0.15)}" &&
       [ "$(compare -metric AE -fuzz 5% "$SHOTS/current.png" "$prev" null: 2>&1 | cut -d' ' -f1 | cut -d. -f1)" -lt 2000 ]; then
        stable=$((stable + 1)); [ $stable -ge 3 ] && break
    else
        stable=0
    fi
    cp "$SHOTS/current.png" "$SHOTS/previous.png"; prev="$SHOTS/previous.png"
done
shot 01-desktop

# Elevated PowerShell from the Run dialog (Ctrl+Shift+Enter = run as administrator)
log "running win-setup.ps1"
"$KEYS" key "$VMID" esc meta_l-r
sleep 3
"$KEYS" type "$VMID" "powershell -ep bypass -c \"& ((Get-Volume -FileSystemLabel WINSETUP).DriveLetter + ':\\setup.ps1')\""
shot 02-run-dialog
"$KEYS" key "$VMID" ctrl-shift-ret
sleep 5
shot 03-uac
"$KEYS" key "$VMID" alt-y

# 5. wait for the agent, then for win-setup.ps1 to finish (the agent starts
#    before the installer is done, so the ISOs must stay attached until then)
log "waiting for the QEMU guest agent"
guest_log() {
    sudo qm guest exec "$VMID" --timeout 25 -- powershell -NoProfile -Command \
        "Get-Content C:\\win-setup.log -ErrorAction SilentlyContinue" 2>/dev/null |
        python3 -c "import json,sys; print(json.load(sys.stdin).get('out-data',''))" 2>/dev/null
}
for _ in $(seq 1 180); do
    sleep 10
    agent_up || continue
    if guest_log | grep -q 'win-setup: done'; then
        shot 04-done
        guest_log | grep -E 'exit code|QEMU-GA|OpenSSH|sshd' | sed 's/^/    /'
        sudo qm set "$VMID" --ide0 none,media=cdrom --ide2 none,media=cdrom >/dev/null
        ip=$(sudo qm guest cmd "$VMID" network-get-interfaces | python3 -c "import json,sys
print(next((a['ip-address'] for i in json.load(sys.stdin) for a in i.get('ip-addresses',[])
      if a['ip-address-type']=='ipv4' and not a['ip-address'].startswith(('127.','169.254.'))), ''))")
        log "VM $VMID ready: guest agent up, ssh User@$ip (PowerShell), log C:\\win-setup.log"
        exit 0
    fi
done
shot 04-timeout
log "ERROR: setup did not finish within 30 minutes; see $SHOTS and C:\\win-setup.log"
exit 1
