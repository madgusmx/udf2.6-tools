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

## Step 2: native encryption (after K3/K4)

- Layout: a LUKS2 header at the start of the medium, then a UDF volume
  inside the encrypted area. `mkudf26 --encrypt` makes both in one step; a
  mount asks for the password and mounts the UDF inside. The container is
  never formatted as anything else.
- LUKS2-compatible on purpose: without our driver, `cryptsetup` opens the
  disc on any Linux and the UDF volume inside is the same. No closed format.
- Standard constructions only, no invented cryptography: AES-XTS for the
  data (AES-128-XTS, AES-256-XTS; "512-bit" keys are AES-256 in XTS mode,
  two 256-bit keys), Argon2id to derive the key from a password, several
  key slots (change the password without rewriting the data).
- No library dependency: the kernel's crypto API in the module, the same
  through AF_ALG in `udf26fs`.
- Below UDF, above the packet layer: works on every medium. XTS encrypts
  each block by its position, which suits write-once discs (VAT, appended
  sessions): no squashfs image needed for BD-R/DVD±R.
- Cost: a system without the password sees a LUKS disc, not UDF, as with
  any whole-disc encryption. Encryption is optional; plain discs stay plain
  UDF.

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
