#!/bin/bash
# linux-test-vm.sh - a Debian test VM on Proxmox, ready for tests/run-in-vm.sh,
# in one command:
#
#   tools/vm/linux-test-vm.sh TEMPLATE VMID NAME [HOSTNAME]
#
#   1. a linked clone of TEMPLATE (a full clone if TEMPLATE is not marked as
#      a template), 2 GB, in the pool udf26 (POOL= overrides);
#   2. started; the QEMU guest agent puts in, as root:
#        - the public keys of ~/.ssh/authorized_keys and ~/.ssh/id_*.pub,
#          for root and for the user running this (same name, same uid),
#          who gets sudo without a password;
#        - the host name;
#   3. updated (a newer kernel gets its headers and a reboot) and the test
#      dependencies installed;
#   4. prints the address, to put in tests/local.env.
#
# Needs sudo for qm on this Proxmox host and the guest agent in the template.
set -euo pipefail
[ $# -ge 3 ] || { sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
TPL=$1 VMID=$2 NAME=$3 HOST=${4:-$3}
QM="sudo -n qm"
ME=$(id -un) MYUID=$(id -u)

guest_ip() {
    $QM guest cmd "$VMID" network-get-interfaces 2>/dev/null | python3 -c '
import json, sys
for i in json.load(sys.stdin):
    for a in i.get("ip-addresses", []):
        if a["ip-address-type"] == "ipv4" and not a["ip-address"].startswith("127."):
            print(a["ip-address"]); sys.exit()' 2>/dev/null || true
}
wait_agent() { for _ in $(seq 120); do $QM guest cmd "$VMID" ping >/dev/null 2>&1 && return 0; sleep 3; done; return 1; }
gexec() { $QM guest exec "$VMID" --timeout 600 -- bash -c "$1" | python3 -c '
import json, sys
r = json.load(sys.stdin)
sys.stdout.write(r.get("out-data", "")); sys.stderr.write(r.get("err-data", ""))
sys.exit(r.get("exitcode", 1))'; }

if $QM config "$TPL" | grep -q '^template: 1'; then
    $QM clone "$TPL" "$VMID" --name "$NAME" --pool "${POOL:-udf26}"
else
    $QM clone "$TPL" "$VMID" --name "$NAME" --pool "${POOL:-udf26}" --full 1
fi
$QM set "$VMID" --memory 2048 --description "UDF driver tests (clone of $TPL; ~/udf/udf on the host). Safe to destroy." >/dev/null
$QM start "$VMID"
wait_agent || { echo "no guest agent in VM $VMID"; exit 1; }

KEYS=$(cat ~/.ssh/authorized_keys ~/.ssh/id_*.pub 2>/dev/null | grep -E '^(ssh|ecdsa|sk-)' | sort -u)
gexec "set -e
hostnamectl set-hostname '$HOST' 2>/dev/null || echo '$HOST' > /etc/hostname
install -d -m 700 /root/.ssh
printf '%s\n' \"$KEYS\" > /root/.ssh/authorized_keys; chmod 600 /root/.ssh/authorized_keys
id '$ME' >/dev/null 2>&1 || useradd -m -u $MYUID -s /bin/bash '$ME'
usermod -aG sudo '$ME' 2>/dev/null || true
install -d -m 700 -o '$ME' -g '$ME' /home/'$ME'/.ssh
printf '%s\n' \"$KEYS\" > /home/'$ME'/.ssh/authorized_keys
chown '$ME': /home/'$ME'/.ssh/authorized_keys; chmod 600 /home/'$ME'/.ssh/authorized_keys
echo '$ME ALL=(ALL) NOPASSWD:ALL' > /etc/sudoers.d/'$ME'; chmod 440 /etc/sudoers.d/'$ME'
echo keys and user ready"

IP=""
for _ in $(seq 40); do IP=$(guest_ip); [ -n "$IP" ] && break; sleep 3; done
[ -n "$IP" ] || { echo "VM $VMID has no address"; exit 1; }
SSH="ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new root@$IP"
echo "updating VM $VMID ($IP)..."
DISPLAY= SSH_ASKPASS= $SSH 'export DEBIAN_FRONTEND=noninteractive
apt-get -qq update && apt-get -qq -o Dpkg::Options::=--force-confold full-upgrade -y >/root/setup.log 2>&1
case $(uname -m) in i?86) H=linux-headers-686-pae ;; *) H=linux-headers-$(dpkg --print-architecture) ;; esac
apt-get -qq install -y build-essential pkg-config libfuse3-dev fuse3 $H dkms udftools cryptsetup keyutils \
    sg3-utils xorriso dvd+rw-tools eject attr xxd python3 rsync tmux qemu-guest-agent sudo >>/root/setup.log 2>&1
echo "packages: $?"'
if ! DISPLAY= SSH_ASKPASS= $SSH 'ls /lib/modules/$(uname -r)/build >/dev/null 2>&1 && [ "$(ls -t /boot/vmlinuz-* | head -1)" = "/boot/vmlinuz-$(uname -r)" ]'; then
    echo "a newer kernel: rebooting"
    DISPLAY= SSH_ASKPASS= $SSH 'systemctl reboot' 2>/dev/null || true
    sleep 10
    for _ in $(seq 60); do DISPLAY= SSH_ASKPASS= $SSH -o ConnectTimeout=5 true 2>/dev/null && break; sleep 5; done
fi
DISPLAY= SSH_ASKPASS= $SSH 'echo "$(hostname): $(. /etc/os-release; echo $PRETTY_NAME), $(uname -rm)"'
echo "ready: root@$IP  (tests/local.env: export UDF_VM_...=root@$IP)"
