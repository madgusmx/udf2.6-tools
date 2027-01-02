# Changes

## 0.5.33 (January 2027)

- **SuSE 8.1 and 8.2**: `install.sh` also installs `k_retro24` there, as the default boot entry (their kernel's USB storage loses a writer after an error, seen with a CD-R); the module and FUSE 2 for their own kernel are installed as before, and `--kernel-no-default` keeps that kernel as the default.
- **SuSE 7.0**: `install.sh` installs `udf26-k24` next to `udf26-suse70` (both carry the same programs and man pages), so the RPMs go in with `--replacefiles`.
- **The manuals on the ISO and on cdrecord.net**: a fourth manual, udf2.6-tools on Linux: the command line step by step, with examples for every task (format, write, mount, sessions, speed, repair, rescue, encryption, recipes and troubleshooting), in 25 languages; the PDF in `MANUALS` now carries it first.
- **Media table**: on SuSE 7.0, 6.4, 6.1 and 5.3 (Linux 2.4 from the ISO) `udf26fs` writes and reads back BD-R, DVD-R, DVD+R and CD-R.

## 0.5.32 (January 2027)

- **DVD-RAM on Linux 2.6.8 to 2.6.11** (Debian 3.1, SuSE 9.1 and 9.3): the module's packet layer writes a DVD-RAM by command from the start there, as that kernel's `sr` refuses block writes to it (each refused one left "end_request: I/O error" in the kernel log; the data was right). After a SYNCHRONIZE CACHE it waits until the drive is ready, and a refused block write is tried once more before going by command.
- `mkudf26`, `udf26fs`: after a SYNCHRONIZE CACHE they wait until the drive stops writing (a DVD-RAM in some drives answers it at once and goes on: the next read got "long write in progress").
- **FUSE 2 on Linux 2.4.18 to 2.6.13** (Debian 3.1, SuSE 8.0 to 9.3, `k_retro24`): the ISO's `install.sh` installs FUSE 2.5.3's kernel module (built for those kernels, or built there from its source), `/dev/fuse`, and a static `udf26fs` and `fusermount` where there are none, so that `udf26fs` writes every disc there, write-once ones included. For Linux 2.4 before 2.4.20 (SuSE 8.1 and 8.0), which has no `alloc_inode` for a file system, FUSE's module is adapted (`fuse-2.4-antiguo.diff` on the ISO, with a static GNU `patch` for the systems without one).
- **`install.sh --k24`** on SuSE 7.3 to 8.2: `k_retro24` (Linux 2.4.37, with FUSE and the udf26 module) beside the system's own kernel. Wherever `install.sh` installs it (also SuSE 7.0 to 5.3) it is now the default boot entry; `--kernel-no-default` keeps, or gives back, the system's kernel as the default; GRUB (8.2) as well as LILO; SuSE's own modutils 2.4 are kept. On SuSE 7.3 (Linux 2.4.10, whose kernel lacks what FUSE needs) that is the way to `udf26fs`. When `rpm` crashes on a damaged database (seen on 7.3), `install.sh` rebuilds it and installs again.
- **The full format of a rewritable disc**: `mkudf26 --full-format` (and `udf26-tools format --full-format`, so also `UDF26 format` on MS-DOS and `udf26-tools.exe format` on Windows) formats the whole disc before making the volume: BD-RE and DVD-RAM certified (hours; the BD-RE then without spares), DVD+RW and DVD-RW written all over, CD-RW in fixed packets. `udf-drive --format-full` does the same on its own. The quick format stays the default.
- `k_retro24` (the Linux 2.4.37 for SuSE 7.0 to 5.3 on the ISO) with every PC driver of Linux 2.4 as a module (1010), the way SuSE's own kernels were; it still boots in 8 MB. BD-RE tested on SuSE 6.4, 6.1 and 5.3 with it.
- **CD-R on Linux 2.4** (SuSE 7.3 to 9.0, `k_retro24`): the module read the directories of a CD-R with an open track but gave an I/O error on the files' data. Linux 2.4 takes such a disc for one block, and the module's own reading of the disc (which asks the drive where it is recorded, as for DVD-R, DVD+R and BD-R) did not count the CD-R among the write-once discs. It also finds the last recorded block by asking the drive when the kernel cannot tell, and says which block failed when a read fails.
- `udf-drive --close`, `--blank` and `--format` on Linux 2.4 with a CD-R: the kernel refuses to open the drive for writing there ("Read-only file system"); they now open it read-only, as `mkudf26` and `udf26fs` do (the drive's commands need no more).
- **Windows (all three installers): a "Manuals" entry in the Start menu.** Installed from the disc, it opens the PDF manual in the language of Windows (from the disc's `MANUALS` folder, one copy for every system; English when that language has none); installed on its own, it opens the manuals page on cdrecord.net in that language. The uninstaller removes both.
- Windows 7 to 11: reinstalling after an uninstall, before Windows restarts, now says to restart first (the driver's service stays until then) instead of failing with a generic error.
- **The manuals on the ISO**: a `MANUALS` folder with the manuals of the Android app (over USB and over Wi-Fi / network), `udf26d` and `udf26-remote` as PDF in 25 languages, one copy for every system.

## 0.5.31 (December 2026)

- **Write-once discs written by the Windows drivers**: `udf26.sys` (XP, 7 and 10, 32-bit) and `udf26.vxd` (95, 98, ME) write BD-R, DVD-R, DVD+R and CD-R themselves, appending to what is recorded (a new VAT at each sync) and never rewriting it; files of earlier sessions can be replaced or deleted, not changed in place. `udf26-tools.exe` stays installed beside them.
- kernel/core: the append mode for write-once volumes (VAT) the drivers share: virtual blocks placed when written, the VAT recorded at each commit (in the file entry if it fits), write units counted from the track's start; tested on images by `test_kvat` and read back by `fsck.udf26` and the Linux kernel's own `udf`.
- The Windows NT driver on a write-once disc: free space is what is left of the track; a drive that refuses READ TRACK INFO for track 0xFF (a DVD-R) is asked for the last track by number.
- Windows 95, 98 and ME on a write-once disc: a session is recorded when the disc rests (30 s with nothing open), when a program ends, before an eject and at shutdown; `PowerSafe=1` (DWORD under `HKLM\System\CurrentControlSet\Services\udf26\Parameters`) records one at each sync instead. On a DVD-R everything waits for the session (the drive skips a linking block whenever it stops). A packet the drive refused is tried again, and what it took is not sent again. A CD-R's open track may start anywhere: packets are counted from its start.
- **`mkudf26 -w --w9x-compat`**: the disc's first session closed after formatting, so that it has a table of contents: Windows 98 and ME stop (a blue screen) at a write-once disc without one. It costs about 4 MB on a DVD+R, 22 MB on a CD-R, 180 MB on a DVD-R, nothing on a BD-R; a disc that already has sessions gets the same with `udf-drive --close`. Only those two systems need it.
- `udf26fs`, `fsck.udf26` and `udf26-tools` look further back for the last VAT when a session was not finished (a power cut while a Windows driver wrote): what that session wrote is lost, the disc reads as it was before it.
- Known: BD-R on Windows 95, 98 and ME fails in a virtual machine with a BD drive on USB (the system stops at the drive's answer to the first commands); BD-RE works there. Being looked into.
- `udf26.sys` for 64-bit Windows, **UNTESTED**, on the full ISO (`WINDOWS/X64-NATIVE-UNTESTED`): the same driver built for x64. XP x64 loads it unsigned; Vista and later only with driver signature enforcement off. udf26fs (WinFsp) stays the 64-bit default.

## 0.5.30 (December 2026)

- Encrypted discs where memory is short (Linux 2.4 on SuSE 7.0 to 5.3, a 486): the passphrase's derivation (Argon2id, 1 GiB by default) was "Invalid argument" there; the memory it needs is now worked out in a file in `/var/tmp` when the RAM is short (slow, and said), and the error says what it needs.
- The volume key file: `udf26-tools save-key DEVICE FILE` (or `udf26-unlock --save-volume-key FILE DEVICE`) saves an encrypted disc's volume key, asked with its passphrase; given in place of the passphrase (`--key-file`, `UDF26_KEY_FILE`, `udf26fs -o keyfile=`) it opens that disc at once with no memory. Whoever has the file opens the disc: only for machines that need it.
- **Linux 2.0** (SuSE 6.0 and 5.3 with their own kernel): the udf26 kernel module for Linux 2.0 (`kernel/linux20`). Tested with image files, plain and encrypted, on 2.0.35 and 2.0.36, also with 8 MB of memory.
- **Packages for SuSE 7.0 to 5.3 with their own kernel**: `udf26-suse53` (Linux 2.0.35), `-suse60` (2.0.36), `-suse61` (2.2.7), `-suse64` (2.2.14), `-suse70` (2.2.16), the module built for that kernel and the programs (RPM, and `.tar.gz` with `install.sh`); the ISO's `install.sh` picks the one of the running kernel. `udf26-build-module` builds the module for another 2.0, 2.2 or 2.4 kernel, and names what it needs (gcc, make, binutils, the kernel's source) or opens YaST to install it.
- The ISO: `LINUX/SUSE-NATIVE` with those five packages, and `setup.sh` next to `install.sh` (the same; the name of the Windows side, `setup.exe`). On SuSE 5.3 with 2.0.36 (a 486 with 8 MB) the full ISO installs from its CD drive.
- Linux 2.0 and 2.2 with gcc 2.7: the 64-bit division of the module's core was compiled wrong there (a bitmap read past its buffer, "VFS: Free block list corrupted"); it now takes 32-bit halves.
- The programs on Linux 2.0: cooperative threads in place of LinuxThreads, which loses wake-ups on that kernel, and a C library built for it (the static glibc of Debian 3.1 refuses Linux 2.0: "kernel too old").
- **Linux 2.2** (SuSE 7.0 to 6.1 with their own kernel): the udf26 kernel module for Linux 2.2 (`kernel/linux22`), rewritable discs through the SCSI layer (IDE writers with `hdX=ide-scsi`) and encrypted media. Tested with image files, plain and encrypted, on 2.2.7, 2.2.14 and 2.2.16, and with a CD through `ide-scsi` with 8 MB of memory; writing real discs on Linux 2.2: first tests under way.
- The programs on Linux 2.2 and 2.0: drive commands go through the drive's `/dev/sgN` (those kernels have neither `SG_IO` nor `CDROM_SEND_PACKET`: `modprobe sg`); block devices are opened there and on Linux 2.4 before 2.4.18 (no `BLKGETSIZE64`).
- `udf26-unlock` on Linux 2.2 and 2.0: the volume key reaches the module (those kernels drop the options of a mount without the old magic number), and an optical drive is mounted read-write.
- Argon2id from a file on Linux 2.2: the free space of `/var/tmp` was misread (the kernel leaves `f_frsize` unset).
- `mkudf26 --argon-memory` takes 1 MB and up (64 before), with a note below 64 MB; on a machine with less than 128 MB the default is half its memory (64 MB before, more than it had).

## 0.5.29 (December 2026)

- **SuSE 7.0, 6.4, 6.1 and 5.3** (Linux 2.2 and 2.0): the ISO's `install.sh` installs, without compiling anything, a Linux 2.4 for them (`k_retro24`, also for a 486 without FPU: the coprocessor is emulated) and the udf26 module and tools for it (`udf26-k24`), packages made with each system's own rpm. Tested with real drives on USB 2 on all four: DVD-RW, DVD+RW, DVD-RAM, CD-RW, DVD-R, DVD+R and CD-R; BD-R on 7.0. Read-write mounts there: `mount.udf26 /dev/sr0 /mnt`.
- BD discs on Linux 2.4, and any disc in some slim USB drives there: those drives answer some read commands shorter than asked, which Linux 2.4's usb-storage turned into an error with no data ("CDROM (ioctl) error ... sense key None"), and `mkudf26` and `udf26-tools` kept asking. Such a command now goes again with the length the drive fills (programs and module).
- A DVD or BD whose first session is still open (READ CAPACITY gives 0) is read up to its next writable address.
- `udf26-test DEVICE`: checks writing and reading on a real disc (it erases a rewritable one), with the time, free memory and swap of each step; installed by `setup.sh`, the package and `install.sh`.

## 0.5.28 (December 2026)

- Write speeds by media ID: `udf26fs -o save_speed` (`mkudf26 --save-speed`) keeps the speed a disc was written at, after an unmount with nothing failed or read back wrong, and discs with the same media ID are then written at it by themselves (`~/.config/udf26/media-speeds`, `/etc/udf26/media-speeds`); a failure under a saved speed takes it out.
- A CD-R of several sessions no longer hangs the drive on Linux 2.4 (SuSE 7.3): the gaps between sessions (run-out, lead-out, lead-in) are read as zeros without asking the drive (Linux 2.4.10's usb-storage never answered a read that started there). `udf26-tools` passes on CD-R on SuSE 7.3 and 9.0.
- `UDF_MMC_TRACE=1` prints every command sent to an optical drive and its outcome.
- The read-ahead on optical discs is one try with no message: past the end of a session (the gap the drive refuses) it no longer prints a read error; what was asked for is read as before.
- Android: **Add folder**, a folder with all in it (its subfolders too), on
  discs and images; the app installs on phones and tablets without USB OTG too
  (images; USB drives where there is OTG).
- `udf26-tools` opens encrypted discs: the passphrase from `$UDF26_KEY_FILE`
  or asked at the terminal.
- **MS-DOS**: `UDF26.EXE` (with `CWSDPMI.EXE`) reads and writes UDF discs
  and image files on a 486 or later, with the commands of `udf26-tools`
  (`UDF26 ls IDE2:\`). ATAPI drives on the IDE channels are reached through
  their ports, others through an ASPI manager; `UDF26 drives` lists them.
  Tested in a virtual machine: images read and written, a disc read on the
  IDE CD drive. Real drives come next.
- MS-DOS: `UDF26 format DRIVE` formats a disc or makes an image, with the
  options of `mkudf26` (it is built in). File times read from DOS's own
  directory entries (DJGPP's were minutes off).
- Windows x64: the build failed after the Windows 9x change (functions of
  the 32-bit build only were called).
- Windows 95, 98 and ME: `udf26-tools.exe` writes write-once discs (a session
  added to a DVD+R, read back on Linux). Its commands to the drive go through
  `udf26.vxd` (new DeviceIoControl interface, `windows/9x/udf26ioc.h`); the
  functions these systems lack are looked up at run time.
- Windows 95, 98 and ME: threads were refused (no place for the thread id),
  which made every disc open fail with "Not enough space".
- Windows 95: `udf26.vxd` could be loaded twice; only the copy Windows finds
  by name stays.
- Windows: `udf26-tools add C:\dir ...` named the new folder `C:\dir` on the
  disc; the last part of a Windows path is its name now.
- **`udf-drive --reread` no longer loses a USB drive on Linux 2.4**: it took
  the drive out of the kernel to have the disc read anew, and usb-storage of
  2.4 does not take it back until it is unplugged. It now says to take the disc
  out and put it back. `udf26-tools` adds DVD+R sessions on Debian 3.1 and SuSE
  9.3 to 7.3 (tested; the media table says so).
- **Android on arm64 phones and tablets mounts again**: a volume handle with a memory
  tag in its top byte (as modern Android puts on arm64) was taken for an error.

## 0.5.27 (December 2026)

- **A DVD-R written in more than one commit in a mount no longer loses the
  later ones** (every system that writes write-once discs: `udf26fs`,
  `udf26-tools`, Android). A drive without lossless linking skips a linking
  block (16 sectors) when it starts writing again after it stopped; the
  driver went on where it had left off, the drive refused it, and what was
  written after the first commit stayed in memory and was lost at unmount
  ("final commit failed"). Room for that block is now left after each
  commit, and the drive is asked where it goes on. Seen with a slim DVD
  drive on USB; DVD+R, BD-R and CD-R do not do this.
- **Android: udf26 keeps running while a disc is mounted** (a notification
  says so), also on phones that end apps not on screen; see the Xiaomi note
  in the app's manual (https://www.cdrecord.net/cms/manuales-udf26-en/).

## 0.5.25 (December 2026)

- **Windows 95, 98 and ME read every session of a write-once disc** (CD-R,
  DVD-R, DVD+R, BD-R): Windows gives the size of the first session, and the
  driver looked for the virtual allocation table at the end of the track,
  where nothing was recorded yet, so the disc did not mount ("not ready").
  The end is asked of the drive now, as the 32-bit driver does, and what lies
  past the first session is read with commands of its own. The disc stays
  read-only there.
- **Windows ME writes large files** (the driver of 95 and 98): a second
  thread waiting for the driver while a disk request was under way stopped
  the whole system. It waits now as ME asks of a thread that blocks
  (servicing events). A 20 MB file and the whole test pass on ME (VM).
- **Windows (95 to 10, own drivers): a `Speed` set below every speed the
  drive offers no longer leaves the disc read-only**: the drive's slowest is
  used. (A CD-RW, whose slowest is often 10x, was read-only with `Speed` 6.)
- **Windows 95 and 98 write a DVD-RW again**: a quick-formatted DVD-RW that
  had been closed was taken as 16 sectors long (the size of its packets, read
  in place of the track's size), so everything past them read as zeros and
  the volume was mounted read-only.
- **Windows 95, 98 and ME: the timed flush no longer writes while a program
  is writing** (it waits until a second has passed without a change).
- **Windows XP no longer hangs reading a write-once disc** (CD-R, DVD±R,
  BD-R) past what Windows knows of it: a paging read comes with kernel APCs
  off, and XP's class driver never ended a pass-through sent from such a
  thread. Those reads go to a worker thread now, in aligned pieces of 32
  sectors, through the driver's own buffer.
- **The module reads the last session of a write-once disc on Linux 3.16 to
  5.10** (BD-R, DVD-R, DVD+R): those kernels would not read the disc's last
  recorded block, where its Virtual Allocation Table is, and the module said
  there was none.
- **Linux 2.4 reads every session of a DVD-R, DVD+R and BD-R** (SuSE 7.3 to
  9.0). That kernel knows of a write-once disc only its first track: the size
  it read, the last written block (7 blocks short besides, as for a CD) and
  the multi-session ioctls, which some of its versions refuse on a DVD-R. The
  module asks the drive where the recording ends and reads the disc itself.
- **New: `udf26-tools`**, to read and write a UDF disc or image from user
  space, without the kernel module or FUSE (where neither reads the disc). One
  program that acts by the name it is called with: `udf26-ls`, `udf26-cat`,
  `udf26-cp`, `udf26-add`, `udf26-find`, `udf26-mkdir`, `udf26-rm`,
  `udf26-rmdir`, `udf26-mv`, `udf26-df`. Paths on the disc as in mtools
  (`/dev/sr0:/photos`, or `::/photos` with `$UDF26_DEVICE`). On a write-once
  disc each command that changes it records one more session. Without the
  links (a read-only medium): `udf26-tools --command cp ...`. With an extfs
  helper for Midnight Commander, installed where mc looks for it: `cd
  /dev/sr0/udf26://`. On a write-once disc what mc copies in waits and is
  recorded as one session with `COMMAND/BURN` (`DISCARD`, `CLOSE/YES-CLOSE-THE-SESSION`).
  On Windows too (`udf26-tools.exe`, in both installers): the disc is the
  letter of its drive (`udf26-tools add C:\photos E:\`), so 32-bit Windows
  and XP, whose driver only reads write-once discs, write them with it.
- **New: a plugin for Total Commander** (`udf26.wfx`, `udf26.wfx64`, in
  `udf26-tc.zip` in both Windows installers: open the zip in Total Commander
  and it installs it). Network Neighborhood has "UDF discs", a directory for
  each CD, DVD or BD drive, read and written without a driver. A rewritable
  disc is written when each copy, move or delete ends; on a write-once disc
  what is copied in waits, shown with the disc, until Enter on
  `COMMAND\BURN` records it as one session, as in Midnight Commander
  (`DISCARD`, `README`, `CLOSE\YES-CLOSE-THE-SESSION`).
- **A DVD+RW never formatted is formatted by `mkudf26` itself** (and by
  `udf-drive --format`): FORMAT UNIT 26h, which the drive finishes in the
  background while it writes, so nothing waits for it (2 min 46 s, surface
  check included, on a new disc). It refused before ("DVD+RW is not
  formatted").
- **32-bit Windows (`udf26.sys`) reads every session of a write-once disc**
  (DVD-R, DVD+R, BD-R, CD-R). Windows gives the size of the first session
  only, so the driver found the first session's allocation table and none of
  the files written later. It asks the drive where the recording ends and
  reads what lies past Windows' size itself (READ(10)). Tested on Windows 7
  and 10 (32-bit) with a DVD-R and a DVD+R of 24 and 25 sessions.
- **32-bit Windows (`udf26.sys`) writes a DVD-RW in restricted overwrite.**
  It never did: the driver measured the volume against the size of a packet
  instead of the track's, and mounted the disc read-only. A DVD-RW
  quick-formatted short of its end (as `mkudf26` leaves one that grows) is
  reported by Windows as one block long, so Windows' own UDF driver took it,
  read-only; the driver now asks the drive for the track's size. Such a disc is
  rewritten in place up to its next writable address and grown in order from
  there (the gap is filled with zeros first; what was never written reads as
  zeros), as `udf26fs` does. Tested on Windows 7 and 10 (32-bit) on the same
  DVD-RW that `mkudf26` formatted on Windows 10 (64-bit).
- **Write speed: the slowest the drive offers for the disc, whatever it is.**
  DVD and BD were refused when the slowest speed offered was above 4x; a drive
  that offers only fast speeds for a disc knows the disc takes them. A drive
  that reports no speeds is asked for 4x on DVD and BD, as before.

## 0.5.24 (December 2026)

- **The module for Linux 2.4 also builds and writes on 2.4.10** (SuSE 7.3).
- **Linux 2.4 reads a DVD-RW that was open when the drive was found**: that
  kernel takes the size of a disc once, and went on saying that it had 2 KB
  after it was closed, so it did not mount again read-only. The module reads
  such a disc by itself, and `udf-drive --reread` works there (SuSE 9.0 to 7.3).
- **`udf-drive --format` and `--blank` show how far the drive is** and about how
  long is left (a CD-RW is written whole: some ten minutes without a word).
- `udf-drive` and `mkudf26` wait for the module's packet device to leave the
  drive, and refuse to go on if it stays: taking the drive out of the kernel
  under it hung Linux 2.6.11 (SuSE 9.3).
- `mount -t udf26` lets go of the automatic mounts of the desktop of SuSE 9.x
  (subfs), as `mkudf26` does, and waits for a volume that is still closing.
- **Unmounted with the disc out**, `udf26fs` gives up after the five minutes it
  says. It began to wait again for each block, for hours, and kept looking at a
  drive that already held another disc, which slowed down who was using it. (It
  never wrote to that other disc: it knows its own.)
- Making the key of an encrypted medium on a quiet system with an old kernel
  says that it waits for randomness, and what to do; it looked hung.
  (`mkudf26 --low-entropy` is for automatic tests, never for real data.)
- The package compiles as many files at once as the memory allows: a machine
  with 512 MB and no swap (a small Raspberry Pi) hung while installing it.
- `udf26fs` writes to its log why it ended: unmounted, a signal, or an error of
  FUSE.
- **`udf26top` shows the drive's make, model and firmware** also when the drive
  came back under another name (a USB drive that was `/dev/sr0` and is
  `/dev/sr1`), and the name that it has now.
- `mkudf26` suggests a full format for a DVD-RW that does not hold what is
  written on it: writing a bad stretch again recovers some of them.
- **Fixed: a CD of several sessions could not be opened in a drive that gives a
  wrong size for it** (Samsung SE-506CB): `udf26fs`, `fsck.udf26`. What was
  written on it was right, and the Linux kernel read it.

## 0.5.23 (December 2026)

- **Windows 95 and 98 write rewritable optical discs**, in whole packets that
  are read back and compared, as the other drivers do.
- **The kernel module mounts a DVD-RW as `mkudf26` leaves it**: formatted
  quickly, with its session open, it is written in order past its formatted
  start, as `udf26fs` does; a closed one is opened again when a write needs it
  and closed at the unmount. Before, only `udf26fs` could use such a disc.
- **What cannot be written mounts read-only by itself** (`mount -t udf26` of a
  CD-ROM or a finished disc), without asking for `-o ro`.
- **Optical drives of the old IDE layer** (`/dev/hdX`, Linux before 2008 or
  so), known by the programs and by the module; read in a virtual machine, not
  written yet.
- **Debian 8, 7, 6, 5 and 4** (Linux 3.16 down to 2.6.18), 64-bit and 32-bit:
  the package, the kernel module and `udf26fs`, for the machines of those
  years. Their apt gets the repository in the format it knows.
- **Debian 3.1 and SuSE 9.1, 9.3, openSUSE 10.2 and 10.3** (Linux 2.6.4 to
  2.6.22, 32-bit): the kernel module and the tools, and `udf26fs` where there is
  a libfuse it takes. On SuSE, `install.sh` of the ISO builds them without a
  network, from that system's own discs.
- **Linux 2.4** (SuSE 9.0 to 8.0): the kernel module, rewritten for it
  (`kernel/linux24/`, on the same core), and the tools. Disks, images and
  encrypted media, and rewritable optical discs, written in whole packets by
  commands: the drivers of those kernels write none but DVD-RAM.
  `mount.udf26` tells the module that it may write, for an optical drive there
  can only be opened to read. The tools send their commands another way where
  the drive takes no SG_IO.
- **Fixed, `mkudf26`: it refused to format the disc of one drive when another
  drive's was mounted**, on systems that have no `by-id` names. It also has the
  automounter of SuSE 9 (subfs) let go of the disc.
- `mkudf26` reads back what it writes on a rewritable disc, and says so when a
  worn one does not hold it, instead of leaving a volume that does not mount.
- Kernel module: a packet that fails its verification is written again up to four
  times (once, until now), for worn spots of rewritable discs.
- `mount.udf26` attaches image files on systems whose loop devices know only the
  older calls, and detaches them after a mount that failed and after a remount.
- **Fixed, kernel module: an encrypted medium mounted read-only was open for
  writing inside** on kernels before 3.7.
- **Fixed, CD-R and CD-RW written by sessions**: from the second session on, the
  VAT did not always end where other systems look for it (a CD counts its
  packets from the start of the session), and Linux's own driver did not mount
  the disc. `udf26fs` always read it.
- Optical drives are known by their number, not by the name of their node
  (`/dev/scd0` in old systems).
- `udf26fs` encrypts and decrypts by itself where the kernel lends programs no
  AES-XTS (Linux before 2.6.38, or built without AF_ALG).
- **Fixed, the driver of 32-bit Windows**: a quick-formatted, closed DVD-RW,
  which it cannot write yet, is read-only from the start; writes past what was
  recorded failed one by one.
- **Fixed, kernel module: writes to an old DVD or BD drive could be dropped
  without an error.** Drives that say they are SCSI-1, on some controllers
  (virtio-scsi among them), are taken by the kernel for CD-ROM readers, and
  every write to them vanishes: the module's verification saw it and gave up.
  Now the packets are sent as commands. Reads larger than a USB bridge takes
  are repeated in pieces.

## 0.5.22 (December 2026)

- **Windows 95 and 98**: a driver of their own, `udf26.vxd`, with its
  installer (on the ISO, `setup.exe` picks it). Disks read and written, with
  long and 8.3 names; optical discs read only, for now. Tested in virtual
  machines with 98 SE and 95 OSR2, not yet on real ones, nor on ME. Limits:
  [docs/WINDOWS.md](docs/WINDOWS.md#windows-95-98-me).
- **Fixed, kernel module and the driver of 32-bit Windows**: when a volume
  filled up just as a file in many pieces needed another block for the list
  of them, what was written to that file last was lost and its space stayed
  taken by nobody. `fsck.udf26` gives that space back.
- Debian 9, 32-bit: the module builds, and `udf26fs` no longer answers "Stale
  file handle" there. Debian 11 and 10, 32-bit: tested.

## 0.5.21 (December 2026)

- **Fixed, kernel module: data loss.** Text added to a small file that
  `udf26fs` or Windows had written (kept inside its entry: up to about 1.8 KB with 2048-byte blocks),
  or a change through `mmap`, was lost or took the place of what was there.
  Files the module wrote itself were not affected. Update if you use
  `mount -t udf26`.
- Debian 11, 10 and 9, and kernels from 4.9 on: the module, and `udf26fs` with
  libfuse 3.2 or later (it was 3.12), or with 2.9 where there is no other.
- Windows 7, 64-bit: tested; the installer and the README say which two
  updates of Microsoft's it needs. Windows 10, 32-bit: the native driver,
  tested.
- Files whose size is set first and then filled (what Windows does when it
  copies) had one extent per piece written; now one for the whole. Windows 7's
  `chkdsk` refused files with many.
- Fixed, Windows 7: `udf26fs` and `mkudf26` could end with "Invalid argument"
  when asking the disk to write its cache.
- Fixed, `udf26fs`: it could hang while mounting, on systems with a glibc older than 2.33.

## 0.5.20 (December 2026)

- `fsck.udf26`: checks a UDF volume and repairs it. After a power cut, or a
  medium taken out while it was written, the volume mounts read-only; this
  puts it right and closes it. Lost descriptors, bitmaps, metadata mirror and
  counts are made again, names without a file removed, files without a name
  put in `/lost+found`. `--scan` reads the blocks in use and moves files out of
  what fails; `--list` shows the damaged zones. Tried with damage on purpose,
  power cuts at 210 points of the writing, a DVD+RW cut for real, and Windows'
  `chkdsk` afterwards. `fsck` runs it (`/sbin/fsck.udf26`).
- Windows: the right button on a drive (USB sticks too) offers to check and
  repair it, and to format it as UDF 2.60, 2.50 or 2.01. On Windows 11 under
  "Show more options".
- One ISO image with every version (`scripts/build-iso.sh`): `setup.exe` picks
  the installer for the Windows it runs on, `install.sh` the Debian package.
- Fixed, `udf26fs`: the volume was marked open on the medium only at the end
  of the first commit; a cut right then left a volume that looked closed and
  was not whole. It is marked first now. The kernel module always did.
- Fixed, `udf26fs`: a root directory that outgrew its entry could lose its
  names in a cut at that moment.
- `mkudf26` on a DVD-RW checks that the drive took the quick format, and says
  how to close the session (`udf-drive --close`): other drives may take an open
  one for a sequential disc.
- Fixed, Windows: formatting the same disk again failed ("did not confirm");
  `udf-inspect` could wait for minutes on a disk Windows had mounted, and any
  read error on a disk was taken for an unplugged one.

## 0.5.19 (December 2026)

- 32-bit Windows, XP SP3 and 7: the native driver writes rewritable optical
  discs: DVD+RW, DVD-RAM, BD-RE, fully formatted DVD-RW and CD-RW in fixed
  packets. Explorer copies to them as to any disk. What is written is
  gathered in memory into whole packets, read back from the disc and
  compared; the tray stays locked until the volume is closed, and "Eject"
  first writes everything. Tested on XP with a DVD+RW and a BD-RE in real
  drives on USB. Write-once discs and quick-formatted DVD-RW are still read
  only there.
- The same write speed rule as on Linux: the slowest the drive offers, on
  DVD and BD never above 4x; to allow more, `Speed` (a DWORD, Nx) in
  `HKLM\SYSTEM\CurrentControlSet\Services\udf26\Parameters`.
- Windows 10, 64-bit (1803): tested; the installer and `udf26fs` work as on
  Windows 11.
- No change on Linux.

## 0.5.18 (December 2026)

- 32-bit Windows, XP SP3 and 7: `udf26.sys`, a native file system driver
  (`windows/nt/`), with an installer (`udf26-VERSION-x86.exe`). Explorer and
  every program open UDF 2.01, 2.50 and 2.60: disks and USB sticks to read
  and write, optical discs to read (VAT and sparable ones too). Windows 11's
  `chkdsk` finds no problems in what it writes. A stick pulled out after a
  few idle seconds is clean; one pulled out while writing opens read-only.
- `mkudf26` on Windows 7: a partition never formatted before was left half
  done, without a message. It is finished now, and a device that does not
  confirm its writes is always reported.
- No change on Linux other than that message.

## 0.5.17 (December 2026)

- Fixed, kernel module: new files and directories had tag serial number 0
  instead of the volume's. Linux and Windows read them all the same, but
  Windows' `chkdsk` took them for leftovers: **do not run `chkdsk /f` on a
  volume written with the module of 0.5.16 or earlier**, it would drop those
  files. What this version writes passes `chkdsk`.
- Fixed, kernel module: the count of free metadata blocks could be short
  after the metadata partition grew on a volume Windows had written.
- `mkudf26`: formatting a disk Windows had formatted as UDF clears the
  anchor it leaves near the end (`chkdsk` reported a mismatch).
- Windows XP: the 32-bit tools (`mkudf26`, `udf-drive`, `udf-inspect`,
  `udf26top`) run there, with encryption.
- Debian and Ubuntu: `apt install udf26-tools` works too (it installs `udf26`).
- Kali: the package adds its repository by itself, as on Debian.

## 0.5.16 (December 2026)

- The kernel module builds on every Linux from 6.1 to 7.4, without gaps:
  tested on Linux 7.2 (Kali). New: 6.5 to 6.8 (Ubuntu 24.04), 6.15 and later,
  and the late 6.6 LTS releases, where it had stopped building.
- `scripts/check-kernels.sh`: finds the kernels that exist (kernel.org's, and
  what Debian, Ubuntu and Kali ship), gets their headers, builds the module
  against each and says what changed; `--timer` runs it every week. The
  result: docs/KERNELS.md.
- Module: `fsync` also writes the metadata the file depends on (its entry,
  its directories) before it returns.
- `mount.udf26` says so when the module is not there for the running kernel,
  or when the mount point does not exist.

## 0.5.15 (December 2026)

- Windows: a disk is only written when Windows gives up every volume on it:
  `mkudf26 C:`, the system's disk, or a disk with something open are refused,
  also with `--force`.
- Windows: every program takes `D:` (only `udf26fs` did: `mkudf26 D:`
  answered "Invalid argument").
- Windows: `mkudf26` formats disks with blocks of the disk's sector size (it
  used 2048, which Windows does not mount on a disk), and to their last
  sector (it waited forever there).
- README: downloads of the binaries.

## 0.5.14 (December 2026)

- Windows installer (64-bit; `scripts/build-win-installer.sh`, NSIS): the
  programs, PATH, Start menu, uninstaller, and WinFsp when it is missing or
  older. It refuses to touch anything while a disc is mounted.
- Windows `udf26fs`: unmounting (Ctrl+C or `-u`) warns not to remove the disc
  until it says so.
- `udf26top` on Windows: the same screen, over the named pipe
  `\\.\pipe\udf26fs.PID` (Windows 10 or later; `--once` anywhere).
- `udf26top`: what a commit had written already was still counted as waiting,
  so "BURST WR" stopped near 50 %; the ETA includes the verification.
- `udf26fs`: with `udf26top` open, unmounting could read freed memory (with
  `-o close`, during the whole closing of the session). Fixed.
- The last messages of `udf26fs` before it ends are no longer lost.

## 0.5.13 (December 2026)

- Windows `udf26fs`: directory listings showed size 0 for files nobody had
  opened since mounting (their inodes were not loaded); now loaded.
- Windows `udf26fs`: `-o verify`, `-o noverify`, `-o verify=onerror`, as on
  Linux; the unmount says how long each step took.
- Tested writing to a real drive from Windows 11 (USB DVD-RW drive): 64 MiB
  in 44 s with verification, 21 s with `verify=onerror`.

## 0.5.12 (December 2026)

- Verify after write: only the last 16 MiB of each burst (what may still be
  in the drive's buffer) is read with FUA; the rest with plain reads. On a
  Panasonic UJ260 with 64 KiB commands (USB 2 bridge) writing and verifying
  256 MiB went from 452 s to 218 s.
- `udf26fs -o verify=onerror`: no read-back until a write or flush fails,
  then every write for the rest of the mount. For new discs known to be
  good; a bad write the drive reports as done is not caught. Not the default.
- `udf26top`: the drive (vendor, model, firmware) and the UDF revision on
  the top line; `udf26top DEVICE|MOUNTPOINT` watches only that one.
- `UDF_MAX_XFER=N` (tests): at most N blocks per command.

## 0.5.11 (December 2026)

- `udf26top`: the speed line is cut at its panel's edge instead of
  running into the next one; shorter labels (`% BURST WR`, `% BURST VR`).

## 0.5.10 (December 2026)

- The RAM held for changes not yet on the medium is a tenth of the
  machine's memory, at least 512 MiB and at most 4 GiB (`-o cache=MB`
  still sets it).
- `udf26top`: speeds averaged over 4 seconds; the read speed is split
  into file reads and verification reads; a bar shows how much of the
  current burst has been read back and found right.

## 0.5.9 (December 2026)

- `mkfs.udf26` (a link to `mkudf26`): `mkfs -t udf26 DEVICE` works.
- Windows (built separately with `scripts/build-win.sh`, not in the
  Debian package yet): `udf26fs` on WinFsp, `mkudf26`, `udf-drive`,
  `udf-inspect`; see docs/WINDOWS.md.

## 0.5.8 (December 2026)

- DVD-RW in sequential mode (written once, like a DVD-R): `mkudf26` says
  so and quick-formats it to restricted overwrite (FORMAT UNIT 15h, about
  a minute), the kernel reads the disc anew, and the file system is made;
  before, it was refused with a hint to format it elsewhere.
  `udf-drive --format` does the same; `udf-drive --blank` also takes a
  DVD-RW (a minimal blank leaves it sequential).
- Waiting for a drive tolerates "medium not present" for up to three
  minutes and unit attentions: some drives (a USB Slimtype ES1) say there
  is no disc while they format one.

## 0.5.7 (December 2026)

- Optical drives: commands as large as the host adapter takes for SG_IO
  (the queue's hardware limit, 1 MiB behind most USB bridges) instead of
  the kernel's smaller limit for its own requests (128 KiB): the
  verification after writing, a FUA read that waits for the disc to come
  round once per command, nearly doubles. A BD-RE DL at 2x: 1.36 MB/s
  overall before, 2.0 MB/s now (0.9 MB/s with the factory spare areas).
- Command sizes are powers of two, halved when a drive refuses: they stay
  on whole ECC blocks (a DVD+RW read in pieces that are not was measured
  2.6 times slower).
- Measured speeds in docs/DAMAGED_ZONES.md.

## 0.5.6 (December 2026)

- BD-RE with spare areas (the drive's defect table, the factory format):
  `udf-drive` shows them, and `mkudf26` and `udf-drive --format` say so and
  remove them (a quick format 31h). With them the drive verifies every
  write itself, at half the speed, on top of the driver's verification
  (measured: about 0.9 MB/s at 2x instead of about 2).
- After a format, blank, close or reopen the kernel is made to read the
  disc anew (its size and, after a format 31h, the place of every block):
  the SCSI device is removed and its host scanned again, without
  ejecting. When it cannot be (not root) the disc is ejected and you are
  asked to put it back; `--noeject` prevents that. `udf-drive --reread`
  does it alone. `udf-drive` no longer formats a mounted disc.
- README: a screenshot of `udf26top`.

## 0.5.5 (December 2026)

- `udf26top`: watches the drivers live, as `btop` does. For every
  `udf26fs` mount and every packet device of the module: the medium and
  whether the disc is there or gone, the write and read speed with a
  graph, what is waiting to be written, how much of the burst is done and
  its ETA, the cache (dirty, being committed, RAM, spill file, read
  cache), the busiest commands with their rate, every error counter and
  the driver's messages in colour. `--once` prints it as plain text.
- `udf26fs` answers udf26top on the abstract Unix socket
  `@udf26fs.<pid>` (root, its user and the mount's owner only) and keeps
  its last messages; they still go where they went (`-o log=`).
- The module: `/sys/class/pktwrite/stats`, every packet device's counters
  as key=value.

## 0.5.4 (December 2026)

- Debian 12 (Linux 6.1) as well as Debian 13 (6.12), 32-bit (i386) as well
  as 64-bit: the `udf26` module builds on 6.1 to 6.4 and on 6.9 or later
  (`kernel/udf26_compat.h` names once what moved in the VFS and the block
  layer; 6.5 to 6.8 are refused at build time). On 32-bit kernels its
  64-bit divisions go through `div_u64` and an inode number is the block
  the entry is in, as for the in-tree `udf`.
- Tested in Debian 12 i386 and amd64 virtual machines (module, udf26fs,
  mkudf26, the mount helper, resilience on images, unit tests); the
  package recommends the i386 kernel headers too.
- Unit tests build on 32-bit systems.

## 0.5.3 (December 2026)

- The `udf26` module survives a disc taken out or a drive unplugged while
  it writes: its packet layer releases the drive, keeps every packet not
  yet confirmed and waits for the same disc (recognized by its primary
  volume descriptor) at its path or in any optical drive, then writes them
  again and goes on; reads that fail meanwhile wait too. A fill-in read
  that fails because the disc went is never written as zeros, and packets
  are let go only after the drive confirmed and read them back.
  `udf26.pkt_wait_medium=S` (default 3600, 0 no limit); six looks at least.
- A mount puts the packet layer on every rewritable disc, also DVD+RW,
  DVD-RAM and BD-RE (gathered, verified, waited for).
- The module opens the drive once it is ready and reads the disc's size
  again when the cdrom layer took its 1 GB default (a disc looked at while
  the drive was becoming ready, after a format or with the tray just closed).
- udf26fs, write-once discs back after going away in the middle of a write:
  the blocks the drive recorded meanwhile are read back and compared with
  what was being written; right, they count as written and work goes on
  from the drive's next writable address; wrong, they are handled as damage
  (nothing is written over them). A quick-formatted DVD-RW takes the new
  address and writes them again.
- A module mount on a packet device shows its drive as `udf26:/dev/srN`:
  systemd no longer unmounts it when the disc is taken out.
- `mount -o remount,rw DIR` (and other remounts) of a udf26 mount: the
  helper passes it to the module instead of trying to mount again.
- tests: t15_kmod_resilience (real drive: tray opened mid-write on a plain
  and an encrypted disc, drive unplugged; all read back by udf26fs).

## 0.5.2 (December 2026)

- udf26fs survives a disc taken out or a drive unplugged while writing: the
  drive is released (its tray opens), everything not yet written stays in
  RAM, and the same disc is looked for every two seconds at its path and in
  every optical drive, recognized by a fingerprint of its primary volume
  descriptor (decrypted, on an encrypted disc). It goes on where it was; a
  commit the disc went away in is written again whole (what the drive's own
  buffer held went with it). Another disc is not taken. Writes wait
  `-o wait_medium=S` (default an hour, 0 no limit), an application's read
  two minutes. Tested on images (plain and encrypted) and on a real drive
  with its tray forced open in the middle of a 400 MB write.
- Nothing is given up on time alone: a medium that went away, a failing
  commit and unmounting all need six real attempts as well as the time
  (whichever comes last; after a suspend or hibernation the time may pass
  with no attempt made); past the time the last looks are 20 s apart.
- The FUSE mount is named `udf26:/dev/srN`: systemd no longer unmounts it
  when the disc goes away.
- A drive becoming ready (a disc just put in) or background-formatting a
  DVD+RW is waited for, at open and on every command; unmounting does not
  give up on a drive that is only not ready yet.
- `sudo udf26fs`: the mount is open to every user (`allow_other`; the
  kernel still checks permissions) and files with no owner recorded belong
  to the user who ran sudo.
- mkudf26: `-L` for the label, as in other `mkfs.*` programs.

## 0.5.1 (December 2026)

- udf26fs: writers stay throttled while commits fail; after two minutes of
  a failing medium with the staging area full they get its error (a damaged
  DVD+RW had filled 3.8 GB of RAM on a 2 GB machine).
- Package: a kernel the module does not build for yet (Debian 12's 6.1) no
  longer stops the installation; man pages for every program.

## 0.5.0 (December 2026)

- The `udf26` module writes a DVD-RW in restricted overwrite: its own packet
  layer (`kernel/pktwrite.c`, inside `udf26.ko`, written for this project)
  gathers writes into whole packets, fills them in from the disc and writes
  each in one command; `mount -t udf26 /dev/sr0` sets it up and removes it
  at unmount. SYNCHRONIZE CACHE is sent as an MMC command (a block-layer
  flush never reaches an sr drive). Tested on a real DVD-RW and a CD-RW in
  fixed packets.
- The packet layer reads written packets back from the disc and compares
  them; a packet that fails is written once more (`udf26.pkt_verify=0`
  turns this off).
- A CD-RW formatted in fixed packets selects fixed-packet recording each
  time it is opened for writing (drives forget it after a reset).
- Encryption, step 1: LUKS2 on the module's packet device, a UDF volume
  inside; tested on a real DVD-RW, any Linux opens the disc with
  `cryptsetup` and reads it with the in-tree `udf` (`docs/ENCRYPTION.md`).
  Native encryption planned.
- **Native encryption, LUKS2-compatible**: `mkudf26 --encrypt` and
  `udf26fs` (passphrase at the terminal or `-o keyfile=`). The UDF volume
  goes inside a LUKS2 container (AES-256-XTS, Argon2id); decryption sits at
  the bottom of the device layer, so optical discs keep packets,
  verification, damaged zones and read turns. cryptsetup opens our discs
  and udf26fs opens cryptsetup's; tested on images and a real DVD-RW.
  SHA-256, PBKDF2, BLAKE2b, Argon2id and the LUKS2 header are our own
  portable C; AES-XTS comes from the kernel (AF_ALG).
- Encrypted media in the kernel module: `udf26-unlock` opens the header in
  userspace and hands the volume key to the module in a logon key; the
  module decrypts with the kernel's xts(aes) above its packet layer
  (DVD-RW and CD-RW verified packet by packet, DVD+RW/BD-RE in ECC blocks,
  disks and loop devices in place). Tested on images, a DVD-RW and a CD-RW.
- Encrypted write-once volumes (`mkudf26 -w --encrypt`, VAT inside the
  encryption) in udf26fs; tested on images, a real BD-R and a DVD-R, read
  back by cryptsetup + the in-tree udf and the module once closed.
- One mount: `/sbin/mount.udf26` (a link to udf26-unlock) is what
  `mount -t udf26` runs: asks for the passphrase of an encrypted medium
  (terminal, or systemd-ask-password at boot), attaches image files to a
  loop device, and mounts anything else directly; fstab lines work.
- Encrypted media always get 2048-byte blocks (hard disks too).
- `mkudf26 --plain`: format without encryption a medium that is encrypted.

## 0.4.0 (December 2026)

The `udf26` kernel module, damaged areas on rewritable discs, and every kind
of optical disc tested on real drives.

**Kernel module `udf26`** (experimental; GPL-2.0-or-later, see `kernel/COPYING`)

- Registers its own file system type, `mount -t udf26`, next to the in-tree
  `udf`.
- Reads UDF 2.01, 2.50 and 2.60: metadata partitions and their mirror,
  write-once volumes (VAT), multi-session discs, sparable partitions.
- Writes disks, USB sticks, image files and DVD+RW, BD-RE and DVD-RAM:
  files (holes, files of any size with allocation extent descriptors),
  directories, hard and symbolic links, renames, truncation, permissions and
  times; the metadata partition grows on demand; the volume is marked open
  while mounted and closed on unmount.
- Mounts read-only, and says why, what it cannot write yet: write-once
  volumes, sparable partitions, a duplicate metadata mirror, a volume left
  open by a crash, DVD-RW in restricted overwrite.
- A portable C89 core (`kernel/core/`, no kernel API) and per-kernel glue,
  so that it can be carried back to old kernels (2.4, 2.6).
- Tested on Linux 6.12 (Debian 13): what it writes is read the same by the
  module, by `udf26fs` and by the in-tree `udf`; `udfinfo` finds the volume
  closed with the free space `df` showed.

**Optical discs**

- Tested on real drives: BD-RE, BD-R, DVD-RW, DVD-R, DVD+RW, DVD+R,
  DVD-RAM, CD-R, CD-RW (written once, or formatted in fixed packets).
- CD-R and CD-RW written in fixed packets of 32 blocks; `udf-drive --blank`,
  `udf-drive --format`.
- Sparable partitions (`mkudf26 --sparable`), with spare packets for writes
  that fail.
- Real free space on write-once discs; a third anchor on optical media.
- Write speed: the slowest the drive offers for the disc, never above 4x on
  DVD and BD unless told (`-o speed=N`, `-o improve`).
- Files read at the same time take turns at the drive, so that the head
  does not jump between them.

**Damaged areas**

- Writes are verified (FUA) on optical discs; data written to an area that
  fails is moved elsewhere, and the area is recorded in the volume's
  Non-Allocatable Space Stream, so no driver sends the drive back there.
- `mkudf26` tests the surface of a rewritable disc and sets damaged
  stretches aside; it keeps room to relocate.
- A read that fails with a medium error is tried again block by block at
  the disc's base speed; blocks that never come back are not tried again
  during the mount.
- `udf-drive --format-full` for a DVD-RW whose quick format cannot step
  around damage.

**Fixes**

- Concurrent reads of the same block wait for each other instead of
  reading twice.
- An unreadable block that completes a write unit is treated as damage, not
  as a failed commit.

## 0.3.0 (December 2026)

First public release: `udf26fs` (FUSE, UDF 2.01/2.50/2.60 read-write),
`mkudf26`, `udf-inspect`, `udf-drive`.
