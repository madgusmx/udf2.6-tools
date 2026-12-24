# udf26 for Android

An app that reads and writes UDF discs in a USB optical drive (BD, DVD, CD) without root and
without the kernel mounting anything: it speaks to the drive itself over USB host (bulk-only
mass storage, MMC commands), with the same engine as udf26fs, built with the NDK for ARM and
x86 (32 and 64 bits) in one APK. It also reads ISO 9660 discs, and image files (.iso, .udf)
from the device's storage.

Other apps (file managers such as Total Commander, players, the system file picker) see each
mounted disc or image as a storage location, through a DocumentsProvider.

## What to know

- **ISO 9660 is read only.** Joliet and Rock Ridge are read (Rock Ridge first: it keeps the
  names and links as made on Unix), and so are deep folders, files over 4 GB in several extents,
  and the last session of a multisession disc.
- **Names on ISO 9660 discs.** Joliet names are UTF-16 and need nothing. Plain and Rock Ridge
  names are bytes in whatever code page the disc was made with: by default they are read as
  UTF-8 when they are valid UTF-8, and as Windows-1252 (a superset of ISO-8859-1) when not. If a
  disc shows wrong letters, choose its code page with **Names** (UTF-8, UTF-16 BE/LE,
  Windows-1252, ISO-8859-1, ISO-8859-15, DOS CP437, DOS CP850). UDF names need no choice.
- **Links.** Symbolic links (UDF, and Rock Ridge on ISO 9660) are followed, to files and to
  folders, through other links, with `..`; a loop or a broken link shows as broken (🔗 ✗) and is
  left out of what other apps see. Hard links are two names for one file. On a writable UDF disc
  the app makes, renames and removes both kinds. **An absolute link (`/a/b`) is taken from the
  root of the disc**: on Android there is no other root to follow it to. On Linux the same link
  points into the computer's own folders.
- **New files have no owner** (written as "unspecified"), so every system reads them.
- **Unmount before unplugging**, or the last changes may not be on the disc.
