# Write Engine v0.3 — Design

Branch: `motor-escritura`. The previous state is preserved as commit `b8c32a1` (v0.2.15-4) on `master`.

## Goal

Read **and write** support for UDF 2.60 (and 2.01/2.50) on Linux, through FUSE, on:

| Medium | Access mode | UDF layout |
|---|---|---|
| USB stick / disk / image file | random | physical partition + space bitmap (+ metadata partition on 2.50/2.60) |
| DVD-RW (restricted overwrite), DVD+RW, BD-RE | random, physical write unit 32 KiB (DVD) / 64 KiB (BD) | same as above |
| DVD-R, DVD+R, BD-R (SRM) | append-only (sequential) | VAT (virtual partition) |

The Linux kernel can only write UDF up to revision 2.01; it mounts 2.50/2.60 read-only. This project fills that gap.

## Core principle: everything changes in RAM, the medium is written in sequential bursts, nothing blocks

The old driver wrote 2 KiB sectors one at a time (`lseek` + `write`) from several FUSE threads sharing one file descriptor, with no cache of its own. On optical media that is fatal: every small or out-of-order write forces the drive to seek, or to read-modify-write a whole ECC block.

### Model

1. **Mount**: all metadata is loaded into RAM (metadata file, space bitmap, LVID; directories on demand, then kept).
2. **Normal use**: every operation (create, write, rename, delete, chmod…) only touches in-RAM structures. File data goes to a **staging area**: RAM up to a configurable limit, then spill-over to a file on local disk (`--staging=DIR`), because a 25–128 GB Blu-ray does not fit in RAM.
3. **Background commit**: a dedicated writer thread flushes the staged changes to the medium **while the filesystem keeps accepting new changes**.

### Commit triggers (defaults, all configurable)

| Trigger | Default (rewritable / USB) | Default (append-only) | Why |
|---|---|---|---|
| Idle time since last change | 5 s | 5 s | flush as soon as activity pauses |
| Maximum age of the oldest dirty change | 30 s | 30 s | bounds data loss on power cut |
| Dirty volume | 256 MiB | 256 MiB | keep the drive streaming during big copies |
| `fsync` / `syncfs` / unmount | immediate | immediate | explicit durability requests |

Append-only media (DVD±R, BD-R) stream file data to the Next Writable Address continuously, but write a new VAT (the checkpoint that makes the data visible) at most every **5 minutes** or on `fsync`/unmount, because every VAT costs space that can never be reclaimed.

### Non-blocking guarantee (epochs + copy-on-write)

Changes belong to an **epoch**. Starting a commit:

1. takes the filesystem lock for a very short moment (memory operations only, no I/O);
2. closes the current epoch *N* and opens epoch *N+1*;
3. serializes epoch *N*'s metadata (file entries, directory blocks, bitmap, LVID) into a private snapshot buffer;
4. releases the lock and hands the snapshot to the writer thread.

From then on, new writes go to epoch *N+1*. If an application modifies a block that epoch *N* is still writing, the block is **copied on write**: epoch *N+1* gets its own copy and epoch *N* keeps writing the version it froze. No application thread ever waits for the medium.

Commits are serialized: if epoch *N+1* becomes due while *N* is still writing, it starts as soon as *N* ends, and meanwhile keeps accumulating changes.

The only waits that remain are deliberate:

- `fsync` waits until the epoch that holds that file is on the medium (that is exactly what `fsync` means); other threads keep working.
- **Physical limit**: if applications write faster than the drive for longer than the staging area can absorb (RAM plus the spill file), something must give. Writers are then throttled, never failed; the size of `--staging` decides when that happens. With an SSD-backed spill file this is many GB.

### Commit order

- Rewritable: **file data → file entries and directories → metadata mirror → space bitmap → LVID** → `SYNCHRONIZE CACHE`.
- Append-only: **file data → new FEs/directories → VAT in the last written sector** → `SYNCHRONIZE CACHE`.

Within each group, dirty blocks are sorted by LBA, merged into contiguous runs, and on rewritable optical media aligned to the physical write unit (edges are completed from the cache, or read once).

### Crash consistency

- The first change after mount writes the LVID as *open*; the final commit at unmount marks it *closed*. A volume found open at mount time is reported, and can be mounted read-only.
- On rewritable media, the data blocks of an epoch are written before the metadata pointing to them, so a power cut leaves the previous epoch's state plus orphaned blocks, never pointers to garbage.
- Blocks freed in epoch *N* are not reused until epoch *N* is fully committed.
- With a VAT, the valid state is always the last complete VAT; an interrupted commit simply does not exist.

## Layers

```
fuse_ops.c        FUSE operations on the in-RAM model
fs/  inode, dir   in-RAM inodes and directories, dirty tracking, unique IDs
alloc.c           allocator: in-RAM bitmap, contiguous extents, excluded ranges
bcache.c          block cache by LBA, epochs, copy-on-write, staging with spill-over
commit.c          writer thread, triggers, run building, alignment, ordering
dev.c             large thread-safe pread/pwrite, medium profile, write unit,
                  NWA (READ TRACK INFO), SYNCHRONIZE CACHE, bounded retries
```

Kept from the old code: ECMA-167 structures (`include/udf_ecma167.h`), CRC, AVDP/VDS/FSD/FE/EFE parsing, metadata partition loading, SG_IO medium detection, timestamps and Unicode helpers.

Replaced: `io/sector_io.c`, the allocator in `udf201_write.c` (it ignored the space bitmap), extent writing, and `udf_flush`/`udf_release` as write triggers.

## Allocation

- In-RAM space bitmap; allocation searches contiguous ascending runs from a "write head", so commits are as sequential as possible.
- A growing file extends its last extent when the next block is free; otherwise it opens a new extent (it never reallocates the whole file).
- On a VAT volume nothing is freed: everything is appended at the NWA and the VAT remaps virtual blocks.
- The allocator accepts a list of **excluded ranges** (hook for damaged zones, below).

## Damaged zones (deferred, kept in scope)

Scratched discs and unreliable drives lock up if pushed: after 10–15 retries a disc is often lost for good. To be built on top of the new engine:

- `dev.c` caps its own retries (e.g. 2) and, where the drive allows it, lowers the drive's internal retry counts with mode page 01h (*Read/Write Error Recovery*) via MODE SELECT.
- A write failure marks a zone around the sector (±5 MiB by default, configurable) in the persistent `.udf.error` file; the allocator excludes it.
- On rewritable media, the failed run is relocated outside the zone within the same commit, and metadata points to the new location.
- On VAT media, the failure ends writing at that point; writing resumes past the zone if the medium allows it.
- Failed reads return EIO immediately, with no retry loops.

## Phases

| Phase | Scope | Exit test |
|---|---|---|
| F0 | environment, test harness on loop images | `mkudffs` 2.01/2.50/2.60 + kernel read-only mount |
| F1 | `dev.c` + `bcache.c` + `commit.c` (images/USB) | unit tests; ordered, merged writes; writers never block during a commit |
| F2 | bitmap-based allocator; bitmap, LVID and mirror write-back | `udfinfo` and the kernel see a consistent volume |
| F3 | FUSE operations on the in-RAM model | multi-GB rsync, unmount, remount, `diff -r`, cross-check with the kernel driver |
| F4 | rewritable optical: profiles, alignment, SYNCHRONIZE CACHE | real DVD-RW (RO) and BD-RE; sustained throughput |
| F5 | append-only: VAT read/write; DVD±R, BD-R | successive checkpoints readable on Linux and Windows |
| F6 | damaged zones (deferred) | fault injection with `dm-flakey` / images with errors |
| F7 | kernel module, distributed with DKMS from our own apt repository: the volume layer, allocator and write engine in kernel C (on the page cache); packet writing for optical media derived from the last `pktcdvd` (Linux 6.4, GPL-2.0, copyrights kept) with BD-RE and no spare area; `udf26fs` remains the reference implementation and test oracle | the same batteries as F3–F6 against the module, on a matrix of kernels in VMs (Debian 12/13, backports, mainline), with real drives passed through; signed for Secure Boot (MOK) |

Module names: `udf26` (file system) and `pktwrite` (packet writing), with their own device
nodes and ioctl numbers; never `udf` or `pktcdvd`, which exist in the kernels we target
(`pktcdvd` up to 6.4) and would collide in backports. The code is split into a portable
core (on-disk format, allocator, packet logic: no kernel API, conservative C) and a thin
glue layer per kernel generation, so that later backports — down to 2.4 and 2.2 kernels
for retro systems — replace only the glue.

Packages: `udf2.6-tools` (`mkudf26`, `udf26fs`, `udf-inspect`; it handles UDF 2.01 and
2.50 too), `udf26-dkms` and `pktwrite-dkms`.

F7 exists because FUSE adds a cost per operation (small files and metadata are several
times slower than in the kernel). The kernel module is GPL-2.0 (required for GPL-only
kernel symbols); the user-space programs stay GPL-3.0 and never contain `pktcdvd` code.
