# Windows

The same core (`src/core`, `src/fs`, `src/io/bcache.c`, `src/crypt`) on
Windows, in this repository (`windows/` for what is Windows-only), packaged
and released apart.

## Stages

1. **Windows 7, 10, 11: `udf26fs` on WinFsp.** WinFsp is the FUSE of
   Windows; its kernel driver is signed by its author, so nothing of ours
   needs Microsoft's signature. Built on Linux with mingw-w64
   (`x86_64-w64-mingw32-gcc-posix`, `i686-...` for 32-bit), tested in
   Windows VMs over SSH.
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
   - `udf26top`: a named pipe instead of the abstract Unix socket.
   - `mkudf26`, `udf-drive`, `udf-inspect`: the same programs over the
     ported device layer.
2. **Native kernel driver** (later): Visual Studio Build Tools and the WDK
   in a Windows VM (command line). Test-signed in VMs; installing it on
   ordinary PCs needs an EV certificate and Microsoft's attestation
   signing (a decision to take then).
3. **Windows XP, ME, 98, 95** (the Windows "backports"): WinFsp does not
   run on XP, so a native driver (WDK 7.1); 95/98/ME: a VxD on IFSMgr,
   with the Windows 98 DDK. VM templates exist for each.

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
