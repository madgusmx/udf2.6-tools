udf2.6-tools for 32-bit Windows (XP SP3, 7)
===========================================

udf26.sys is a file system driver: Windows then opens UDF 2.01, 2.50 and
2.60 as any other disk, in Explorer and in every program.

  Hard disks, USB sticks:          read and write
  DVD+RW, DVD-RAM, BD-RE:          read and write
  DVD-RW, CD-RW:                   read and write
  Write-once discs (-R), images:   read; write with udf26-tools (below)

Put the stick or the disc in and use it. Take a stick out with "Safely
remove hardware", or after some seconds without writing to it. A volume that
was pulled out or lost power in the middle of a write opens read-only.

A rewritable disc is written some seconds after you copy to it, then read
back and compared; meanwhile its tray is locked. To take it out use "Eject"
in Explorer, or wait until the drive goes quiet and press its button.

Discs are written at the slowest speed the drive offers for them: some
drives take a disc for faster than it is and ruin it. To write faster, up to
say 6x:

  reg add HKLM\SYSTEM\CurrentControlSet\Services\udf26\Parameters /v Speed /t REG_DWORD /d 6

and put the disc in again.

To format, in "udf26 command prompt" (Start menu):

  mkudf26 -L MYDISK E:     format E: as UDF 2.60 (ERASES it)
  fsck.udf26 E:            check it, and repair it (after a power cut)
  udf-inspect E:           what is in it
  udf-drive D:             what an optical drive and its disc are

udf26-tools reads and writes a disc or an image by itself, also a
write-once disc (BD-R, DVD-R, DVD+R, CD-R), where each command that changes
it adds one session:

  udf26-tools add C:\photos E:\      copy C:\photos into the disc in E:
  udf26-tools ls -l E:\photos         list
  udf26-tools cp -r E:\photos C:\tmp  copy out
  udf26-tools find E:\ -name *.jpg    find
  udf26-tools df E:                   free space
  udf26-tools info E:                 write-once or not
  udf26-tools                         every command (also mkdir, rm, mv, cat)

Close what is open on the disc first: Windows lets go of it while it is
written and opens it again after. An image is named as disc.img:\PATH.

Total Commander: udf26-tc.zip, here, is a plugin for it; open the zip in
Total Commander and it installs it. Then Network Neighborhood (\\\) has
"UDF discs", a directory for each CD, DVD or BD drive, read and written
without the driver. On a write-once disc what is copied in waits, shown with
the disc, until Enter on COMMAND\BURN records it as one session;
COMMAND\README (F3) tells the rest.

The right button on a drive also has "Check and repair UDF" and "Format as
UDF" (2.60, 2.50 or 2.01).

A disc that was already open in Windows before installing: take it out and
put it in again.

This is new software: keep another copy of what matters to you.

Free software, GNU GPL version 3 or later (LICENSE.txt), with no warranty.
Source: https://github.com/madgusmx/udf2.6-tools
