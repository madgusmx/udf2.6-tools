# Windows

The same core (`src/core`, `src/fs`, `src/io/bcache.c`, `src/crypt`) on
Windows, in this repository (`windows/` for what is Windows-only), packaged
and released apart.

## Stages

| Windows | Driver |
|---|---|
| 7 / 10 / 11, 64-bit | `udf26fs` on WinFsp, bundled and installed silently |
| 7 / 10, 32-bit | native NT file system driver, unsigned (the user accepts the warning) |
| XP (32-bit) | the same native NT driver, ported back |
| 95 / 98 / ME | a VxD on IFSMgr, over the same core |

1. **64-bit Windows 7, 10, 11: `udf26fs` on WinFsp.** WinFsp is the FUSE of
   Windows; its kernel driver is signed by its author, so nothing of ours
   needs Microsoft's signature (64-bit Windows refuses unsigned drivers).
   The speed is that of the drive, not of the extra kernel-to-user step.
   Built on Linux with mingw-w64 (`x86_64-w64-mingw32-gcc-posix`), tested
   in Windows VMs over SSH.
   - Front end: WinFsp's native API (`FSP_FILE_SYSTEM_INTERFACE`: handles,
     Windows names, security descriptors, drive letters), over the
     inode-based `udf_fs_*` API. WinFsp's FUSE layer is path-based only
     (no `fuse_lowlevel.h`) and keeps POSIX semantics Windows programs do
     not expect.
   - Device layer: optical drives through SPTI
     (`IOCTL_SCSI_PASS_THROUGH_DIRECT` on `\\.\CdRomN`) instead of SG_IO;
     Windows' own UDF driver (`udfs.sys`) mounts the disc read-only by
     itself: lock and dismount the volume (`FSCTL_LOCK_VOLUME`,
     `FSCTL_DISMOUNT_VOLUME`) before writing; images and disks with
     `CreateFile`/`ReadFile`/`WriteFile`.
   - A small POSIX shim: `pread`/`pwrite`, `fsync`, `statvfs`, time.
   - `udf26top`: a named pipe (`\\.\pipe\udf26fs.PID`) instead of the
     abstract Unix socket; the account that mounted and administrators may
     look. Done; the screen needs the console of Windows 10 or later.
   - `mkudf26`, `udf-drive`, `udf-inspect`: the same programs over the
     ported device layer (these also serve 32-bit Windows and XP).
2. **32-bit Windows 7 and 10: a native NT file system driver**, the base
   for going back in time: XP shares its kernel model. Built on Linux with
   mingw-w64, like everything else: its `ddk` headers and import libraries
   are enough (a driver built that way loads and unloads on Windows XP SP3;
   sections must be aligned to 4096, files to 512, or XP refuses it).
   Not signed: 32-bit Windows warns and the user accepts. On 64-bit
   Windows only if a user asks for it (test mode, Secure Boot off).
   First stage done, in `windows/nt/` (`scripts/build-nt.sh`): it mounts and
   reads every volume the Linux module does, over the same portable core;
   programs run from it; discs can be swapped; XP formats and remounts.
   Tested under Driver Verifier with `tests/vm/ntread.c` (buffered,
   unbuffered, mapped and overlapped reads at once).
   Second stage done: writing to disks (`windows/nt/write.c`). The volume is
   marked open before the first change and closed again a few seconds after
   the last one, at shutdown, and when it is locked or dismounted; one found
   open is mounted read-only. Tested with `tests/vm/ntwrite.c` (names, and
   random buffered, unbuffered and mapped writes from four threads) and
   `tests/vm/spacecheck.c` (on Linux: is the space as the files say?).
   On Windows 7, 32-bit, the same file works. A USB stick pulled out in the
   middle of a write harms neither Windows nor what was on it.
   Installer: `scripts/build-nt-installer.sh` (`windows/installer-nt.nsi`).
   Rewritable optical discs are written in whole packets by `pkt.c`, with
   the drive's own commands through the SCSI pass-through of Windows' CD-ROM
   driver, whatever bus the drive is on. Turning from reading to writing and
   back costs a drive about three seconds each time (ASUS DRW-24F1ST), so:
   batches as large as memory allows, every read a batch needs before its
   first write, and reads of the disc wait for the batch to end. Read-back
   verification forces the drive to the disc (FUA) only for what its buffer
   could still hold. 49 MB in 574 files: 55 s to 75 s to a DVD+RW at 6x,
   23 s to a BD-RE at 2x, verified. A `--trace` build lists where its threads
   wait (`scripts/nt-stacks.sh`).
   Still to do: quick-formatted DVD-RW (written in order past their end),
   write-once discs, drives on IDE and SATA (only USB tested).
3. **Windows XP**: the same native driver. `mkudf26`, `udf-drive`,
   `udf-inspect` and `udf26top` (32-bit) already run there, encryption
   included (AES from the CryptoAPI where there is no CNG);
   `scripts/check-win-imports.py` tells what a program needs that an old
   system lacks. Test VM with SSH in one command: `tools/vm/xp/xp-new.sh`.
4. **Windows 95, 98, ME**: not NT; a VxD on IFSMgr over the same core, see
   [below](#windows-95-98-me).

## Windows 95, 98, ME

`udf26.vxd` (`windows/9x/`, 55 KB) is a file system driver for IFSMgr, like
Windows' own VFAT and CDFS: 32-bit and MS-DOS programs, long names and 8.3
aliases. Built on Linux by `scripts/build-9x.sh` with Open Watcom 2;
`scripts/build-9x-installer.sh` makes the installer.

- `dev.c`: transfers through the I/O supervisor (IOS) and the cache. It
  registers as a file system (`DRP_FSD`); as a type-specific driver it made
  Windows 95 fail at boot now and then. While mounting, and on fixed disks,
  volume tracking is bypassed, or it calls VFAT for a volume that is not its.
- `vol.c`, `node.c`, `name.c`, `fs.c`, `write.c`: volumes, directories,
  names, the entry points of IFSMgr, writing.
- `pkt.c`: rewritable optical discs (DVD+RW, DVD-RW, DVD-RAM, BD-RE, CD-RW in
  fixed packets), written in whole packets, recorded, read back from the disc
  and compared. Windows 9x's CD-ROM drivers do not write: the commands go to
  the drive as SCSI requests through IOS, as Windows' own ASPI layer sends
  them. The tray is locked while the volume is open; the volume tracker, that
  takes a drive busy writing for one with another disc, is told it is the same
  and the disc is looked at before the next command. The speed is the slowest
  the drive offers, at most 4x on DVD and BD; `Speed` (a DWORD) in
  `HKLM\System\CurrentControlSet\Services\udf26\Parameters`: the
  fastest offered up to that many x.
- Written data goes to the disk within seconds and the volume is closed
  after three seconds without writes, when a program ends (98 and later) and
  when Windows shuts down. The second is for the many copies of Windows 98
  that hang at the end of a shutdown, before telling the drivers: our test VM
  is one. A volume found open opens read-only.

Tested in VMs with Windows 98 SE and 95 OSR2, on disk and CD images:
`tests/vm/t21_w9x.sh` (reads a tree, writes another, fills the disk, checks
all of it on Linux; UDF 2.60, 2.50 and 2.01, blocks of 2048, 4096 and 512
bytes), `tests/vm/t22_w9x_discs.sh` (discs changed while in use, CDFS among
them) and `tests/vm/t23_w9x_shutdown.sh` (Windows shut down right after
writing). Real discs, with `tests/vm/t24_w9x_optical.sh` (the host's drive on
an emulated SCSI controller of the VM), every file compared on Linux: DVD+RW in
an ASUS DRW-24F1ST with Windows 98 and 95, BD-RE in a Panasonic UJ260 with
Windows 98. 20 MB to a BD-RE at 2x: 10 s, verified. A DVD-RW formatted quickly
is handled but not tested yet: the drive that had one answers a command of
Windows with nothing, and that stops the emulated controller. Installed by `setup.exe` from a disc, with a restart. After any
program called "setup", Windows 98 looks for system files older than its own
and may list some: none is of this installer, that only adds `udf26.vxd`.
Not tried: Windows ME, real machines.

Limits:

- Optical discs are not formatted from here: they come formatted from another
  system. Write-once ones are read only.
- Files up to 4 GB less one byte.
- A disk in "MS-DOS compatibility mode" (no protected-mode driver for its
  controller) goes through MS-DOS, that refuses partitions without a FAT boot
  sector: the test images carry a false one. Disks with a Windows driver do
  not go that way, but that has not been tried either.

## WinFsp is bundled

WinFsp is GPLv3 with an exception for free software that allows linking
with its DLL and redistributing its unmodified installer, provided the
software is free (ours is GPL-3), shows "WinFsp - Windows File System
Proxy, Copyright (C) Bill Zissimopoulos" with a link to
https://github.com/winfsp/winfsp in its user interface and user-facing
documentation, and is not distributed with proprietary software. Our
installer carries the official WinFsp MSI and installs it silently (left
alone when the same or a newer version is there); its driver is signed by
its author, so Windows 10/11 install it without warnings (Windows 7 needs
the SHA-2 updates KB4474419 and KB4490628).

Download: https://www.cdrecord.net/downloads/udf26-latest-x64.exe (and
`.sha256`). The installer (`windows/installer.nsi`, NSIS) is built on Linux:

```
WINFSP_MSI=winfsp-2.2.26323.msi scripts/build-win-installer.sh   # build/udf26-VERSION-x64.exe
```

`/S` installs silently, `/D=C:\dir` (last, unquoted) elsewhere; exit code 2
means it could not, 3010 that Windows must restart. It is not signed:
SmartScreen warns about a program downloaded from the Internet. While
something is mounted with `udf26fs` it changes nothing. Uninstalling leaves
WinFsp in place.

## Test machines

- Windows 11 Enterprise evaluation: a linked clone of the template starts
  its own 90 days (VM 108; `tools/vm/win-virtio-setup.sh VMID` installs
  VirtIO, the QEMU guest agent and OpenSSH with our key).
- Windows 7: from an existing VirtualBox machine, converted keeping its
  SMBIOS UUID, MAC address and disk controller so it stays activated.

## Done so far

- A FUSE3 file system built on Linux with mingw-w64 against WinFsp 2.2,
  mounted as `X:` in Windows 11 and read by Windows (December 2026).
  WinFsp answers "Incorrect function" for an operation the file system
  leaves out (`open`), where libfuse assumes success.
- `udf26fs.exe` writes to a real drive (Slimtype ES1 over USB, DVD-RW,
  Windows 11, December 2026): 64 MiB copied, committed and verified in
  44 s (19 s writing), 21 s with `-o verify=onerror`; the hash matches
  after a remount, and files written on Linux read the same. Directory
  listings load inodes not yet in RAM (sizes showed as 0 before). The
  unmount reports how long each step took.
- BD-RE on a Panasonic UJ260 (USB), Windows 11: formatted, 1 GiB and 300
  small files written at 9 MB/s and verified (290 s in all), read back equal
  after a remount, and read by Windows itself.
- Disks (a virtual one): formatted as a partition and whole, mounted by
  Windows as UDF; `C:`, the system's disk and volumes in use refused.
- The installer, on Windows 11: install, over itself, use from the PATH,
  uninstall (PATH back as it was), refusal while mounted, and WinFsp brought
  to a machine without it. Not tried yet on Windows 7 and 10.
