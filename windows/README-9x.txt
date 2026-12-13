udf2.6-tools for Windows 95, 98 and ME
======================================

udf26.vxd is a file system driver: Windows then opens UDF 2.01, 2.50 and
2.60 as any other disk, in Explorer, in every program and in MS-DOS windows,
with long names and with short ones (8.3).

  Hard disks, removable disks:     read and write
  DVD, CD and BD, in any drive
  that Windows sees as a CD-ROM:   read

Restart Windows after installing it. Nothing else to do.

What is written reaches the disk some seconds later. Before taking a disk
out, wait for that; before switching off, shut Windows down. A volume that
lost power in the middle of a write opens read-only, until it is checked
and repaired (fsck.udf26, on Windows XP or later, or on Linux).

Limits:

- Files up to 4 GB less one byte, as everything in these systems.
- Hard disks that work in "MS-DOS compatibility mode" (Control Panel, System,
  Performance says so): Windows itself refuses partitions without a FAT.
  They need the Windows drivers of their controller.
- USB sticks need a driver for USB storage, that 95 and 98 do not bring.
- This version does not format; do it on Windows XP or later, or on Linux.

This is new software: keep another copy of what matters to you.

Free software, GNU GPL version 3 or later (LICENSE.txt), with no warranty.
Source: https://github.com/madgusmx/udf2.6-tools
