udf2.6-tools for MS-DOS
=======================

UDF26.EXE reads and writes UDF discs (CD, DVD and BD, rewritable and
write-once) and image files, on MS-DOS 6.22, the DOS of Windows 95, 98 and
ME, and FreeDOS: a 486 or newer with 8 MB of memory.

Copy this folder to the hard disk (C:\UDF26, say) and run it there.
CWSDPMI.EXE must stay beside UDF26.EXE. No MSCDEX and no CD-ROM driver are
needed: UDF26 speaks to ATAPI drives on the IDE channels through their
ports; other drives (SCSI, USB) through an ASPI manager in CONFIG.SYS.

  UDF26 drives                     the drives found
  UDF26 info IDE1:                 what the disc in that drive is
  UDF26 ls IDE1:\                  list (-l -R); cat, cp, add, mkdir, rm, mv, df
  UDF26 cp C:\FILE.TXT IDE1:\      copy to the disc (changes are written when
                                   the command ends)
  UDF26 add C:\DIR IDE1:\          a folder with all in it (a new session on
                                   a CD-R, DVD-R, DVD+R or BD-R)
  UDF26 format -l LABEL IDE1:      format the disc (ERASES IT); a blank
                                   write-once disc is left ready for sessions
  UDF26 format -l LABEL DISC.IMG 8192   make an image of 8192 blocks
  UDF26 ls DISC.IMG:\              an image works like a drive

Drives: IDE0:\ to IDE3:\ (first or second channel, master or slave),
ASPI0:\ and on (an ASPI manager), or ::\ for the drive in %UDF26_DEVICE%
(SET UDF26_DEVICE=IDE1); with none given, the first drive found.
UDF26 alone prints every command.

CWSDPMI.EXE, the DPMI host, is by Charles W. Sandmann (free software,
distributed unmodified; its source: http://sandmann.dotster.com/cwsdpmi/).
UDF26.EXE: GNU GPL version 3 or later (LICENSE.txt on this disc, the source
in LINUX).
