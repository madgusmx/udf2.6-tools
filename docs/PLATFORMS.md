# Platforms

| Platform | State |
|----------|-------|
| Linux (FUSE: udf26fs, tools) | done; Debian packages (Debian 3.1 to 13); SuSE 8.0 and later from the source |
| Linux kernel module (udf26) | Linux 2.6.4 to 7.4 ([KERNELS.md](KERNELS.md)), and a module of its own for 2.4 (`kernel/linux24/`, 2.4.18 to 2.4.21); 2.2 planned |
| Windows | done ([WINDOWS.md](WINDOWS.md)): WinFsp on 64-bit, own drivers on 32-bit XP to 10 and on 95/98 |
| Android | to study |

## Android (to study)

Optical drives on Android phones and tablets are USB devices. Without root
there is no block device or SCSI generic node: an app reaches the drive
only through the USB host API (UsbManager, a bulk-only mass-storage
interface), so the driver's drive layer (MMC commands: READ/WRITE(10),
GET CONFIGURATION, READ TRACK INFORMATION, SYNCHRONIZE CACHE...) would send
its command blocks over bulk transfers itself (CBW/CSW), in userspace.
To study: the USB host API's limits (permissions, transfer sizes,
timeouts), power from the phone for a slim drive, and how the UDF engine
and the encryption (portable C) build for Android (NDK); a file manager
integration (Storage Access Framework / DocumentsProvider) instead of a
mount.

### ISO 9660 (read-only)

An Android app cannot mount a disc: over USB host it reads everything
itself, so without ISO 9660 most existing CDs and DVDs (plain ISO 9660, or
UDF/ISO bridge discs) would not open. Plan: read ISO 9660 with Joliet (long
Windows names) and Rock Ridge (Unix names, permissions, links), and pick
UDF on bridge discs. Writing ISO 9660 is not planned: it is mastered in one
pass, and UDF covers writing.
