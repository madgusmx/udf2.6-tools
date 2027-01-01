udf2.6-tools @VERSION@ - all versions on one disc
=================================================

Reads and writes UDF 2.01, 2.50 and 2.60 (DVD-RW, DVD+RW, DVD-RAM, BD-RE,
USB sticks, disks), formats them, and repairs them after a power cut.

  Windows   run setup.exe: it picks the version for this Windows
  Linux     sudo sh install.sh   (or setup.sh: the same; old SuSE: as root, sh install.sh)

WIN64       Windows 7, 10 and 11, 64-bit (on WinFsp, inside the installer)
WIN64 NATIVE-UNTESTED   the same driver as WIN32, for x64: UNTESTED, not signed (see its README.txt)
WIN32       Windows XP SP3, 7 and 10, 32-bit (its own driver, not signed)
WIN9X       Windows 95, 98 and ME (its own driver)
DOS         MS-DOS 6.22, the DOS of Windows 9x, FreeDOS: UDF26.EXE (a 486 or newer,
            8 MB) reads and writes discs and images: see DOS\README.TXT
@VINTAGE@WIN64       not on this free disc: the 64-bit installer comes on the full one,
@VINTAGE@            for a donation of 5 to 15 USD (see Donations on the page below)
LINUX       Debian 3.1 and later and relatives: the package (apt brings
            what it needs to build from the network). SuSE 8.0 and later,
            openSUSE and others: install.sh builds it from the source, with
            the gcc, make and kernel-source of the system's own discs
            (SuSE 8.0: also gcc30)
LINUX/SUSE-NATIVE  SuSE 7.0 to 5.3 with their own kernel (Linux 2.2, 2.0):
            install.sh installs the package of the running kernel, with the
            udf26 module built for it (RPM, or .tar.gz with an install.sh);
            for another kernel, udf26-build-module builds the module
LINUX/SUSE-5.3, -6.1, -6.4, -7.0  the same systems with Linux 2.4 (k_retro24, also
            for a 486 without FPU) and udf26 for it (udf26-k24), by hand: rpm -U

Windows 7, 64-bit: to mount discs it needs two updates of Microsoft's, KB4490628
and then KB4474419; without them it only formats, checks and repairs. They
cannot be on this disc (they are Microsoft's): get them from
catalog.update.microsoft.com on another computer, and bring them along.

tools       in WIN64 and WIN32: the programs alone, to run without installing
MANUALS     the manuals of the Android app (over USB and over Wi-Fi / network),
            udf26d and udf26-remote, as PDF in 25 languages
            (udf26-manual-es.pdf, -en, -de, -ja...)

What has been tested where: https://github.com/madgusmx/udf2.6-tools

Copy this disc, give it away, and put it in the box: makers and sellers of
DVD and BD drives are welcome to ship it with them, on a disc or a stick,
as it is and at no charge. The license (LICENSE.txt, GNU GPL version 3 or
later) asks that the source goes along: it is in LINUX.

With no warranty: keep another copy of what matters to you.

WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
https://github.com/winfsp/winfsp
