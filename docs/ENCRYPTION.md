# Encryption (planned)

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

## Step 1: LUKS on the module's packet device (no new code)

The packet layer (`kernel/pktwrite.c`) is a plain block device on top of
the drive that takes writes of any block and writes whole packets. LUKS on
it (`cryptsetup luksFormat --sector-size 4096 /dev/pktwrite0`, then
`mkudf26` on the mapped device) should make DVD-RW and CD-RW encryptable and
BD-RE fast. To do: test it on the real DVD-RW, measure, document.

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
