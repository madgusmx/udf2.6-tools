# Kernel module (F7)

Goal: the Linux kernel itself reads and writes UDF 2.01, 2.50 and 2.60
volumes, on every medium the FUSE driver handles, with the same rules
(write speed, verification, damaged zones), and on as many kernel versions
as practical, from 2.4 on.

The in-tree `udf` driver reads 2.50/2.60 but writes only up to 2.01, and on
optical media only through packet writing. The module registers its own
file system type, **`udf26`**, so both can coexist: `mount -t udf26`.

## License

The kernel loads GPL-compatible modules only (GPL-2). The module's sources
are **GPL-2.0-or-later**: usable in the kernel, and compatible with the
GPL-3 userspace. Code of the userspace driver is not copied into the module
unless relicensed the same way by its author; on-disk constants are
restated in `kernel/udf26.h`.

## Design

- **Classic block API** (buffer heads, `get_block`, `mpage`/`block_read_full_*`)
  rather than iomap: it exists from 2.4 to today, which keeps the port to
  old kernels small. Version differences live in `kernel/compat.h`.
- **Block size** = the UDF logical block size, found by probing the anchor
  (256, N-256, N) with each size the device allows.
- **Partition maps**: physical; metadata (2.50+: the metadata file's
  extents map metadata blocks; the mirror is used when the main file entry
  cannot be read); virtual (VAT, write-once); sparable (the sparing table remaps whole packets).
- **Inode numbers** come from the file entry's location (partition, block),
  as in the FUSE driver.
- **Names**: OSTA CS0 (compression 8 and 16) to UTF-8.
- **Writing** (K2 on): the page cache and buffer heads for random-access
  devices; optical media need whole write units (packets) and the drive's
  MMC commands: an own packet layer below the file system, with the
  verification and damaged zones of `docs/DAMAGED_ZONES.md`.

## Portable core

For the backports (down to 2.4, perhaps 2.2, built with compilers as old as
gcc 2.95), the module is split, before K2, into:

- a **portable core** (`kernel/core/`): on-disk parsing and, later, the
  write logic, in conservative C (C89: declarations at the top of blocks, no
  kernel API), reaching the medium through a few callbacks (read a block,
  map, allocate);
- a thin **glue layer** per kernel generation: VFS registration, inodes,
  page cache, block I/O.

K1 is split this way: `kernel/core/udf26_core.c` (descriptors, partition
maps, file entries, allocation descriptors, FIDs, names, symbolic links,
timestamps; its own CRC and date arithmetic) builds with `-std=gnu89
-pedantic` and is also tested in userspace (`tests/unit/test_kcore.c`);
`super.c`, `inode.c`, `dir.c` are the glue for Linux 6.x.
Packet writing for optical media is built into the same module
(`kernel/pktwrite.c`): a block device on top of the drive that writes whole
packets, set up by a read-write mount of a disc that needs it (see
`docs/KERNEL_WRITE.md`). One module, one driver.

## Phases

| Phase | Scope | State |
|-------|-------|-------|
| K1 | Read-only: anchors, volume descriptors, partition maps (physical, metadata with its mirror), file set, directories, files (short/long ADs, extent chains, embedded data), symbolic links, timestamps, permissions, `statfs` | done: Linux 6.12; t05 (2.01, 2.50, 2.60; 512, 2048, 4096-byte blocks) and a real DVD-RW, identical to udf26fs |
| K1.1 | VAT (write-once discs), anchor of the last session of multi-session discs | done: t05 write-once images with two sessions; real BD-R/DVD-R/DVD+R/CD-R pending (virgin discs kept for the end of F7) |
| K1.2 | Sparable partitions (spared packets; Windows formats CD-RW/DVD-RW so) | done: t05 image by mkudffs + the in-tree udf with a packet relocated as a drive would, identical to the in-tree udf |
| K1.3 | Devices (major/minor from the extended attribute), named streams | |
| K2 | Write on random-access devices: allocation (space bitmaps, metadata partition), file entries, directories, integrity descriptor, Non-Allocatable Space respected | |
| K3 | Rewritable optical media: packets, write speed rule, verification, damaged zones | |
| K4 | Write-once media (VAT) | |
| K5 | Older kernels: per branch, the latest release first, then the first, then one in the middle; compatibility table; automated | |

## Testing

Only in the test VM (never on the workstation): `tests/vm/` builds the
module there against the running kernel, loads it, and checks it against
images made by `mkudf26` and the FUSE driver, and against real discs: every
file read through `udf26` must match what the FUSE driver and the in-tree
`udf` read.
