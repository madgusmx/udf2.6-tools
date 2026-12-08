#!/bin/bash
# t13_mount_helper.sh - one mount for any udf26 medium, in the test VM.
#
# /sbin/mount.udf26 (a link to udf26-unlock) is what mount(8) runs for
# -t udf26:
#  - an encrypted image file: mount -t udf26 -o keyfile=K IMG DIR (a loop
#    device is attached and goes away at unmount), written and read back;
#  - an encrypted block device, read-only with noexec (flags reach the mount);
#  - a plain image, with and without -o loop: mounted directly;
#  - an fstab line (noauto,keyfile=): mount DIR;
#  - no terminal (as at boot): the passphrase comes from systemd-ask-password;
#  - mount -o remount,rw of a read-only mount;
#  - a wrong passphrase: mount fails, nothing stays mounted.
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t13
KSRC=/opt/udf-test/kernel
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }

mkdir -p "$WORK" && cd "$WORK" || exit 1
umount -q k 2>/dev/null
sed -i '/# t13$/d' /etc/fstab
for l in $(losetup -j "$WORK/a.img" -O NAME -n 2>/dev/null) $(losetup -j "$WORK/p.img" -O NAME -n 2>/dev/null); do losetup -d "$l"; done
rmmod udf26 2>/dev/null
mkdir -p k fake
printf 'correct horse battery' > key
printf 'wrong' > badkey
modprobe crc-itu-t 2>/dev/null
make -C "$KSRC" >build.log 2>&1 && insmod "$KSRC/udf26.ko" && ok "udf26 loads" || { bad "module build/load"; exit 1; }
old_helper=$(readlink /sbin/mount.udf26 2>/dev/null || true)   # the udf26 package's, if installed
ln -sf "$BIN/udf26-unlock" /sbin/mount.udf26 && ok "mount.udf26 installed (the build under test)"

hashes() { (cd "$1" && find . -type f -print0 | sort -z | xargs -0 -r sha256sum); }
mounted() { grep -q " $WORK/k udf26 $1" /proc/mounts; }
loops()  { losetup -j "$WORK/$1" -O NAME -n 2>/dev/null | wc -l; }

rm -f a.img p.img
"$BIN/mkudf26" -q --encrypt --key-file key --argon-memory 128 -r 2.60 -l helper a.img 60000 2>mk.err || bad "mkudf26 --encrypt: $(cat mk.err)"
"$BIN/mkudf26" -q -r 2.60 -l plain p.img 60000 2>mk.err || bad "mkudf26: $(cat mk.err)"

echo "== encrypted image file, one mount"
if mount -t udf26 -o keyfile=$WORK/key a.img k 2>mnt.err && mounted rw; then
    ok "mount -t udf26 -o keyfile= IMAGE: read-write ($(dmesg | grep -o 'pktwrite[0-9]*: on .*' | tail -1))"
    head -c 3000000 /dev/urandom > k/data.bin; printf 'hello\n' > k/hello.txt; hashes k > want.sha
    umount k && ok "written and unmounted"
    sleep 1; [ "$(loops a.img)" -eq 0 ] && ok "the loop device went away" || bad "a loop device stayed on a.img"
else
    bad "mount encrypted image: $(cat mnt.err)"
fi

echo "== encrypted block device, ro,noexec"
loop=$(losetup -f --show a.img)
if mount -t udf26 -o ro,noexec,keyfile=$WORK/key "$loop" k 2>mnt.err && mounted ro; then
    grep " $WORK/k udf26 " /proc/mounts | grep -q noexec && ok "ro and noexec reach the mount" || bad "noexec missing: $(grep " $WORK/k " /proc/mounts)"
    hashes k > got.sha; umount k
    diff -q want.sha got.sha >/dev/null && ok "reads what was written ($(wc -l < got.sha) files)" || bad "reads differently"
else
    bad "mount encrypted device ro: $(cat mnt.err)"
fi
losetup -d "$loop"

echo "== remount: read-only, then read-write (mount -o remount,rw DIR)"
if mount -t udf26 -o ro,keyfile=$WORK/key a.img k 2>mnt.err && mounted ro; then
    if mount -o remount,rw k 2>rem.err && mounted rw; then
        printf 'after remount\n' > k/remount.txt && rm k/remount.txt && ok "remount,rw: written after the remount"
    else
        bad "remount,rw: $(cat rem.err)"
    fi
    umount k; sleep 1
else
    bad "mount ro for the remount: $(cat mnt.err)"
fi

echo "== plain image"
for o in "-o loop" ""; do
    if mount -t udf26 $o p.img k 2>mnt.err && mounted rw; then
        printf 'plain\n' > k/p.txt; umount k && ok "plain image ${o:-without -o loop}: mounted directly, written"
    else
        bad "plain image ${o:-without -o loop}: $(cat mnt.err)"
    fi
    sleep 1
done
[ "$(loops p.img)" -eq 0 ] && ok "no loop device left on the plain image" || bad "a loop device stayed on p.img"

echo "== fstab"
echo "$WORK/a.img $WORK/k udf26 noauto,noatime,keyfile=$WORK/key 0 0 # t13" >> /etc/fstab
systemctl daemon-reload 2>/dev/null
if mount "$WORK/k" 2>mnt.err && mounted rw; then
    hashes k > got.sha; umount k
    diff -q want.sha got.sha >/dev/null && ok "fstab line: mount DIR opens and reads it" || bad "fstab: reads differently"
else
    bad "fstab mount: $(cat mnt.err)"
fi
sed -i '/# t13$/d' /etc/fstab; systemctl daemon-reload 2>/dev/null

echo "== no terminal: systemd-ask-password"
printf '#!/bin/sh\necho "$*" > %s/asked\nprintf "correct horse battery\\n"\n' "$WORK" > fake/systemd-ask-password
chmod +x fake/systemd-ask-password
rm -f asked
# mount(8) gives its helpers a clean PATH: the helper itself, with the stand-in first
if PATH="$WORK/fake:$PATH" timeout 120 setsid -w /sbin/mount.udf26 "$WORK/a.img" "$WORK/k" -o ro </dev/null >mnt.out 2>mnt.err && mounted ro; then
    umount k; ok "without a terminal the passphrase came from systemd-ask-password ($(cat asked 2>/dev/null))"
else
    bad "no terminal: $(cat mnt.err)"
fi

echo "== wrong passphrase"
if mount -t udf26 -o keyfile=$WORK/badkey a.img k 2>mnt.err; then
    bad "a wrong passphrase mounted"; umount k
else
    sleep 1
    ! mounted r && [ "$(loops a.img)" -eq 0 ] && ok "refused: $(tail -1 mnt.err); nothing left mounted or attached" ||
        bad "after a wrong passphrase: $(grep " $WORK/k " /proc/mounts) loops $(loops a.img)"
fi

rm -f /sbin/mount.udf26 a.img p.img
[ -n "$old_helper" ] && ln -s "$old_helper" /sbin/mount.udf26
rmmod udf26 && ok "module unloads"
echo "== t13 mount helper: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
