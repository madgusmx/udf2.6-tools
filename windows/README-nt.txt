udf2.6-tools for 32-bit Windows (XP SP3, 7)
===========================================

udf26.sys is a file system driver: Windows then opens UDF 2.01, 2.50 and
2.60 as any other disk, in Explorer and in every program.

  Hard disks, USB sticks:          read and write
  DVD, BD (and their images):      read

Put the stick or the disc in and use it. Take a stick out with "Safely
remove hardware", or after some seconds without writing to it. A volume that
was pulled out or lost power in the middle of a write opens read-only.

To format, in "udf26 command prompt" (Start menu):

  mkudf26 -L MYDISK E:     format E: as UDF 2.60 (ERASES it)
  udf-inspect E:           what is in it
  udf-drive D:             what an optical drive and its disc are

A disc that was already open in Windows before installing: take it out and
put it in again.

This is new software: keep another copy of what matters to you.

Free software, GNU GPL version 3 or later (LICENSE.txt), with no warranty.
Source: https://github.com/madgusmx/udf2.6-tools
