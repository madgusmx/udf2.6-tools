# udf26fs — UDF 2.01 / 2.50 / 2.60 read-write for Linux (FUSE)

[![License](https://img.shields.io/badge/License-GPL%203.0-blue.svg)](LICENSE)
[![Kernel module](https://img.shields.io/badge/kernel%20module-GPL%202.0--or--later-blue.svg)](kernel/COPYING)
[![Donate](https://img.shields.io/badge/Donate-PayPal-00457C.svg?logo=paypal)](https://www.paypal.com/donate/?hosted_button_id=2X4CGCHJP4EWS)

The Linux kernel reads every UDF revision but writes only up to UDF 2.01.

UDF 2.50 and 2.60 volumes (the ones Windows formats on disks and USB sticks,
and the format of Blu-ray data discs) mount read-only. This project provides:

| Program | What it does |
|---------|--------------|
| `udf26fs` | FUSE driver: mounts UDF 2.01, 2.50 and 2.60 read-write, including volumes with a metadata partition (with or without a duplicate) |
| `mkudf26` | Formatter for UDF 2.01, 2.50 and 2.60 (volumes Windows `chkdsk` accepts) |
| `fsck.udf26` | Checks a volume and repairs it: after a power cut, or a medium taken out while it was written |
| `udf-inspect` | Prints a volume's structure and space counts (debugging, tests) |
| `udf-drive` | Shows what the driver learns from an optical drive (medium, formatting, write unit) |
| `udf26.ko` | Linux kernel module (experimental): `mount -t udf26`, reads every volume above, writes disks, images and every rewritable disc (DVD-RW and CD-RW through its own packet layer) |
| `udf26-unlock` | Mounts an encrypted medium (LUKS2) with the kernel module |
| `udf26-tools` | Without the module or FUSE (and on Windows, MS-DOS and Android as `udf26-tools.exe`, `UDF26.EXE` and the app): lists, copies to and from, makes directories, renames, deletes and formats, every session of a write-once disc read and one more added; for scripts, and where there is no driver ([below](#without-the-module-or-fuse-udf26-tools)) |
| `udf26top` | Watches the drivers live, as `btop` does: speed, buffers, commands, errors, what is left to write and its ETA, and their messages |

The names are chosen so they never collide with `mkudffs`/udftools or with
other UDF drivers.

## Downloads

| System | Binaries |
|--------|----------|
| Windows 11, 10 and 7 (with [two updates](#windows-7-64-bit)), 64-bit | on the full ISO, for [donors](#donations): a donation of 5 to 15 USD; not signed, Windows warns |
| Windows XP SP3 and 7, 32-bit | [udf26-latest-x86.exe](https://www.cdrecord.net/downloads/udf26-latest-x86.exe) ([SHA-256](https://www.cdrecord.net/downloads/udf26-latest-x86.exe.sha256)): a native driver, new; disks, USB sticks and rewritable DVD and BD read and write, write-once discs read only; not signed |
| Windows 98 and 95 | [udf26-latest-9x.exe](https://www.cdrecord.net/downloads/udf26-latest-9x.exe) ([SHA-256](https://www.cdrecord.net/downloads/udf26-latest-9x.exe.sha256)): a driver of their own, new; disks read and write; optical discs read only until version 0.5.23, that writes the rewritable ones |
| Debian 13 to 9, and 8 to 4 from version 0.5.23 | the signed apt repository, below |
| **The free disc** (vintage) | [udf26-latest-vintage.iso](https://www.cdrecord.net/downloads/udf26-latest-vintage.iso) ([SHA-256](https://www.cdrecord.net/downloads/udf26-latest-vintage.iso.sha256)), 7 MB: Windows XP, 7 and 10 32-bit, 98 and 95, the Debian package and the source |
| **All of them on one disc** | the full ISO, 12 MB: the free disc plus 64-bit Windows, for [donors](#donations) |

On either ISO, `setup.exe` picks the installer for the Windows it runs on, and
`sudo sh install.sh` installs the package on Debian 9 or later (4 to 8 from
version 0.5.23) and its relatives. Burn it, or copy it to a stick, and keep it with your DVD or BD
drive. **Makers and sellers of drives are welcome to ship it with them**: free
of charge, as it is, with the source it already carries (GPL-3.0).

More on each system: [cdrecord.net, Setup](https://www.cdrecord.net/cms/setup-en/).
The 64-bit Windows programs run on [WinFsp](https://github.com/winfsp/winfsp)
(WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos),
which the installer carries.

### Android: udf26: CD, DVD & Blu-ray

<img src="docs/images/udf26-android.png" width="96" height="96" align="left" alt="udf26 for Android">

**udf26: CD, DVD & Blu-ray** brings these discs to Android phones and tablets:
a drive on USB OTG, or one on the network through the udf26d server (a
computer or a Raspberry Pi). It reads UDF up to 2.60 and ISO 9660, writes
rewritable discs, formats them (encrypted too) and shares them with VLC and
other apps. Free, ad-free, in 25 languages; its closed test on Google Play is
open: [testers wanted](https://www.cdrecord.net/cms/probadores-android-en/).
The app is developed separately from this repository; its manual is at
[cdrecord.net](https://www.cdrecord.net/cms/manuales-udf26-en/).

<br clear="left">

## Install

Debian 13 (trixie), 64-bit:

```bash
sudo sh -c 'wget -qO /usr/share/keyrings/cdrecord-net-archive-keyring.gpg http://debian.cdrecord.net/cdrecord-net-archive-keyring.gpg && printf "Types: deb\nURIs: http://debian.cdrecord.net/\nSuites: trixie\nComponents: main\nSigned-By: /usr/share/keyrings/cdrecord-net-archive-keyring.gpg\n" > /etc/apt/sources.list.d/cdrecord-net.sources && apt-get update && apt-get install -y udf26'
```

Debian 12 (bookworm), 64-bit or 32-bit (i386); for Debian 11, 10 or 9,
write `bullseye`, `buster` or `stretch` for `bookworm`:

```bash
sudo sh -c 'wget -qO /usr/share/keyrings/cdrecord-net-archive-keyring.gpg http://debian.cdrecord.net/cdrecord-net-archive-keyring.gpg && printf "Types: deb\nURIs: http://debian.cdrecord.net/\nSuites: bookworm\nComponents: main\nSigned-By: /usr/share/keyrings/cdrecord-net-archive-keyring.gpg\n" > /etc/apt/sources.list.d/cdrecord-net.sources && apt-get update && apt-get install -y udf26'
```

The package builds the programs and, with DKMS, the kernel module for the
running kernel. It needs that kernel's headers:

```bash
sudo apt-get install linux-headers-$(uname -r)
```

Later versions come with `apt upgrade`.

#### Older systems, from the ISO

Mount the ISO and run its `install.sh` as root. It finds out which system it
is on and installs what that system needs, with no network.

**Debian 8 to 3.1** (from version 0.5.23)

- `install.sh` installs the package from the ISO.
- It adds the repository in the format their apt knows.

**SuSE 8.0 to 9.3, openSUSE 10** (from version 0.5.23)

- `install.sh` builds the programs and the module.
- It uses the `gcc`, `make` and `kernel-source` of the system's own discs
  (on 8.0 also `gcc30`).

**SuSE 7.0, 6.4, 6.1 and 5.3** (from version 0.5.29; Linux 2.2 and 2.0)

- `install.sh` installs two RPMs, made with each system's own `rpm`, without
  compiling anything:
  - `k_retro24`: a Linux 2.4.37 for that system;
  - `udf26-k24`: the module and the programs for it.
- It adds a `linux24` entry to LILO, booted by default. The old kernel stays
  in the menu.
- Boot `linux24`, then:

```bash
mount.udf26 /dev/sr0 /mnt    # mounts a disc read-write
udf26-test /dev/sr0          # checks a real disc
```

#### FUSE 2 on Linux 2.4.18 to 2.6.13 (next version)

- Where the kernel has no FUSE (Debian 3.1, SuSE 8.0 to 9.3, `k_retro24`),
  `install.sh` installs the module of FUSE 2.5.3: the one on the ISO for that
  kernel, or built there from its source.
- With it, `udf26fs` writes every disc there, write-once ones included.
- Unmount with `umount.udf26`: FUSE 2's `fusermount -u` returns before
  `udf26fs` has written everything, and `umount.udf26` waits for it.

#### `k_retro24` on SuSE 7.3 to 8.2

SuSE 7.3 to 8.2 can also have `k_retro24`, with its own FUSE and module
(GRUB on 8.2, LILO on the others). On SuSE 7.3 this is the way to FUSE.
On SuSE 8.1 and 8.2 `install.sh` installs it by itself, as the default boot
entry: the USB storage driver of their own kernels loses a writer after an
error. What it installs for their own kernel stays.

```bash
sh install.sh --k24
```

Wherever `install.sh` installs `k_retro24` (also on SuSE 7.0 to 5.3):

- it becomes the default boot entry;
- the system's own kernel stays in the menu;
- `--kernel-no-default` keeps the system's kernel as the default. Run again
  with it, it gives that default back.

> **Note:** with `k_retro24`, plug a USB drive into a USB 2 port. On a USB 1.1
> port (UHCI), in our tests, `udf26fs` read one session wrong, with no error,
> and everything was 5 to 10 times slower; on USB 2 every test passed.

#### Anything else

Build from source (see [Building](#building)).

### Distributions

| System | Kernel | 64-bit | 32-bit | udf26fs | Module | Real discs | Status |
|--------------|--------|:------:|:------:|:-------:|:------:|:----------:|--------|
| Debian 13 trixie | 6.12 | ✅ | ➖ | ✅ | ✅ | ✅ | ready, tested |
| Debian 12 bookworm | 6.1 | ✅ | ✅ | ✅ | ✅ | ✅ | ready, tested (VMs; DVD-RW and BD-RE, drives on USB) |
| Debian 11 bullseye | 5.10 | ✅ | ✅ | ✅ | ✅ | ✅ | ready, tested (VMs; DVD-RW and BD-RE, drives on USB) |
| Debian 10 buster | 4.19 | ✅ | ✅ | ✅ | ✅ | ✅ | ready, tested (VMs; DVD-RW and BD-RE, drives on USB) |
| Debian 9 stretch | 4.9 | ✅ | ✅ | ✅ | ✅ | ✅ | ready, tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.9; 32-bit: from version 0.5.22 |
| Debian 8 jessie | 3.16 | ✅ | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.9 |
| Debian 7 wheezy | 3.2 | ✅ | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.9 |
| Debian 6 squeeze | 2.6.32 | ✅ | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.8 |
| Debian 5 lenny | 2.6.26 | ✅ | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.7 |
| Debian 4 etch | 2.6.18 | ✅ | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.5 |
| Debian 3.1 sarge | 2.6.8 | ➖ | ✅ | ➖ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); its libfuse (2.2) is too old: the module |
| openSUSE 10.3 | 2.6.22 | 🔜 | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.7; built by `install.sh` |
| openSUSE 10.2 | 2.6.18 | 🔜 | ✅ | ✅ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); with libfuse 2.6; built by `install.sh` |
| SuSE 9.3 | 2.6.11 | 🔜 | ✅ | ➖ | ✅ | ✅ | from version 0.5.23; tested (VMs; BD-RE, DVD-RW and CD-RW, drives on USB); its kernel has no FUSE: the module; built by `install.sh` |
| SuSE 9.1 | 2.6.4 | 🔜 | ✅ | ➖ | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW and BD-RE, drives on USB); its kernel has no FUSE: the module; built by `install.sh` |
| SuSE 9.0 | 2.4.21 | ➖ | ✅ | 🔜 | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW, DVD+RW and BD-RE; with the next version also DVD+R and CD-R; drives on USB); a module of its own for Linux 2.4; FUSE 2 from the next version; built by `install.sh` |
| SuSE 8.2 | 2.4.20 | ➖ | ✅ | 🔜 | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD+RW and BD-RE; with the next version also DVD+R; drives on USB); the module for Linux 2.4; FUSE 2 from the next version; built by `install.sh` |
| SuSE 8.1 | 2.4.19 | ➖ | ✅ | 🔜 | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW; with the next version also BD-R and DVD+R; drives on USB); the module for Linux 2.4; FUSE 2 from the next version; built by `install.sh` |
| SuSE 8.0 | 2.4.18 | ➖ | ✅ | 🔜 | ✅ | ✅ | from version 0.5.23; tested (VMs; DVD-RW; with the next version also BD-R, DVD+R and CD-R; drives on USB); the module for Linux 2.4; FUSE 2 from the next version; built by `install.sh`, with its package `gcc30` |
| SuSE 7.3 | 2.4.10 | ➖ | ✅ | 🔜 | ✅ | ✅ | after version 0.5.23; tested (VMs; DVD-RW and CD-RW; with the next version also DVD-R, DVD+R and CD-R; drives on USB); the module for Linux 2.4; FUSE 2 with `k_retro24` from the next version; built by `install.sh`, with its package `gcc30` |
| SuSE 7.2 and 7.1 | 2.4 | ➖ | 🔜 | ➖ | 🔜 | 🔜 | next |
| SuSE 7.0 | 2.2 (2.4 from the ISO) | ➖ | ✅ | ➖ | ✅ | ✅ | from version 0.5.29; tested (VMs; BD-RE, BD-R, DVD-RW, DVD+RW, DVD-RAM, CD-RW and the write-once DVD and CD, drives on USB 2); Linux 2.4.37 (`k_retro24`) and the module as RPMs from `install.sh` |
| SuSE 6.4 and 6.1 | 2.2 (2.4 from the ISO) | ➖ | ✅ | ➖ | ✅ | ✅ | from version 0.5.29; tested (VMs; DVD-RW, DVD+RW, DVD-RAM, CD-RW and the write-once BD, DVD and CD, drives on USB 2); as SuSE 7.0 |
| SuSE 5.3 | 2.0 (2.4 from the ISO) | ➖ | ✅ | ➖ | ✅ | ✅ | from version 0.5.29; tested as SuSE 6.4 (also the write-once BD, DVD and CD); with its own Linux 2.0: 🔜 |
| Kali rolling | 7.2 | ✅ | ➖ | ✅ | ✅ | ✅ | ready, tested |
| Debian 13 on ARM, 64-bit (as a Raspberry Pi) | 6.12 | ✅ | ➖ | ✅ | ✅ | 🔜 | tested on images and the package installed, on an emulated machine with 512 MB, with memory pages of 4 KB and of 16 KB (Raspberry Pi 5); Raspberry Pi OS and a real one: not tried yet |
| Windows 11 | | ✅ | ➖ | ✅ | ➖ | ✅ | works, tested with every kind of disc (on WinFsp; see [docs/WINDOWS.md](docs/WINDOWS.md)) |
| Windows 10 | | ✅ | ✅ | ✅ | ✅ | ✅ | tested with every kind of disc, real drives (VMs); 64-bit on WinFsp; 32-bit: the driver of 7 and XP, which writes write-once discs too from version 0.5.31 |
| Windows 7 | | ✅ | ✅ | ✅ | ✅ | ✅ | tested with every kind of disc, real drives (VMs); 64-bit (WinFsp) needs [two updates of Microsoft's](#windows-7-64-bit); 32-bit: own driver, write-once discs too from version 0.5.31 |
| Windows XP | | 🔜 | ✅ | ➖ | ✅ | ✅ | 32-bit, SP3: the same driver, tested on disks, USB, every rewritable kind and, from version 0.5.31, BD-R, DVD-R, DVD+R and CD-R (VM, drives on USB; IDE not tested yet) |
| Windows ME | | ➖ | ✅ | ➖ | ✅ | ✅ | the driver of 98 and 95, from version 0.5.25 (it hung writing large files before); tested on disks and on every rewritable and write-once kind of disc but BD (VM, real drive); write-once discs written from 0.5.31 (the drive there when ME starts, or the first session closed: `mkudf26 -w --w9x-compat`) |
| Windows 98 | | ➖ | ✅ | ➖ | ✅ | ✅ | own driver (a VxD), new: disks read and write; rewritable discs too, from version 0.5.23; write-once discs read, every session, from 0.5.25, and written from 0.5.31 (their first session closed: `mkudf26 -w --w9x-compat`); tested with DVD+RW, BD-RE, DVD+R, DVD-R and CD-R (98 SE, VM); see [docs/WINDOWS.md](docs/WINDOWS.md#windows-95-98-me) |
| Windows 95 | | ➖ | ✅ | ➖ | ✅ | ✅ | own driver (a VxD), new: disks read and write; rewritable discs too, from version 0.5.23; write-once discs read, every session, from 0.5.25, and written from 0.5.31; tested with DVD+RW, DVD+R, DVD-R and CD-R (95 OSR2, VM); see [docs/WINDOWS.md](docs/WINDOWS.md#windows-95-98-me) |
| MS-DOS (6.22, 7 of Windows 9x, FreeDOS) | | ➖ | ✅ | ➖ | ➖ | 🔜 | after version 0.5.26: `UDF26.EXE` (a 486 or newer, 8 MB, with `CWSDPMI.EXE`), the commands of `udf26-tools` and `UDF26 format`; tested in a VM on images (read, write, format; each checked by `fsck.udf26` on Linux) and on a CD in an emulated IDE drive (every block the same as on Linux); real drives (IDE, or SCSI through ASPI) not tried yet: see [udf26-tools](#without-the-module-or-fuse-udf26-tools) |
| Android 13 (Bliss OS, x86) | | ✅ | 🔨 | ➖ | ➖ | ✅ | the app ([manual](https://www.cdrecord.net/cms/manuales-udf26-en/)), without root: it speaks to the drive over USB itself; every rewritable kind (BD-RE, DVD-RW, DVD+RW, DVD-RAM, CD-RW) formatted (also encrypted), written, links, repaired, the DVD-RW closed at unmount, a worn disc's damaged zone set aside; each read back on Linux (VM, drives on USB); write-once discs (BD-R, also encrypted; DVD-R, DVD+R, CD-R) formatted or written in new sessions and closed, read back by the Linux kernel |
| Android 16 and 10 | | ✅ | 🔨 | ➖ | ➖ | ⬜ | the app on emulators (16: memory pages of 16 KB): images, Rock Ridge, encrypted images; no drive there |
| Android on ARM (phones, tablets) | | 🔨 | 🔨 | ➖ | ➖ | 🔜 | the same APK (arm64-v8a and armeabi-v7a); a real tablet next |

✅ tested · 🔨 builds, not run · 🔜 considered, not done yet · ⬜ not considered yet · ❌ not
supported · ➖ does not exist (Debian 13 has no 32-bit kernel, Windows 11 no
32-bit edition, Windows 95 to ME no 64-bit one). On Windows the module
column means its own driver, built on the same portable core; Android has neither
(the app carries the engine). "Tested on
images" means every test that needs no drive (the module, udf26fs,
mkudf26, the mount helper, the resilience tests, the unit tests) in
virtual machines; "real discs" means the optical tests with real drives.

#### Windows 7, 64-bit

WinFsp's driver is signed with SHA-256, which Windows 7 knows only with two
updates of Microsoft's: KB4490628 and then KB4474419 (restart after it).
Windows Update gave them to every Windows 7 that was kept up to date; for one
that was not, they are in the [Update Catalog](https://www.catalog.update.microsoft.com/Search.aspx?q=KB4474419).
Without them udf2.6-tools installs, and formats, checks and repairs; only
mounting does not work. Every release of WinFsp, also the old ones, needs
them. They are not on the ISO image: Microsoft's updates may not be handed on.

## Status (December 2026)

Working and tested on disks, USB sticks and image files:

- read-write mounting of 2.01, 2.50 and 2.60 volumes, block sizes 512–4096
- files (embedded in their entry or in extents, sparse files, files of any
  size with Allocation Extent Descriptors), directories of any size, hard
  links, symbolic links, FIFOs and sockets, permissions, owners, timestamps
- rename (including `RENAME_NOREPLACE`), unlink of open files, `fsync`
- the metadata partition grows on demand (as Windows does)
- volumes are marked open while changes are being written, and closed again
  on unmount or after about 2 seconds with nothing left to write; a volume left
  open by a crash or by unplugging during a write mounts read-only until
  `fsck.udf26 -y` repairs it (or `-o force`). Unmounting is still the safe way:
  it writes what is waiting in memory

Interoperability checked by the automated tests: volumes written by
`udf26fs` and `mkudf26` are read correctly by the Linux kernel and pass
Windows `chkdsk`; volumes written by Windows are read and extended correctly.

Rewritable optical discs (December 2026, tested on real drives):

- **BD-RE**: `mkudf26` formats it, `udf26fs` writes it in whole 64 KiB
  clusters; the Linux kernel reads the result. Most BD-RE come from the
  factory with spare areas (the drive's defect table): the drive then
  verifies every write itself, at half the speed, on top of the driver's
  own verification, which also sets damaged zones aside. `mkudf26` and
  `udf-drive --format` say so and remove them (a quick format 31h, which
  also gives the most space).
- **DVD-RW in restricted overwrite**, including a quick-formatted one
  (`dvd+rw-format -f`), which the drive lets you write only in order:
  `udf26fs` extends it as it fills, so no full format is needed. While the
  disc is open only `udf26fs` reads it; `udf26fs -o close` (or
  `udf-drive --close`) closes it at unmount so that every system reads it,
  and the next read-write mount reopens it in seconds.
- **DVD+RW** and **DVD-RAM**: written in place like a disk, no format step
  beyond `mkudf26`.

Optical I/O goes straight to the drive (SCSI commands through SG_IO):
writes in whole packets/clusters, reads ahead 256 KiB, and learns how much
each drive takes per command. `udf-drive /dev/srN` shows what the driver
sees in a drive.

Write-once volumes (VAT: BD-R, DVD-R, DVD+R, CD-R, a blank CD-RW; tested on
real discs):

- volumes with a Virtual Allocation Table are read and written: every
  change is appended after what is already recorded, and each commit ends
  with a new VAT, so each commit leaves a consistent volume; changed data
  of recorded files is copied (nothing recorded is ever rewritten)
- `mkudf26` formats a blank BD-R, DVD-R or DVD+R this way by itself (`--write-once`
  for an image); volumes made by `mkudffs --media-type=bdr` work too
- while its session is open only `udf26fs` reads the disc; `udf26fs -o close`
  (or `udf-drive --close`) closes the session at unmount, and the Linux
  kernel then reads it. The disc stays appendable: the next read-write
  mount starts a new session (on BD-R it costs nothing; on DVD-R each
  closed session costs a border, about 56 MB the first time, 12 MB after;
  on CD about 26 MB the first time)
- CDs are written in fixed packets of 32 blocks (64 KiB), as packet-writing
  software always did: the drive hides the 7 link blocks of each packet, so
  a CD holds about 575 MB this way. `udf-drive --blank` erases a CD-RW;
  `udf-drive --format` formats it in fixed packets (a full format, about
  20 minutes) so that it is written in place instead

Write speed: optical discs are written at the slowest speed the drive
offers for the disc, whatever it is (`-o improve` for one step faster).
Some drive firmware takes a disc for faster than it is and ruins it by
burning it too fast (a 2x DVD burned at 4x, a 6x one at 8x); when the drive
offers nothing within the limit, the disc is not written.

- `-o improve` (`mkudf26 --improve`, `udf-drive --improve N`): one step
  above the slowest speed offered; `improve=N`, N steps
- `-o speed=N` (`mkudf26 --speed N`): the fastest offered up to Nx
- `-o save_speed` (`mkudf26 --save-speed`): once the disc unmounts with no
  failed write and nothing read back wrong, discs with the same media ID
  (`udf-drive` shows it) are written at that speed by themselves, with no
  option; the speeds are kept in `~/.config/udf26/media-speeds` (and read
  from `/etc/udf26/media-speeds` for everyone). A speed is on trial until a
  clean unmount: a failed or wrong write under a saved speed takes it out,
  and the next disc like it is written at the slowest speed again. A speed
  given with `-o speed` or `-o improve` always wins over a saved one.

**Try faster speeds with your own discs before relying on them:** whether
a disc burns well at a given speed depends on the disc and the drive. A
drive today seldom writes a CD below 16x; in their day 24x was a good
choice for CD-R.

### Media tested

Real discs, each written by `mkudf26` and `udf26fs` (formatting, a full
copy, changes, a 50 MB file, unmount) and then checked file by file by
`udf26fs` and by the Linux kernel. Drives: ASUS DRW-24F1ST (SATA),
Panasonic UJ260 (USB).

| Medium   | Drive  | Speed used | Result | Notes |
|----------|--------|-----------:|--------|-------|
| BD-RE    | UJ260  | drive's    | pass   | quick format without spares (31h) |
| BD-R     | UJ260  | drive's    | pass   | VAT, two sessions, close; no cost per session |
| DVD-RW   | ASUS   | drive's    | pass   | quick format; grows as written; `-o close` / reopen |
| DVD-R    | ASUS   | drive's    | pass   | VAT, two sessions; border ≈56 MB, then ≈12 MB |
| DVD-R    | Slimtype | 3x       | pass   | VAT, two sessions, close |
| DVD+R    | Slimtype | 3x       | pass   | VAT, two sessions, close |
| DVD+RW   | ASUS   | 6x         | pass   | disc offered only 6x/8x |
| DVD+R    | UJ260  | 2.4x       | pass   | VAT, two sessions, close |
| DVD-RAM  | ASUS   | 2x         | pass   | also reads a volume written by another system |
| CD-RW, written once | UJ260 | 4x | pass | blank, VAT in fixed packets, three sessions, close |
| CD-R     | ASUS   | 16x        | pass   | VAT in fixed packets, three sessions, close; 16x was the slowest offered |
| CD-R     | UJ260  | 8x         | pass   | three sessions, close; the Linux kernel reads it from version 0.5.23 on |
| CD-R     | Samsung SE-506CB | drive's | pass | two sessions, close; `udf26fs` opens it there after version 0.5.23 (the drive gives a wrong size) |
| CD-RW, written once | UJ260 | 10x | pass | blank, two sessions, close |
| CD-RW, formatted | UJ260 | 4x   | pass   | `udf-drive --format` (22 min), then written in place |

"Drive's": tested before the speed limit existed.

The same by system. The table above was made on Debian 13; on the others, the
rewritable discs that their drivers write, with the same two drives and a
Slimtype (USB), most of them handed to a virtual machine. Write-once discs:
one disc of each kind gets a session from every system in turn, and every
system reads back all the sessions on it. On Linux `udf26fs` writes them
(also on Linux 2.4, Debian 3.1 and SuSE 9.3 and 9.1 from the next version, with
the FUSE 2 that `install.sh` installs there; before it, the module only read them);
on 32-bit Windows `udf26.sys`, and on Windows 95, 98 and ME `udf26.vxd`,
write them themselves from version 0.5.31; then Linux reads the disc back
with `udf26fs` and `fsck.udf26`:

| System | BD-RE | DVD-RW | DVD+RW | DVD-RAM | CD-RW | BD-R | DVD-R | DVD+R | CD-R |
|--------|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| Debian 13 (64-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Debian 12 to 7 (64-bit and 32-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Debian 6 (64-bit and 32-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Debian 5 and 4 (64-bit and 32-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Debian 3.1 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Kali rolling | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| openSUSE 10.3 and 10.2 (32-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 9.3 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 9.1 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 9.0 (Linux 2.4) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 8.2 (Linux 2.4) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 8.1 (Linux 2.4) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 8.0 (Linux 2.4) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 7.3 (Linux 2.4) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 7.0 (Linux 2.4 from the ISO) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 6.4, 6.1 and 5.3 (Linux 2.4 from the ISO) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SuSE 7.0 to 6.1 (their own Linux 2.2) | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 |
| SuSE 6.0 and 5.3 (their own Linux 2.0) | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 |
| Windows 11 (64-bit) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows 10 (64-bit, WinFsp) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows 10 (32-bit, own driver) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows 7 (64-bit, WinFsp) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows 7 (32-bit, own driver) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows XP | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Windows ME | ⚠️ | ✅ | ✅ | ✅ | ✅ | ❌ | ✅ | ✅ | ✅ |
| Windows 98 | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ | ✅ | ✅ | ✅ |
| Windows 95 | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ | ✅ | ✅ | ✅ |
| MS-DOS (`UDF26.EXE`) | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 | 🔜 |
| Android 13 (the app, Bliss OS x86) | 📱 | 📱 | 📱 | 📱 | 📱 | 📱 | 📱 | 📱 | 📱 |

✅ passed with a real disc: written and read back by that system's driver (`udf26fs` and the kernel module on Linux, `udf26fs` on WinFsp on 64-bit Windows, `udf26.sys` on 32-bit Windows, `udf26.vxd` on 95, 98 and ME), then checked on Linux by `udf26fs` and `fsck.udf26` · 🟠 passed with `udf26fs` (FUSE) and `fsck.udf26`; the kernel module does not read it there · ⚡ passed with the Linux kernel module and `fsck.udf26`; there is no `udf26fs` there and the module only reads write-once discs · 🔧 passed with [`udf26-tools`](#without-the-module-or-fuse-udf26-tools) (it reads every session and adds one, without the module or FUSE) and `fsck.udf26` · ⚠️ something odd: see the notes · ❌ tried, and it failed: being looked into · 🔜 not tried yet, or not finished: nothing is claimed about it. · 📱 passed with the Android app (formatted or written, closed, read back on Linux by the kernel and `fsck.udf26`).

MS-DOS, and SuSE 7.0 to 5.3 with their own Linux 2.2 and 2.0, have not been
tried with real drives yet (🔜 in every column): they pass on image files
(MS-DOS also on a CD in an emulated IDE drive), but no drive controller that a
virtual machine offers works with those systems; they wait for a real PC.

The ❌: on Linux 2.6.4 to 2.6.11 (Debian 3.1, SuSE 9.1 and 9.3) the kernel
reports a read error near the start of a DVD-RAM, outside what the test
writes, which reads back the same. (DVD+RW passes there: the error seen on it
came from a worn disc.)

CD-R on Linux 2.4 (SuSE 9.0 to 7.3) and 2.6.4 to 2.6.11: the kernel module
does not find the volume on a CD-R of many sessions in a drive that gives a
wrong size for it, which newer kernels read; there `udf26-tools` reads and
writes that disc (🔧). **Before 0.5.28, do not use a CD-R of several
sessions on SuSE 7.3:** a read in the gap between two sessions never came
back from its USB driver (Linux 2.4.10), and the drive stayed hung until a
restart; from 0.5.28 the gaps are never read.

SuSE 7.0 to 5.3 with Linux 2.4 from the ISO (`k_retro24`, version 0.5.29):
- To write, mount with `mount.udf26 /dev/sr0 /mnt`; a plain `mount -t udf26`
  of that time's `mount` mounts read-only.
- Boot the `linux24` entry of LILO. From 0.5.30 the system's own kernel
  has udf26 as well (below); Linux 2.4 remains the choice for USB drives.
- USB drives: on a USB 2 (EHCI) port. IDE writers: boot with
  `hdc=ide-scsi` (the drive's `hdX`), so the drive is `/dev/sr0`.
- A 486 without a coprocessor (486SX) runs it: the kernel emulates the FPU.
- Before 0.5.29, BD discs (and any disc in some slim USB drives) hung
  `mkudf26` and `udf26-tools` on Linux 2.4: those drives answer some
  commands with fewer bytes than asked, which Linux 2.4's USB driver turned
  into an error; they are now asked again with the length the drive fills.
- Encrypted discs: from 0.5.30 they open there with their volume key file
  (see [Encrypted discs](#encrypted-discs-luks2), memory); tested with a
  DVD-R and a BD-R.

SuSE 7.0 to 5.3 with the system's own kernel (Linux 2.2 and 2.0, version
0.5.30): no other kernel to boot.
- The ISO's `install.sh` installs the package of the running kernel,
  `udf26-suse53` (Linux 2.0.35), `udf26-suse60` (2.0.36), `udf26-suse61`
  (2.2.7), `udf26-suse64` (2.2.14) or `udf26-suse70` (2.2.16): the udf26
  module built for that kernel and the programs. Each is an RPM, and a
  `.tar.gz` with an `install.sh` for a system without `rpm`
  (`LINUX/SUSE-NATIVE` on the ISO).
- Another 2.0 or 2.2 kernel (one you built, an update): `install.sh`
  installs the package of its series and says to run `udf26-build-module`,
  which builds the module for the running kernel from the sources the
  package brings (`/usr/src/udf26`). It needs gcc, make, binutils and the
  kernel's source (series d: `lx_suse`); it names what is missing and can
  open YaST to install it.
- Tested in VMs with image files, plain and encrypted: 2.0.35, 2.0.36 (also
  with 8 MB of memory), 2.2.7, 2.2.14 and 2.2.16; on 2.2 also a CD on an IDE
  drive through `ide-scsi` with 8 MB. Writing real discs with these kernels
  has not been tried yet: none of the SCSI or USB adapters QEMU emulates
  works with their drivers, so it waits for a real machine.
- IDE writers: boot with `hdc=ide-scsi max_scsi_luns=1` (the drive's
  `hdX`; without `max_scsi_luns=1` an ATAPI drive can appear on all eight
  LUNs), then `modprobe ide-scsi; modprobe sg` (and `modprobe sr_mod` on
  2.0). On Linux 2.2 and 2.0 the programs reach a drive only through its
  `/dev/sgN`: without `sg`, `mkudf26` and `udf-drive` say so.
- To write, mount with `mount.udf26 /dev/scd0 /mnt`; `insmod udf26` (or
  `modprobe udf26`) first, once per boot.
- With 8 MB of memory a swap is needed (16 MB is enough): without one the
  kernel kills programs as soon as memory runs out.
- The packages of SuSE 6.1 to 7.0 and `udf26-k24` bring the same programs:
  with both installed, the second goes in with `rpm -i --replacefiles`.
- The kernel SuSE 6.4 installs does not emulate the FPU: it does not boot on
  a 486SX. A kernel that boots there emulates it, and that is enough.

The CD-R on SuSE 8.2 and 8.1 is with `k_retro24`, which `install.sh` makes
their default boot entry: with the drive on USB, the USB storage driver of
their own kernels (Linux 2.4.20 and 2.4.19) lost the drive after an error.

The ⚠️ in BD-RE (Windows ME): not conclusive. In a virtual machine, with a
real BD drive passed through to it, Windows ME stops as soon as the drive
appears, before the driver is asked to mount anything (it does so with two
different BD drives; Windows 95 writes the same disc there). It has not been
tried on a real computer with Windows ME yet.

The ❌ in BD-R (Windows 95, 98 and ME): in a virtual machine, with a real BD
drive on USB passed through to it as a SCSI drive, Windows 95 and 98 do not
read a BD-R that Linux reads well: Windows 95 stops at the drive's answer to
the first commands, before the disc is read; Windows 98 does not mount it.
The same drive reads a BD-RE there, and Windows XP reads that BD-R through
the same drive passed through on USB. Windows ME stops with any BD drive (see
BD-RE). It has not been tried with a BD drive on IDE or SATA, the kind these
systems were used with, yet.

(The drive on USB that was gone after a session on Linux 2.4 came from
`udf-drive --reread`, fixed in 0.5.28.)

BD-R, DVD-R, DVD+R and CD-R are written by `udf26fs`; the kernel module only
reads them. Where there is no FUSE for it (SuSE 9.3 and older, Debian 3.1),
those four columns are about reading.

**Known in 0.5.24:** a drive whose slowest speed for a DVD or BD is above
4x is not written; the program says so, and how: `mkudf26 --speed N` or
`udf26fs -o speed=N` with that speed (the module: `modprobe udf26 speed=N`;
Windows: `Speed` in its registry key). The next version takes the slowest
the drive offers by itself.

A worn DVD-RW may recover when its bad stretch is written again: try a full
format (`udf-drive --format-full`, or `dvd+rw-format -force=full`; up to an
hour), then `mkudf26`. One that gave read errors near its beginning was read
there again after a full format, not even finished, a new file system and some
hundreds of MB written. Do not keep anything important on such a disc.

Damaged areas: `mkudf26` tests the surface of a rewritable disc and sets
damaged stretches aside; a write that fails is verified, moved elsewhere and
its area recorded in the volume (the Non-Allocatable Space Stream, which
Windows and the kernel respect), so the drive is never sent back there. A
read that fails with a medium error is tried again block by block at the
disc's base speed. Details: [docs/DAMAGED_ZONES.md](docs/DAMAGED_ZONES.md).

Not supported: device nodes, extended attributes and named streams are not
created (existing ones are preserved).

## How it writes

All changes are made in RAM. A background writer commits them a few seconds
after the last change (at most 30 s after any change, `-o commit=`), as
sorted, merged, sequential runs: file data first, then metadata, then space
bitmaps and the integrity descriptor, so each commit leaves a consistent
volume. Writers never wait for the medium unless more than `-o cache=` MB of
changes are pending. Blocks freed by a change are reused only after the
commit that frees them is on the medium. Details:
[docs/WRITE_ENGINE.md](docs/WRITE_ENGINE.md).

## The udf26 kernel module (experimental)

`kernel/` holds a kernel module that registers its own file system type,
`udf26`, next to the in-tree `udf`. It is split into a portable C89 core
(`kernel/core/`, no kernel API) and a thin glue layer per kernel version,
so that it can be carried back to old kernels where FUSE is not an option.

- reads UDF 2.01, 2.50 and 2.60: metadata partitions (and their mirror),
  write-once volumes (VAT) and multi-session discs, sparable partitions
- writes disks, USB sticks, image files and DVD+RW, BD-RE and DVD-RAM:
  files, holes, directories, links, renames, truncation, metadata partition
  growth; the volume is marked open while mounted and closed on unmount
- writes a DVD-RW in restricted overwrite (and a CD-RW in fixed packets):
  the drive takes whole packets only, so a read-write mount of such a disc
  goes through the module's own packet layer, set up and removed by itself
- mounts read-only, saying why, what it cannot write yet: write-once
  volumes, sparable partitions, a duplicate metadata mirror, a volume left
  open

Tested on Debian 13 (Linux 6.12), Kali (Linux 7.2), Debian 12 (Linux
6.1), Debian 11 (Linux 5.10), Debian 10 (Linux 4.19), Debian 9 (Linux 4.9), Debian 8
(Linux 3.16), Debian 7 (Linux 3.2), Debian 6 (Linux 2.6.32), Debian 5 (Linux 2.6.26) and
SuSE 9.1 (Linux 2.6.4), the oldest it builds on; Linux 2.4 has a module of its own
(`kernel/linux24/`), tested on SuSE 9.0, 8.2, 8.1 and 8.0 (Linux 2.4.21 to 2.4.18). It builds without warnings on the series from 4.9 to 7.4 and on what Debian, Ubuntu and Kali ship:
[docs/KERNELS.md](docs/KERNELS.md). What the module writes is read the same by
the module after a remount, by `udf26fs` and by the in-tree `udf`, and
`udfinfo` finds the volume closed with the free space `df` showed.

```bash
make -C kernel                       # needs the headers of the running kernel
sudo insmod kernel/udf26.ko          # (modprobe crc-itu-t first if needed)
sudo mount -t udf26 /dev/sdX1 /mnt/stick

sudo mount -t udf26 /dev/sr0 /mnt/disc    # a DVD-RW too: packets are handled inside
```

If `udf26fs`'s helper is installed (`setup.sh`), `mount -t udf26` runs
`udf26fs`; call the kernel module with `mount -i -t udf26`.

Design: [docs/KERNEL_MODULE.md](docs/KERNEL_MODULE.md),
[docs/KERNEL_WRITE.md](docs/KERNEL_WRITE.md).

## Building

```bash
sudo apt-get install build-essential pkg-config libfuse3-dev fuse3
./build.sh                 # make + checks: no stale object, no warning (--clean to rebuild all)
sudo make install          # /usr/local (PREFIX=... to change)
```

libfuse 3.2 or later is required. Nothing else: the tools and the driver
share no code with udftools or any other UDF implementation.

## Usage

```bash
# format a USB stick partition (or an image file: mkudf26 disk.img 2097152)
sudo mkudf26 -r 2.60 -l "My Stick" /dev/sdX1

# a BD-RE or DVD-RW: the same, with the drive (use mkudf26 -r 2.60 /dev/sr0 first)

# mount, use, unmount
udf26fs /dev/sdX1 /mnt/stick
cp -a ~/photos /mnt/stick/
fusermount3 -u /mnt/stick   # writes everything; wait for udf26fs to exit before unplugging
```

Options: `-o ro`, `-o force`, `-o uid=N,gid=N` (owner shown for files with
no owner), `-o commit=SEC`, `-o cache=MB`, `-o spill=DIR`, `-o log=FILE`,
`-f` (foreground), `-d` (debug). See `man udf26fs` and `man mkudf26`.

### Watching the drivers

```bash
udf26top            # every udf26fs mount and udf26 packet device; q quits, tab switches
udf26top --once     # the same once, as plain text (scripts)
```

It shows the medium (and whether the disc is there or gone), the write
and read speed with a graph, what is waiting to be written, how much of
the burst is done and its ETA, the cache, the busiest commands, every
error counter and the driver's messages in colour. A `udf26fs` mount is
seen by root and by its owner; the module's messages need root.

![udf26top watching udf26fs while it writes](docs/images/udf26top.png)

### After a format: the kernel reads the disc anew

Removing the spare areas of a BD-RE changes the disc's size and the place
of every block, and a format, blank, close or reopen changes its size; the
kernel keeps the old ones (as do the kernel's udf, the module, `blkid` and
the page cache) until it reads the disc again, and what is written with the
old geometry is lost once it does. `mkudf26` and `udf-drive` therefore make
the kernel read the disc anew themselves, without ejecting (the SCSI device
is removed and its host scanned again; this needs root). When they cannot,
the disc is ejected and you are asked to put it back; `--noeject` prevents
that for drives that throw the tray, and then only says what to run.
`udf-drive --reread /dev/srN` does it on its own. `udf26fs` itself is not
affected: it asks the drive.

### Encrypted discs (LUKS2)

```bash
mkudf26 --encrypt -r 2.60 /dev/sr0          # asks for a new passphrase
udf26fs /dev/sr0 /mnt/disc                  # asks for it; or -o keyfile=FILE
```

The whole medium is a LUKS2 container (AES-256-XTS, Argon2id) with the UDF
volume inside. `udf26fs` decrypts below its own drive handling, so an
encrypted disc keeps everything a plain one has: whole packets, writes read
back and checked, damaged zones, read turns, the 4x speed limit. Any Linux
opens it without our tools (`cryptsetup open /dev/sr0 disc`, then the
in-tree `udf`), and KDE or GNOME ask for the passphrase when the disc goes
in. `udf26fs` also opens media formatted by `cryptsetup luksFormat`. See
`docs/ENCRYPTION.md`. With the kernel module, one mount (after
`make install`, which adds `/sbin/mount.udf26`):
`mount -t udf26 /dev/sr0 /mnt/disc` asks for the passphrase of an encrypted
disc and mounts any other directly; fstab lines work too.

Two things to know:

- **`cryptsetup luksFormat` on an image file** encrypts in 4096-byte units,
  which do not fit the 2048-byte blocks of an optical disc's UDF; udf26 then
  refuses to open it ("the encryption unit (4096 bytes) ... does not fit").
  Give `--sector-size 2048` (mkudf26 --encrypt does that by itself).
- **A disc to open on a phone**: the passphrase is turned into the key with
  Argon2id, which takes as much memory as it was made with: 1 GiB by default
  (as cryptsetup). A phone with 2 GB opens it, slower (7 s on a 2 GB Android,
  2 s on 4 GB), closing other apps to make room. For a disc meant for phones,
  format it with `mkudf26 --encrypt --argon-memory 256`.
- **Memory, on old or small machines**: the medium opens only where that
  memory (1 GiB by default; `mkudf26` takes at most half of the machine it
  runs on) can be had. Most machines never need anything else. Where less is
  free (Linux 2.4 on SuSE 7.0 to 5.3 with 256 MB, a 486 with 8 MB), udf26
  works it out in a file in `/var/tmp` instead, which it says, and which is
  slow: from minutes to hours (1 GiB on a machine with 256 MB had not
  finished after 5 hours), and as much free disk. Then, and only then:
  - **The disc's volume key file.** On a machine that opens the disc,
    `udf26-tools save-key /dev/sr0 disc.key` (or `udf26-unlock --key-file
    FILE --save-volume-key disc.key /dev/sr0`) asks for the passphrase and
    writes a new file, mode 600. Given in place of the passphrase
    (`UDF26_KEY_FILE=disc.key udf26-tools ls /dev/sr0:/`, `--key-file
    disc.key`, `udf26fs -o keyfile=disc.key`, `mount.udf26 --key-file
    disc.key`), it opens that disc at once, with no memory: the only way
    for a write-once disc (BD-R, DVD-R, CD-R) already made, whose
    passphrase cannot change. **Whoever has that file opens the disc
    without the passphrase**: keep it as you would the passphrase, and do
    not make one a disc does not need. A file for another disc is refused.
    A new passphrase does not undo it: it changes the key slot, not the
    volume key, so a file saved before still opens the disc (only a new
    format, which erases the disc, makes a new volume key).
  - **A new disc for such a machine**: `mkudf26 --encrypt --argon-memory 4`
    (1 to 4096 MB; on the small machine itself `mkudf26` already picks half
    its memory). Below 64 MB a guessed passphrase costs less to try:
    choose a long one.

### Optical drives that refuse large reads

Some drives (or the bridge in front of them) refuse a READ of 128 blocks
(256 KiB) or more with "Invalid field in CDB", while Linux allows up to
1280 KiB per command on `/dev/srN`. udf26fs notices and halves its commands
by itself; a kernel driver (the in-tree `udf`, or the `udf26` module) cannot,
and its read-ahead fails with "critical target error" lines in `dmesg`, or a
read fails outright. Limit the device to 128 KiB per command:

```bash
echo 128 | sudo tee /sys/block/sr0/queue/max_sectors_kb
# permanently: /etc/udev/rules.d/60-optical-max-sectors.rules
# ACTION=="add|change", KERNEL=="sr[0-9]*", ATTR{queue/max_sectors_kb}="128"
```

### Without the module or FUSE: udf26-tools

Where neither the kernel module nor FUSE reads the disc (a write-once disc of
many sessions on an old kernel, a system without FUSE), `udf26-tools` reads
and writes it from user space with the udf26fs engine. One program, called by
the names `udf26-ls`, `udf26-cat`, `udf26-cp`, `udf26-add`, `udf26-find`,
`udf26-mkdir`, `udf26-rm`, `udf26-rmdir`, `udf26-mv` and `udf26-df` (symbolic
links to it). A path on the disc is `DEVICE:/PATH`, or `::/PATH` for the
device in `$UDF26_DEVICE` (default `/dev/sr0`), as in mtools:

```bash
udf26-add photos/ /dev/sr0:/2026          # on a write-once disc: one more session
udf26-ls -lh /dev/sr0:/2026/photos
udf26-cp -r /dev/sr0:/2026/photos copy/
UDF26_DEVICE=disc.img udf26-find -name '*.jpg'
```

Where the links cannot be made (run from a read-only medium, a file system
without symbolic links), the command goes in an option:
`udf26-tools --command cp -r /dev/sr0:/photos copy/`.

On Linux 2.4 with a drive on USB, the kernel keeps the size the disc had when
it was put in: after `udf26-add`, take the disc out and put it back before the
kernel module reads it (`udf26-tools` itself reads the new session at once).
`udf-drive --reread` does not take a USB drive out of the kernel there, because
usb-storage of 2.4 does not take it back until it is unplugged.

Changes are written when each command ends. For Midnight Commander,
`setup.sh` and the Debian package install an extfs helper where mc looks for
them (`/usr/lib/mc/extfs.d` on Debian): `cd /dev/sr0/udf26://` (or `cd
disc.img/udf26://`) opens the disc as a directory. On a write-once disc what is copied in waits
(each write would be a session) until `COMMAND/BURN` is run (Enter on it):
then it is recorded as one session; `COMMAND/DISCARD` forgets it and
`COMMAND/CLOSE/YES-CLOSE-THE-SESSION` closes the session so that every system reads the disc, and more can follow (`COMMAND/README`, F3, says so). Installed before mc, it is
in `/usr/share/udf26/mc/udf26`: copy it to `~/.local/share/mc/extfs.d/`. See
`man udf26-tools`.

On Windows the same program is `udf26-tools.exe` (the disc is the letter of
its drive: `udf26-tools add C:\photos E:\`; on Windows 95, 98 and ME it
needs `udf26.vxd` loaded, as the installer leaves it: the commands to the
drive go through it; tested with DVD+R in a virtual machine), and `udf26-tc.zip`, in both
installers, is a plugin for Total Commander: open the zip in Total Commander
and it installs it; Network Neighborhood then has "UDF discs", with the same
`COMMAND` folder on a write-once disc.

### Write-once discs on 32-bit Windows and on Windows 95, 98 and ME

From version 0.5.31 the drivers of their own (`udf26.sys` on XP, 7 and 10
32-bit; `udf26.vxd` on 95, 98 and ME) write BD-R, DVD-R, DVD+R and CD-R
themselves: the disc gets a letter, and files are copied, renamed and deleted
as on any disk. `udf26-tools.exe` stays installed beside them, for scripts.
What to know:

- Every change goes after what is recorded: a few seconds after the last
  write (and every half minute while writing) the driver adds a new table
  of where everything is (the VAT), a few blocks, and that is when the
  change is on the disc. Taking the disc out before that loses only what
  came after the last one; what was there before stays.
- A file recorded in an earlier session can be replaced or deleted (each
  takes new space; the old copy stays recorded, out of sight), but **not
  changed in place**: writing into the middle of it is refused ("write
  protected"). Copy it, change the copy, and delete the old one.
- Deleting frees no space: a write-once disc only fills up. The free space
  Windows shows is what is left of the disc.
- A DVD-R loses 16 sectors (32 KB) each time the drive stops recording; a
  DVD+R, BD-R or CD-R loses nothing.
- A closed disc (finalized) is read only, as it should.
- On Windows 95, 98 and ME the next session is added when the disc rests:
  half a minute without changes and no file open, when a program ends,
  when the disc is taken out from Windows, and at shutdown. Until then the
  tray stays locked. To have it added a few seconds after every change
  instead (a power cut loses less, but Windows 98 and ME are less steady
  with it), set the DWORD `PowerSafe` to 1 in
  `HKLM\System\CurrentControlSet\Services\udf26\Parameters`.
- Windows 98 and ME: some drives report no
  table of contents for a write-once disc whose first session is still
  open, and Windows 98 and ME do not survive that: a fault ("0E") when the
  drive is plugged in while Windows runs, or when an MS-DOS window opens.
  Format the disc for them with `mkudf26 -w --w9x-compat`, which closes
  its first session right away; a disc formatted already: `udf-drive
  --close /dev/sr0` (on Linux, at any time).
  The disc stays appendable; it costs about 4 MB on a DVD+R and about
  180 MB on a DVD-R. Windows 95 and the NT systems do not need it.
- If a session was not finished (a power cut, Windows stopped, the drive
  unplugged), what it wrote is lost, and readers that look for the table
  only at the end of the disc do not find the volume. `udf26fs` and
  `fsck.udf26` (from 0.5.31) look further back and find the last finished
  session; mounting the disc read-write and changing anything writes a new
  table at the end, and every reader finds it again.
- Running Windows 7 32-bit in QEMU with the drive passed through an emulated
  USB storage device: with a blank write-once disc in the drive, Windows may
  hang at shutdown, with or without udf26 (QEMU's `usb-storage`; being looked
  into). Passing the drive through an emulated SCSI controller
  (`-device mptsas1068`) avoids it.

On MS-DOS (a 486 or later, 8 MB of memory are enough) it is `UDF26.EXE`, a
32-bit program: `CWSDPMI.EXE` goes in the same directory (or another DPMI
host, such as a Windows DOS box). DOS has no links, so the command is the
first word: `UDF26 ls -l IDE2:\DATA`, `UDF26 add C:\PHOTOS IDE2:\`,
`UDF26 cp IDE2:\DATA\A.TXT C:\`. The drives need no DOS driver:
`UDF26 drives` lists them.

- `IDE0` to `IDE3` are ATAPI drives on the first and second IDE channels
  (primary master, primary slave, secondary master, secondary slave),
  reached through their ports.
- `ASPI0`, `ASPI1`, … are drives behind an ASPI manager loaded in
  `CONFIG.SYS` (SCSI adapters, some parallel-port and USB drivers).
- An image file is a path like any other: `UDF26 ls DISC.IMG:\`.
- With no device given, it uses `UDF26_DEVICE`, or else the first drive found.
- `UDF26 format IDE2` makes a new UDF volume, with the options of
  `mkudf26` (`-l LABEL`, `-r 2.01`, `-w` for a write-once disc, `--encrypt`):
  `UDF26 format -l PHOTOS IDE2`, or `UDF26 format DISC.IMG 8192` for a new
  image of 8192 blocks. It erases the disc, so the drive must always be named.

Things to know on DOS:

- Put patterns in quotes (`UDF26 find IDE2:\ -name "*.jpg"`): without them,
  DOS programs expand them against the current directory.
- DOS file names are 8.3 and upper case. Names on the disc are kept as they
  are, and are found without regard to case (`HELLO.TXT` finds `hello.txt`).
- COMMAND.COM sends only the output to a file or `COM1`:
  `SET UDF26_ERR2OUT=1` sends the messages with it.
- Times are DOS's clock. Set `TZ` (for example `SET TZ=CST6`) to have them
  stored in UTC as other systems expect. Summer time is not applied.
- A new encrypted disc takes its random key from the timing of keys typed at
  the console. It asks for them, and refuses when run without a console.

Tested so far in a virtual machine (a 486 with 8 MB): image files read and
written, and a disc read in the emulated IDE CD drive. Writing to a real
drive, ASPI, and processors without an FPU (486SX) are not tested yet.

## Tests

The unit tests run on the host and touch only image files: nothing is
mounted. Each run leaves a timestamped log in `tests/results/`. Anything
that mounts a file system is better tried in a disposable virtual machine.

The tests also need `udftools` (`sudo apt-get install udftools`): its
`udfinfo` and `mkudffs` are an independent reference. Every volume
`mkudf26` creates is checked with `udfinfo`, and what our volume layer reads
is compared with what `udfinfo` reads, on images made by `mkudffs`.

```bash
make test-unit      # unit tests: plain, ASan+UBSan and TSan
```

## Authors

- **Gustavo Guillermo** ([madgusmx](https://github.com/madgusmx)): idea,
  design, supervision and testing on real drives and discs.
- **Claude Opus** (Anthropic), co-author: development, programming,
  debugging and automated tests (in virtual machines and on the drives
  connected to them).

Copyright © 2025–2026 Gustavo Guillermo.

Questions, bugs and ideas: [GitHub issues](https://github.com/madgusmx/udf2.6-tools/issues).

## Donations

udf2.6-tools is free software, written in spare time and tested on real
drives and discs. If it saved a disc of yours, a donation pays for media,
burners to test on and the time to bring it to vintage distributions and to
Windows.

**64-bit Windows (11, 10 and 7) comes on the full ISO, for donors**: donate
5 to 15 USD and write "full ISO" in the note; it is sent to the e-mail of
your PayPal account. The source stays free (GPL-3.0), and so do Linux,
Windows 95/98, XP and 32-bit 7 and 10.

[![Donate with PayPal](https://img.shields.io/badge/Donate-PayPal-00457C.svg?logo=paypal&style=for-the-badge)](https://www.paypal.com/donate/?hosted_button_id=2X4CGCHJP4EWS)

<img src="docs/images/paypal-donate-qr.png" alt="PayPal donation QR code" width="128">

In memory of Jörg Schilling, who taught us to burn discs on any Unix.  
[www.cdrecord.net](https://www.cdrecord.net)

## License

The programs (`udf26fs`, `mkudf26`, `fsck.udf26`, `udf-inspect`, `udf-drive`) are
GPL-3.0: see [LICENSE](LICENSE).

The kernel module (`kernel/`) is GPL-2.0-or-later, as the Linux kernel
requires of its modules: see [kernel/COPYING](kernel/COPYING). It is written
apart from the programs and shares no code with them.
