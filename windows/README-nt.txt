udf2.6-tools for 32-bit Windows (XP SP3, 7)
===========================================

udf26.sys is a file system driver: Windows then opens UDF 2.01, 2.50 and
2.60 as any other disk, in Explorer and in every program.

  Hard disks, USB sticks:          read and write
  DVD+RW, DVD-RAM, BD-RE:          read and write
  DVD-RW, CD-RW:                   read; write if fully formatted
  Write-once discs (-R), images:   read

Put the stick or the disc in and use it. Take a stick out with "Safely
remove hardware", or after some seconds without writing to it. A volume that
was pulled out or lost power in the middle of a write opens read-only.

A rewritable disc is written some seconds after you copy to it, then read
back and compared; meanwhile its tray is locked. To take it out use "Eject"
in Explorer, or wait until the drive goes quiet and press its button.

Discs are written at the slowest speed the drive offers, and a DVD or BD
never above 4x: some drives take a disc for faster than it is and ruin it. A
disc that cannot be written that slowly opens read-only. To allow, say, 6x:

  reg add HKLM\SYSTEM\CurrentControlSet\Services\udf26\Parameters /v Speed /t REG_DWORD /d 6

and put the disc in again.

To format, in "udf26 command prompt" (Start menu):

  mkudf26 -L MYDISK E:     format E: as UDF 2.60 (ERASES it)
  fsck.udf26 E:            check it, and repair it (after a power cut)
  udf-inspect E:           what is in it
  udf-drive D:             what an optical drive and its disc are

The right button on a drive also has "Check and repair UDF" and "Format as
UDF" (2.60, 2.50 or 2.01).

A disc that was already open in Windows before installing: take it out and
put it in again.

This is new software: keep another copy of what matters to you.

Free software, GNU GPL version 3 or later (LICENSE.txt), with no warranty.
Source: https://github.com/madgusmx/udf2.6-tools
