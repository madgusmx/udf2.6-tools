udf2.6-tools for Windows (64-bit: 7, 10, 11)
============================================

Reads and writes UDF 2.01, 2.50 and 2.60 on DVD-RW, DVD+RW, DVD-RAM, BD-RE,
USB sticks, disks and image files.

In "udf26 command prompt" (Start menu; it runs as administrator):

  mkudf26 -L MYDISC D:     format the disc in D: (ERASES it)
  udf26fs D:               mount it, on its own letter, to read and write
  udf26fs -u D:            unmount it, from another prompt (or Ctrl+C in the first)
  udf26top                 speed, what is left to write, errors, messages
  udf-drive D:             what the drive and the disc are

  fsck.udf26 D:            check it, and repair it (after a power cut)

Windows 7 mounts only with Microsoft's updates KB4490628 and then KB4474419
(SHA-256 signatures, which WinFsp's driver has): catalog.update.microsoft.com.
Formatting, checking and repairing work without them.

udf26-tools reads and writes a disc or an image by itself, without
mounting it (udf26-tools add C:\photos D:\, ls, cp, find, df, info...; with
no arguments it lists them). udf26-tc.zip is a plugin for Total Commander
(32 and 64-bit): open the zip in Total Commander and it installs it; then
Network Neighborhood (\\\) has "UDF discs". On a write-once disc what is
copied in waits until Enter on COMMAND\BURN records it as one session.

The right button on a drive also has "Check and repair UDF" and "Format as
UDF" (2.60, 2.50 or 2.01) (Windows 11: under "Show more options").

Everything is written when unmounting: do NOT take the disc out until
udf26fs says "the disc can be removed now".

Free software, GNU GPL version 3 or later (LICENSE.txt), with no warranty.
Source: https://github.com/madgusmx/udf2.6-tools

This program uses, and its installer carries:
WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
https://github.com/winfsp/winfsp
Uninstalling udf2.6-tools leaves WinFsp in place: other programs may use it.
