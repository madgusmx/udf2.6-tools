# Platforms

| Platform | State |
|----------|-------|
| Linux (FUSE: udf26fs, tools) | done; Debian packages (Debian 12 and 13) |
| Linux kernel module (udf26) | Linux 6.12 and later; 6.1 (Debian 12) to port; 2.6/2.4 backports planned |
| Windows | next: a driver with the same LUKS2-compatible encryption |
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
