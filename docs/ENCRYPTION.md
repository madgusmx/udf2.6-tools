# Encryption

Goal: an encrypted disc, USB stick or image that is still a UDF volume
inside, written and read by `udf26fs` and the `udf26` module on every medium
they handle, including DVD-RW, CD-RW and write-once discs, with a password
or a key file.

## Why not LUKS on top of the drive

dm-crypt on `/dev/srN` cannot work on optical discs: the cdrom layer refuses
to open a DVD-RW or CD-RW for writing, those discs take whole packets only,
and on a BD-RE every scattered 4 KB write makes the drive read and rewrite a
64 KB cluster (slow). People encrypt discs today by building a LUKS image in
a loop device and burning the image.

## Step 1: LUKS on the module's packet device (works today, no new code)

The packet layer (`kernel/pktwrite.c`) is a plain block device on top of
the drive that takes writes of any block and writes whole packets, so
standard LUKS2 goes on it:

```sh
insmod udf26.ko
echo /dev/sr0 > /sys/class/pktwrite/add            # gives /dev/pktwrite0
cryptsetup luksFormat --type luks2 --sector-size 2048 /dev/pktwrite0
cryptsetup open /dev/pktwrite0 disc
mkudf26 -r 2.60 /dev/mapper/disc
mount -t udf26 /dev/mapper/disc /mnt               # write
umount /mnt; cryptsetup close disc; echo 0 > /sys/class/pktwrite/remove
```

To read it, nothing of ours is needed: `cryptsetup open --readonly
/dev/sr0 disc` on any Linux, then the in-tree `udf` (or `udf26`, or
`udf26fs`) mounts `/dev/mapper/disc`.

Tested by `tests/vm/t09_pktwrite_luks.sh` (media.pktluks) on a real DVD-RW
(AES-256-XTS, Argon2id): a tree, a 50 MB file and 600 small files written
by the module, then cryptsetup on the drive itself and the module, udf26fs
and the in-tree udf read the same; a second session too.

| LUKS sector size | luksFormat | copy + unmount | packets written |
|---|---|---|---|
| 2048 | 45 s | 110 s | 2947 |
| 4096 | 44 s | 164 s | 3126 |
| (no LUKS, t08) | | 114 s | 1726 |

Use `--sector-size 2048` on optical discs: it matches the disc's block,
and the encrypted copy takes the time of a plain one. (The packet counts
include the 16 MiB LUKS2 header area that luksFormat writes.) `luksFormat`
writes only the header, not the whole disc.

Still missing in step 1: the module does not set this up by itself
(`mount` on an encrypted disc), and write-once discs (VAT needs our own
layer under UDF, step 2).

## Step 2: native encryption (done in udf26fs and mkudf26)

`mkudf26 --encrypt` writes a LUKS2 header and makes the UDF volume inside;
`udf26fs` asks for the passphrase (or `-o keyfile=FILE`) and mounts it.

- Layout: as cryptsetup makes it. Two header copies (16 KiB each, JSON
  metadata, SHA-256 checksums), one key slot at 32 KiB, the encrypted area
  from 16 MiB to the end of the medium. aes-xts-plain64 with a 512-bit key
  (AES-256-XTS), encryption unit = the UDF block (2048 on optical discs);
  the key slot's key is derived with Argon2id (1 GiB, 4 passes, 4 lanes; at
  most half the machine's memory); a PBKDF2-SHA256 digest checks the volume
  key.
- Where: in the device layer (`src/io/dev.c`), at the very bottom, just
  above the commands sent to the drive. Everything above it sees the
  decrypted area as the medium, so an encrypted disc keeps whole packets,
  write verification (FUA read-back, compared after decryption), damaged
  zones, read turns, the speed limit and the read rescue: what LUKS on top
  of `/dev/srN` (step 1) loses.
- Compatible both ways (`tests/vm/t10_crypt.sh`, vm.t10.crypt and
  media.crypt): cryptsetup accepts what mkudf26 writes and opens it, the
  in-tree `udf` reads what udf26fs wrote; udf26fs opens media formatted by
  `cryptsetup luksFormat` (argon2id or pbkdf2, sectors of 512 to the block
  size) with the UDF volume made through dm-crypt. Tested on image files
  and on a real DVD-RW (udf26fs writing at 2x with verification).
- Code: `src/crypt/` - SHA-256, HMAC, PBKDF2, BLAKE2b, Argon2id, the
  LUKS2 header and JSON, the anti-forensic splitter, written for this
  project in portable C with no library (for the Windows driver later);
  AES-XTS from the kernel through AF_ALG (`xts_linux.c`). Known-answer tests
  against hashlib, OpenSSL and python-cryptography: `tests/unit/test_crypt.c`
  (unit.crypt).
- Handled: LUKS2, aes-xts-plain64, key slots with argon2id or pbkdf2-sha256,
  luks1 AF with sha256, one data segment. Refused with the reason: LUKS1,
  other ciphers, integrity, a reencryption in progress, an encryption unit
  larger than the UDF block.
- The volume key stays in the memory of the process using it, never on disk;
  key files are read whole, as `cryptsetup --key-file`.

- Write-once discs (BD-R, DVD-R, DVD+R) and their images: `mkudf26 -w --encrypt`;
  the 16 MiB before the encrypted area are written in one ordered pass
  (header, key slot, zeros), then the volume with its VAT inside the
  encrypted area; udf26fs appends sessions as on a plain disc. Tested on
  images (t10) and on a real BD-R and DVD-R (t12): sessions appended, the
  last one closed (`-o close`), then cryptsetup + the in-tree udf and the
  module read the same. On a DVD-R the drive leaves a linking block (16
  blocks) after the header; the volume starts after it, in the empty
  system area. While the last session is open only udf26fs reads the disc
  (the drive reports no readable size to the kernel); after `-o close` the
  kernel may keep the old size until the disc is reinserted.

## One mount (done)

`make install` links `/sbin/mount.udf26` to `udf26-unlock`; mount(8) runs
it for `-t udf26`, so one command mounts any udf26 medium:

    mount -t udf26 /dev/sr0 /mnt/disc          # asks for the passphrase if encrypted
    mount -t udf26 -o keyfile=/root/k disc.img /mnt/disc
    # /etc/fstab
    /dev/sr0  /mnt/disc  udf26  noauto,noatime  0 0

An image file gets a loop device that goes away at unmount. Without a
terminal (an fstab mount at boot) the passphrase is asked through
systemd-ask-password. Generic options (ro, noexec, noatime...) become mount
flags; `keyfile=` is the helper's; the rest goes to the module. Tested by
`tests/vm/t13_mount_helper.sh`.

## The kernel module (done)

`udf26-unlock [--key-file FILE] [-o OPTIONS] DEVICE MOUNTPOINT` opens the
header in userspace (passphrase, Argon2id), puts the volume key and the
layout in a *logon* key (the kernel keeps it; no process can read it back,
as cryptsetup does with dm-crypt), and mounts with `-o key=udf26:UUID`. The
module takes the key, puts its block layer (`kernel/pktwrite.c`) on top of
the medium with aes-xts-plain64 from the kernel's crypto API (the IVs of
dm-crypt), and mounts that; the key is invalidated in the keyring once the
mount has it. Packets hold encrypted data, so on DVD-RW and CD-RW what is
gathered, filled in and verified (FUA read-back) is what is on the disc; on
DVD+RW and BD-RE writes are gathered in whole ECC blocks; disks and loop
devices are written in place; discs it cannot write are mounted read-only.

Tested by `tests/vm/t11_kmod_crypt.sh` (media.kcrypt): images by mkudf26
and by cryptsetup (argon2id/2048, pbkdf2/512) on loop devices, a real DVD-RW
and a real CD-RW: the module writes a tree, then cryptsetup + the in-tree
udf, udf26fs and the module read-only read the same; a wrong passphrase is
refused; 37/37.

Block size: encrypted media always get 2048-byte blocks and a 2048-byte
encryption unit, as a disc has, also on a hard disk with 512-byte sectors
and inside a cryptsetup mapping (mkudf26 chooses it by itself); only a disk
with 4096-byte sectors gets 4096. The module maps 2048-byte blocks; a
volume someone made with 512-byte blocks inside a container mounts with
udf26fs only.

Still to do:

- adding and removing key slots ourselves (cryptsetup does it today).

After the Windows driver (not critical: disks do best with sequential
writes too):

- the module's encryption on several CPUs for fast disks (`plain` mode),
  as dm-crypt does with per-CPU work queues;
- no fixed limit of 8 packet devices;
- encrypt packet N+1 while the drive writes packet N.
- VM tests that share the loaded module (no reload), to test two drives
  at once through the module. Today cryptsetup does it on our
  discs: after `cryptsetup luksAddKey` udf26fs opens with the new passphrase,
  and after `cryptsetup luksKillSlot` of the first one, no longer with it
  (checked in the VM).

## Later: LUKS2 on Windows

Part of the Windows driver (after the current work): the same discs opened
and written on Windows, so the LUKS2 side is ported there too:

- read and write the LUKS2 header and key slots (JSON metadata, anti-forensic
  splitter), derive keys with Argon2id (and PBKDF2 for older containers),
  AES-XTS below the UDF file system, in the driver;
- for every Windows the driver targets (95/98/Me, XP, 7, 10 optional): the
  old ones have no usable system crypto (no XTS, no Argon2), so AES, XTS and
  Argon2id are carried in the driver itself, written for it; the target CPUs
  of 9x have no AES instructions, a table implementation is enough there;
- the formatting tool offers `--encrypt` as `mkudf26` does; a disc
  encrypted on Windows opens with `cryptsetup` and with our Linux driver,
  and the other way round.
