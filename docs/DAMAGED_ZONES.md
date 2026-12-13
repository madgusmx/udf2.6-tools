# Damaged zones (F6)

Goal: a disc is used until it dies. A scratch or a worn area must cost some
space, never a frozen drive, a hung system or files that can no longer be
read. Rewritable discs (DVD-RW, DVD+RW, BD-RE, CD-RW, DVD-RAM) wear out; the
driver spreads the wear and steps around what fails.

## Principles

1. **Never fight the drive.** A drive that hits a bad sector retries for
   seconds or minutes per command, wearing the laser and the mechanism and
   freezing whoever waits on it. The driver avoids reading or writing where
   it already knows the disc is bad, and asks the drive itself to retry
   less.
2. **Discard generously.** A scratch crosses many tracks: on every turn of
   the disc it hits sectors again. Marking single sectors only leads the
   drive back into the scratch. The driver discards whole **skip units**,
   aligned, of roughly the same physical size on every medium:

   | Medium | Skip unit |
   |--------|-----------|
   | CD     | 1 MiB (512 blocks) |
   | DVD    | 6 MiB (3072 blocks) |
   | BD     | 25 MiB (12800 blocks) |

   When a unit fails, it is discarded; if the next one fails too, it is
   discarded as well, until a unit works. No probing inside a bad unit, no
   pattern detection: a few megabytes are cheap, a stuck drive is not.
3. **Standard, hidden, respected by everyone.** Discarded units are recorded
   in the UDF **Non-Allocatable Space Stream** (`*UDF Non-Allocatable Space`
   in the System Stream Directory of the File Set Descriptor; UDF 2.00+) and
   marked allocated in the space bitmap. A system stream is not a file in
   the tree: nobody opens it by mistake, and Windows and the Linux kernel
   never allocate there although they know nothing of this driver. On UDF
   2.01 media without a system stream directory, one is created.
   (An own `.udf.error` file was the earlier plan; dropped.)
4. **The hardware defect table is optional.** Formatting with the drive's
   spare areas (BD-RE format 30h, DVD-RAM defect management) halves the
   write speed (the drive writes, waits a turn, reads back, compares).
   Default: no spare areas; `mkudf26 --spare` for drives where it works.

   **Measured with the spare areas on (December 2026).** A BD-RE DL left
   with its factory format (spare areas: 23259136 blocks instead of about
   24438784) in a Panasonic UJ260 over USB, at 2x, filled with 1000 MB
   files by `udf26fs` (t16): WRITE(10) of 128 KiB took 66 ms each (2.0 MB/s
   while writing), our FUA read-back 75 ms each (1.7 MB/s), so about
   0.9 MB/s overall, roughly 19 minutes per gigabyte. Writing and verifying
   did not step on each other (separate turns); every block was simply
   verified twice, once by the drive and once by the driver. That is why
   the hardware spare areas stay off: the driver's verification and its
   damaged zones already cover what they do. Before a long test or use,
   check that `udf-drive` reports the full capacity; a BD-RE with spare
   areas is formatted again quickly without them (format type 31h).

   **The same disc, step by step (UJ260 over USB, 2x, 1000 MB files,
   writing with the driver's verification):**

   | Step | Write | Verify | Overall |
   |---|---|---|---|
   | factory format, spare areas on | 2.0 MB/s | 1.7 MB/s | 0.9 MB/s |
   | format 31h, no spare areas, 128 KiB per command | 4.5 MB/s | 2.0 MB/s | 1.36 MB/s |
   | no spare areas, 1 MiB per command (0.5.7) | 4.5 MB/s | 3.9 MB/s | 2.0 MB/s |
   | no spare areas, 2 MiB per command (USB limit raised) | 4.5 MB/s | ~4.2 MB/s | 2.09 MB/s |

   Commands are now as large as the host adapter takes for SG_IO (the
   queue's hardware limit, 1 MiB behind this USB bridge), not the smaller
   limit the kernel uses for its own requests: each FUA read of the
   verification waits for the disc to come round once, so fewer, larger
   reads nearly doubled it. Raising the USB bridge's own limit to 2 MiB
   (root) added 3 %: not done. Writing stays near 1x where 2x is offered:
   the drive's own limit on this disc.

## Writing

- **Verify after write (default on optical media; `-o noverify`).** After a
  commit's burst: SYNCHRONIZE CACHE, then read the burst back and compare
  with the RAM copy: the last 16 MiB with FUA (Force Unit Access, so the
  drive reads the disc, not its buffer), the rest with plain reads (it has
  left the buffer; FUA costs a revolution per command on some drives:
  a Panasonic UJ260 behind USB 2, 64 KiB commands, verified at 1.3 MB/s with
  FUA and reads 5.1 MB/s without). `-o verify=onerror` verifies only after
  a write or flush has failed. Blocks stay in RAM ("written, not verified")
  until verified, so a bad write can still be placed elsewhere. Drives read
  faster than they write: cheaper than the drive's own verification.
- **A failed write or verify:** the skip unit is discarded (and the next if
  it fails too); the blocks are written again elsewhere in the same commit;
  metadata points to the new place; the zone is recorded in the stream with
  that commit. Readable data of other files in the discarded unit is moved
  out (see Rescue).
- **Only damage counts.** The drive's sense data decides: a medium error
  (sense key 3 or 4) or data that reads back wrong is damage; a refused
  command (5, 7, 8) or a drive that is not ready (2: no disc, tray open,
  busy; 6: disc changed) is retried and never sets anything aside. Every
  failure is logged with its sense bytes.
- **A damaged run grows.** A sticker or a scratch spans many units. A new
  run takes the failed unit and the one before it: damage seldom starts
  exactly where the first failed write landed, and writes reach the disc in
  any order. If the unit before must stay (volume structures), only the
  failed unit is taken. A
  failure within 8 units of the current damaged run, on either side, belongs
  to it: the run grows toward the failure, the gap included, by 1, 2, 4,
  then 8 units at a time (three of each size); a commit that succeeds starts
  the size over at 1. While a run exists, new data is placed at least 8
  units away from it whenever there is free space elsewhere, so the drive
  is not sent back to the edge of the damage. The log names each area set
  aside and the extent of the run.
- **Media written in order** (a quick-formatted DVD-RW past its formatted
  area; write-once media): the drive accepts only its next writable block,
  so damage there cannot be stepped over. The driver stops allocating, says
  so, and new writes fail with "no space". A DVD-RW can be formatted fully
  once (`udf-drive --format-full`, the whole disc is written: 15 to 30
  minutes); afterwards it is rewritten in any order and damaged runs are
  stepped over like on DVD+RW, BD-RE or a CD-RW in fixed packets. A fully
  formatted DVD-RW is never quick grown, closed or reformatted by these
  tools.
- **Write-once media (VAT):** nothing to rewrite; the failed blocks are
  appended again past the zone and the VAT points to the good copy.
- **Room to move contents.** On media rewritten in place, 16 skip units
  (96 MB on DVD; at most 2% of the partition) stay free: new file data gets
  "no space" before taking them, and `df` does not count them. A write that
  fails on a full disc can then always be relocated; without that room the
  commit could not complete and what was not yet on the disc was lost.
- **Damage known before formatting.** On rewritable discs written in any
  order, `mkudf26` tests the surface first (`--check`, on by default
  there): a test write every 4 skip units, read back. A damaged stretch is
  measured with as few failed writes as possible (a failed write on a worn
  disc can take half a minute): forward in doubling strides until a write
  succeeds, then each edge bisected down to one unit. The stretches, each
  with the unit on either side (the edges of old damage are marginal: a
  write there may pass once and fail the next time), are recorded in the new volume as zones; one
  that reaches the end of the disc shortens the volume. mkudf26 warns how
  much space remains usable. `udf-drive --format-full` reports a format
  that failed at its very end but left the disc fully formatted as usable.

## Reading and rescue

- Reads inside a recorded zone fail at once (EIO) without a command to the
  drive.
- A read error outside known zones: one attempt per block, no retry loops;
  the unit becomes suspect and is discarded at the next commit (rewritable
  media) after moving out what can still be read.
- **Rescue of a file in a bad unit:** each block is read once; what reads is
  copied to a healthy place; what does not is filled with zeros, so that a
  video or document still opens and a player skips the gap. The damaged
  files and the byte ranges lost are logged and listed by `fsck.udf26`.
- While rescuing, the drive's own retries are lowered (mode page 01h,
  Read/Write Error Recovery: read and write retry counts) and commands get
  short timeouts.

## Wear

- The allocator is next-fit: it continues after the last allocation and
  wraps at the end, instead of reusing the start of the disc, so every area
  is rewritten about equally. Free space shrinks as zones die; that is the
  price of using the disc to the end.

## fsck.udf26

- `src/fs/check.c`, tool in `tools/fsck.udf26.c`, manual page
  `fsck.udf26(8)`. Checks descriptors, directories, entries, bitmaps and
  counts, with a reader that goes on past damage; repairs through the same
  file system layer as `udf26fs`, in one commit. Write-once volumes (VAT)
  are only checked: a cut there leaves the last VAT valid.
- **After a cut.** The volume is marked open on the medium before any
  metadata is written (`udf_vol_write_lvid`), so a cut is never unnoticed.
  What a cut can leave: names whose entry was not written (removed), an older
  entry in its place (told apart by the unique ID), entries whose directory
  was not written (`/lost+found`), bitmaps and counts behind. A write unit cut
  short reads as a medium error until it is written again whole: repairing
  writes around it, with zeros for what cannot be read.
- `--scan`: reads every block in use once, without retries; what fails is set
  aside like a failed write and the files it touches are moved. Free space is
  not read: a quick-formatted disc was never written there, and the drive
  fails on it for that reason alone.
- `--list`: recorded zones, space lost, files with blocks in them.
- An entry the medium cannot read is kept, with its space, unless
  `--drop-unreadable` is given: another drive may read it.
- Installed as `/sbin/fsck.udf26` (and `fsck.udf` with `setup.sh
  --transparent`), found by `fsck` like `mount.udf26` by `mount`.

## Status

| Piece | State |
|-------|-------|
| Fault injection (images): read, write, silent corruption, radial scratch | done |
| Zones in the device layer: I/O refused without a drive command | done |
| Allocators step around zones; damaged blocks never freed | done |
| Non-Allocatable Space Stream written at commit, read at mount | done (the Linux kernel writes around it) |
| Verify after write (SYNCHRONIZE CACHE + READ with FUA), `-o noverify` | done |
| Failed write or verify: unit discarded, file contents moved (from RAM, or one read per block; zeros and a log line for what cannot be read), commit retried | done for file contents in the physical partition |
| Moving file entries and allocation extent descriptors (UDF 2.01), the metadata partition (2.50+), the space bitmap | not yet: the unit is kept and the write retried |
| Sparable partitions (CD-RW/DVD-RW as Windows and mkudffs format them): relocated packets followed for reading and writing; a failed write moves the 32-block packet to a free spare packet (a failing spare is marked defective and the packet moved again), every copy of the sparing table rewritten at the commit; damaged zones only when the spare packets run out | done: `tests/vm/t06_sparable.sh` (mkudffs 2.01; mkudf26 `--sparable` 2.01, 2.50, 2.60, including a failure inside the metadata partition) |
| Failure classification by sense data (medium / refused / not ready) | done |
| Growing damaged runs, both directions, gap included; new data kept 8 units away | done (unit test; DVD+RW with a sticker) |
| DVD-RW full format (`udf-drive --format-full`), fully formatted discs left alone | implemented; not yet verified on a real disc |
| Write-once media (VAT) | not yet |
| Lower drive retries (mode page 01h), short timeouts | not yet |
| `fsck.udf26` (`--scan`, `--list`) | done: `unit.check` (damage on purpose, power cuts at every stage of writing, random damage) |

## Tests

- **Fault injection in the device layer** (images): a list of failing block
  ranges, for reads, writes or both, and a periodic pattern that mimics a
  radial scratch (a few blocks failing every turn over a band of turns).
  Most of F6 is tested this way without wasting discs.
- Unit tests: discard and relocation, rescue with zero fill, stream
  written and read back, the kernel and Windows `chkdsk` respecting the
  zones, wear spreading.
- Last: a real rewritable disc scratched on purpose (a radial line), in
  each drive.
