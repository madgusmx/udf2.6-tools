# udf26 kernel module: writing (K2)

K1 reads UDF 2.01/2.50/2.60. K2 makes the module write, first on the
current Debian kernel, so that it can then be carried back to old kernels
(2.4, 2.6) where FUSE is not an option. The goal of K2: mount a disk image,
a USB stick, a DVD+RW or a BD-RE read-write with the module, change it, and
have Windows, udfinfo and udf26fs read the result.

## Split: portable core and per-kernel glue

The split K1 made is kept and extended:

- `kernel/core/` - portable C89, no kernel API (declarations at the top of
  blocks, no `//`, gcc 2.95 friendly). It knows the on-disk format and the
  write logic. It reaches blocks only through callbacks the glue provides:

  ```c
  struct u26_io {
      void *ctx;
      int  (*get)(void *ctx, u64 block, u8 **data, void **handle);   /* read, pin */
      int  (*getz)(void *ctx, u64 block, u8 **data, void **handle);  /* new block: zeros, no read */
      void (*dirty)(void *ctx, void *handle);
      void (*put)(void *ctx, void *handle);
  };
  ```

  On Linux the glue maps them to buffer heads (`sb_bread`, `sb_getblk`,
  `mark_buffer_dirty`, `brelse`), which exist with the same meaning from 2.0
  to 6.x. The userspace tests map them to an image file in memory.

- the glue (`super.c`, `inode.c`, `dir.c`, `file.c`) - VFS operations for one
  kernel generation, locking, the page cache, mount options.

The same core code is then built three ways: in the 6.x module, in the
userspace unit tests (`tests/unit/test_kcore.c`, checked with udfinfo and
our userspace volume layer), and later in the 2.4/2.6 modules.

## What the core does

1. **Descriptors out:** tag with CRC and checksum, file entry and extended
   file entry, file identifier descriptors, short and long allocation
   descriptors, allocation extent descriptors, the integrity descriptor.
2. **Space:** the physical partition's space bitmap and, on 2.50+, the
   metadata partition's bitmap file, loaded at mount, changed in memory,
   written back by `sync_fs` and at unmount. First-fit allocation near a goal
   (the file's last block), as the userspace allocator.
3. **Files:** create, write (embedded data turned into extents when it no
   longer fits in the entry), truncate, delete; extents merged when
   contiguous; holes.
4. **Directories:** add an entry (in a free deleted slot of the right size,
   or at the end), remove (deleted flag, as Windows and the in-tree udf do),
   rename, link counts, `..`.
5. **Integrity:** the volume is marked open at the first change and closed
   with the free space and file counts at unmount, so that a crash leaves a
   volume that every implementation knows to check. Unique IDs from the
   integrity descriptor's next unique ID.

## Media, in order

1. **Disk images, USB sticks, disks** (any block size).
2. **DVD+RW, BD-RE, DVD-RAM:** the drive takes 2048-byte writes anywhere and
   does its own read-modify-write of the 32 or 64 KB unit; the sr driver
   passes them through. Slow on scattered writes, but correct.
3. **DVD-RW fully formatted (restricted overwrite), CD-RW in fixed
   packets:** the drive refuses writes not aligned to whole packets (16
   blocks on DVD, 32 on CD), and the cdrom layer refuses to open these discs
   for writing at all. The module's packet layer (`kernel/pktwrite.c`, built
   into `udf26.ko`) puts a block device on top of the drive: it gathers
   2048-byte writes into
   whole packets in memory (at most 4 MB, written within 5 s, and at every
   flush, FUA write and last close), reads from the disc the blocks of a
   packet that were not written, and writes each packet in one command, in
   ascending order, then sends SYNCHRONIZE CACHE as an MMC command (sr
   declares no write cache, so a block-layer flush never reaches the drive;
   without it the drive keeps answering "long write in progress" and the
   cdrom layer reports no medium). A read-write `mount -t udf26 /dev/srN` of
   such a disc sets the packet device up by itself and removes it at
   unmount; `/sys/class/pktwrite/add` and `remove` do it by hand. On a
   CD-RW it selects fixed-packet recording (mode page 05h) first.
4. **Write-once (DVD-R, DVD+R, BD-R, VAT) and damaged zones** in the kernel: later.
   Neither is needed to share discs with Windows; both are delicate.

Not in the module: speed limiting, formatting, closing sessions. Those stay
in userspace (`udf-drive`, `mkudf26`, `dd.optical.drive`), run before
mounting.

## Order of work

1. Core: descriptor encoders and their round-trip tests (encode, then
   decode with the K1 core and with the userspace volume layer).
2. Core: bitmaps and allocation, with a userspace image test.
3. Core: file write and truncate; directory add/remove; integrity
   open/close. A userspace driver of the core that replays random
   operations against a model, then udfinfo and udf26fs check the image.
4. Glue 6.x: write paths through the page cache, inode and directory
   operations, `sync_fs`, remount, statfs. VM tests: the K1 suite plus
   write tests (rsync of real trees, then udf26fs and udfinfo compare;
   Windows reads the image).
5. Optical media 2, then 3.

## State

Done in the core and checked in userspace (`unit.kcore`, `unit.kwrite`):
encoders, bitmaps (physical, and the 2.50+ metadata bitmap file, embedded or
not), integrity open/close, unique IDs, file extents with holes, entries
created and patched in place, directories (slot reuse, embedded contents
moved to blocks), the metadata partition grown when it fills (aligned runs,
its bitmap moved out of its entry when it outgrows it). `unit.kwrite` mounts images made by our formatter (2.01,
2.50, 2.60) with the core, writes files and a 120-entry directory, deletes,
closes, then the userspace driver reads every file back and udfinfo checks
the free space and the integrity state.

The 6.x glue writes: `tests/vm/t07_kernel_write.sh` (vm.t07.kwrite) copies
real trees, renames, truncates, links and deletes with the module on 2.01,
2.50 and 2.60 (512, 2048 and 4096-byte blocks); the module after a remount,
udf26fs and the in-tree udf read the same, udfinfo finds the volumes closed
with the free space statfs reported; remount read-only to read-write works;
write-once volumes fall back to read-only. (The in-tree udf skips symbolic
links whose contents take more than one block; ECMA-167 allows them, and
udf26fs and the module read them.)

`pktwrite` writes: `tests/vm/t08_pktwrite.sh` (media.pktwrite) formats a
real DVD-RW in restricted overwrite, mounts it with `udf26` straight from
the drive (through the packet layer), copies a tree, a 50 MB file and 600 small files, renames, deletes
and truncates; the module straight on the drive and udf26fs then read the
same, and a second session through a packet device made by hand too. (About 1700 packets for
the copy, 58 of them filled in from the disc.) The same test passes on a
CD-RW formatted in fixed packets of 32 blocks in a USB drive (876 packets,
56 filled in, 211 s for the copy).

Every flush writes its packets in ascending order, sends SYNCHRONIZE CACHE,
then reads them back in the same order with READ(10) and Force Unit Access
(from the disc, not the drive's buffer) and compares, as udf26fs does. A
packet that fails to write or to compare is written once more and verified
again; if it fails again the error goes up to the file system at the next
flush (fsync, unmount). `udf26.pkt_verify=0` turns verification off; a drive
that refuses FUA reads turns it off by itself, with a warning. On the DVD-RW
of t08 the copy takes 180 s verified, 114 s not.

A mount puts the packet layer on every rewritable disc (DVD-RW, CD-RW,
DVD+RW, DVD-RAM, BD-RE), also those the drive writes in place, so that
their writes are gathered, verified and kept until the disc has them.

A disc taken out, or a drive unplugged, while the module writes: the
packet layer tells it from a bad disc by asking the drive (TEST UNIT READY:
no medium, becoming ready, medium changed; or the device gone), releases
the drive (ALLOW MEDIUM REMOVAL, and closes it: the tray opens), keeps
every packet not yet confirmed, and looks for the same disc every two
seconds at its path and in every optical drive. The disc is known by its
primary volume descriptor (decrypted, on an encrypted disc), read when the
device was set up. When it is back the medium is probed again (same packet
size and alignment) and every packet not yet confirmed is written again:
packets are let go only after SYNCHRONIZE CACHE and the read-back, since
what the drive's own buffer held goes away with the disc. A fill-in read
that fails because the disc went is never written as zeros. Writes wait
`udf26.pkt_wait_medium` seconds (default 3600, 0 no limit), reads two
minutes, an unmount five; nothing is given up before six looks as well
(after a suspend the time may pass with none made), the late ones 20 s
apart. A disc that does not come back: its packets are reported lost and
the device fails from then on. The drive is opened once ready, and its
size read again when the cdrom layer took its 1 GB default (a disc looked
at while becoming ready). `tests/vm/t15_kmod_resilience.sh` opens the
tray of a real drive in the middle of a 400 MB write (plain and encrypted
discs) and unplugs the drive (SCSI device deleted, host scanned): the same
disc goes on and everything is read back by udf26fs.

Still to do:
- damaged zones under pktwrite (a packet that fails twice is reported, not moved);
- write-once media and damaged zones in the module;
- a separate metadata mirror (refused for writing today);
- following an integrity sequence that continues in another extent.

## Licensing

The module is GPL-2.0-or-later (pending the author's confirmation); the
userspace tools are GPL-3.0. Code is not copied from the userspace driver
into the module; the core is written for the kernel's constraints, and the
userspace driver serves as the reference its output is checked against.
