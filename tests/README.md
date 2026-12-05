# Tests

Every battery is automated and every run leaves a timestamped log in `tests/results/`
(logs are local and not committed).

## Choosing what to run: `tests/run.sh`

All tests are in one catalog in `tests/run.sh`, each with groups (what it covers, where it
runs, how long it takes). Select a test, a group, or combinations:

```bash
tests/run.sh --list                # every test, where it runs, its groups
tests/run.sh --groups              # every group and its tests
tests/run.sh unit.fs               # one test
tests/run.sh windows               # a group
tests/run.sh windows,udf260        # comma = all conditions (Windows tests for UDF 2.60)
tests/run.sh vm -slow              # minus = exclude (VM tests except the 7 GB one)
tests/run.sh 'vm.t03.*' unit.fs    # globs, several selectors = union
tests/run.sh -n udf260             # only show what would run
make test-run T="driver,udf250"    # the same through make
```

Groups: `unit vm windows host` (where), `fast slow big` (cost), `engine cache space volume fs
driver mkfs formatter kernel interop rsync metadata-growth` (what), `udf201 udf250 udf260`
(revision). `make test-unit` = `tests/run.sh unit`, `make test-vm` = `tests/run.sh vm -slow`.
New tests are added as one line in the catalog.

| Command | Where | What |
|---|---|---|
| `make test-unit` | host | Unit tests (`tests/unit/test_bcache.c`, `test_space.c`, `test_fs.c`), built three ways: plain `-O2` (real timing), AddressSanitizer + UBSan (memory errors, leaks, undefined behaviour), ThreadSanitizer (data races). Uses image files under `build/test-work/` only; nothing is mounted. |
| `make test-vm` | test VM | Filesystem tests in `tests/vm/t*.sh`: format with `mkudf26`, mount with `udf26fs`, rsync real trees (up to all of `/usr`, 7 GB), unmount, remount, compare contents and metadata, and cross-check with `udfinfo` and the Linux kernel's UDF driver. |
| `tests/run-windows.sh` | host + both VMs | Interoperability: Windows `chkdsk` on volumes we wrote and on `mkudf26` volumes (2.50, 2.60), Windows writes a test tree into them, then `udfinfo`, our volume layer and the Linux kernel must all read it intact; and volumes written by `udf26fs` (with a metadata partition that had to grow) checked by Windows. |
| `make check` | host | Build + `test-unit`. |
| `make check-all` | both | `check` + `test-vm`. |

Run only some cases: `tests/run-windows.sh ours2.60` (cases: `roundtrip mk2.50 mk2.60
ours2.50 ours2.60`, shorthands `mk` and `ours`, `--list`), `tests/run-in-vm.sh
tests/vm/t03_udf26fs_rsync.sh man260` (cases: `man201 man250-512 man260 usr260`), and for unit
tests `tests/run-unit.sh asan -- basic random`.

The driver is always **built on the host**. Anything that mounts a filesystem runs in a
**disposable VM**, because a corrupted UDF volume can hang or crash the kernel that reads it.
Set the VM with `UDF_VM=user@host` (required for the `vm` tests).

## Reference images

`tests/run-crosscheck.sh` (part of `make test-unit`) compares what our volume layer reads with
`udfinfo`, field by field, on images made by `mkudffs` and on the reference images in
`tests/fixtures/images/`. The images themselves (1 GiB each) are not committed; their
`.expect`, `.reject` and `.sha` companions are. Regenerate them with
`tools/vm/win-make-refs.sh VMID User@WINDOWS_IP` (Windows test VM, see `tools/vm/`).

| Image | Origin | Notes |
|---|---|---|
| `win250-empty` | Windows 11 `format /fs:UDF /r:2.50` | 512-byte blocks, metadata partition |
| `win250-populated` | same, plus a test tree written by Windows | 316 files, 8 dirs, Unicode names; `.sha` = SHA-256 of every file |
| `win260-format-failed` | Windows 11 `format /fs:UDF /r:2.60` on a fixed disk | Windows reports "Format failed." and leaves the metadata bitmap unwritten; must be rejected |

## Unit tests (write engine)

| Test | Proves |
|---|---|
| `dev_layer` | bounds checks, read-only devices, persistence |
| `basic_roundtrip` | writes are visible at once, reach the medium only on commit |
| `partial_writes` | sub-block writes keep the old contents; new blocks are zero-filled without reads |
| `commit_order` | data first, barrier, metadata classes, barrier, integrity descriptor; sorted and merged |
| `alignment` | with a 16-block write unit every write is aligned and padding preserves the medium |
| `nonblocking` | during a 4 MiB/s commit, writes (including to blocks being committed) never wait; each epoch writes the versions frozen at its start |
| `triggers` | commits start on their own after idle time, maximum age, or dirty volume |
| `spill` | data beyond the RAM limit spills to the staging file and comes back intact |
| `throttle` | with staging full, writers wait (never fail) until the medium drains it |
| `write_errors` | a failing medium keeps data in RAM, holds back metadata, does not hammer the drive, and recovers on its own |
| `snapshot_callback` | metadata serialized at freeze time is what gets committed |
| `destroy_commits` | unmount commits everything |
| `stress` | 4 writer/reader threads + random syncs on a slow medium; final medium state is exact |

## Unit tests (space management, `src/core/space.c`)

Checked by remounting and, independently, with `udfinfo`.

| Test | Proves |
|---|---|
| `alloc_basic` | contiguous allocation, no overlaps, double free and out-of-range free rejected, clean `ENOSPC` |
| `reuse_after_commit` | freed blocks are not handed out again until the commit that frees them is on the medium |
| `persist` | scattered allocations and partial frees survive unmount; `udfinfo` agrees; volume closed |
| `no_change_no_write` | a read-write mount that changes nothing leaves the image byte-identical |
| `crash_open_lvid` | the integrity descriptor is open on the medium while changes are pending; a copy taken then mounts read-only (and stays untouched) unless forced; a forced mount closes it |
| `unique_id` | unique IDs skip the reserved values 0-15 and persist |
| `metadata_space` | Windows UDF 2.50 image: metadata allocations go to the metadata bitmap (stored inside its file entry) and persist |
| `win_roundtrip` | rewrites the populated Windows image through our code and keeps it for the Windows check below |

Run a subset: `build/tests/test_bcache-plain build/test-work stress triggers`.

## Unit tests (file system layer, `src/fs/`)

`tests/unit/test_fs.c` works through `udf_fs.h` on images formatted for UDF 2.01 (2048),
2.50 (512, metadata partition starting at 32 blocks), 2.60 (2048, duplicate metadata) and
2.60 (4096). After every unmount `udfinfo` must report the volume closed with the free
count `statfs` gave, and a fresh mount must read everything back.

| Test | Checks |
|---|---|
| `basic` | files of 0 bytes to 5 MiB (embedded, one block, unaligned, many blocks), nested directories, Unicode names, relative and absolute symlinks, owners, modes, link counts, entry types in readdir |
| `bigdir` | 3000 entries in one directory with a commit half way, then deleting every other one |
| `fragment` | two files written block by block in turns (hundreds of extents, Allocation Extent Descriptors), then truncated |
| `holes` | sparse files, extending truncates, partial overwrite of a hole, truncation inside a block zeroes the rest |
| `namespace` | rename across directories with link counts, NOREPLACE, no move into its own subtree, hard links, unlink of an open file across a commit, rmdir, no space leak |
| `full` | writes until ENOSPC; nothing is corrupted and deleting returns all space |
| `random` | 3000 random writes, truncates, deletes, commits and remounts checked against a model in RAM |
| `foreign` | volumes from `mkudffs` and Windows (2.50): read, extended, checked |

## Driver in the test VM (`tests/vm/t03_udf26fs_rsync.sh`)

For UDF 2.01, 2.50 (512-byte blocks) and 2.60, `/usr/share/man` (about 10000 files); for 2.60,
all of `/usr` (7 GB, 370000 entries). `rsync -rlptgoH` into `udf26fs`, unmount (`udfinfo`: closed),
then compare contents, metadata (type, mode, owner, size, mtime, symlink target) and hard-link
groups as seen by `udf26fs` read-only and by the kernel. Then the same deletions, renames,
directory moves, appends, truncations and new hard links on `udf26fs` and on a reference copy,
compared through the kernel. The mount point is verified to be `fuse.udf26` (a failed mount
must not "pass" by writing into the bare directory); kernel log and driver log must stay clean.

## Formatter (`tests/run-mkfs.sh`, part of `make test-unit`)

31 cases: UDF 2.01/2.50/2.60 at 512/1024/2048/4096-byte blocks, the minimum size,
4 GiB at 512-byte blocks, duplicate metadata mirror, custom metadata size, a bitmap
too large to embed, the size of a 25 GB BD-RE; plus refused options. Every volume must be
accepted by `udfinfo` with the expected revision, size, label, counts and free space, read
identically by our volume layer, accepted read-write, and not written by a read-write open
without changes.

`tests/vm/t02_mkudf26_kernel.sh` (test VM, `tests/run-in-vm.sh`): the Linux kernel mounts every
revision and block size with the expected free space; on 2.01 it writes 8000 files, which
remount intact and read identically through `udfinfo` and our volume layer.

## Windows check of images we wrote

`tools/vm/win-check-image.sh VMID User@WINDOWS_IP DISK IMAGE [SHAFILE]` copies an image onto a
spare disk of the Windows VM, runs `chkdsk` and compares every file hash.

- `build/test-work/space-win250-roundtrip.img` (from `win_roundtrip`) with `win250-populated.sha`:
  chkdsk finds no problems, all 315 hashes match.
- Negative control: the same image with 5000 data + 30 metadata blocks allocated and left unreferenced.
  Windows reads the free counts we wrote for both partitions and reports exactly that difference
  ("Correcting partition free space ... to 2067119 / 1689").
