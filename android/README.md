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
- **Encrypted discs and images (LUKS2)**, made by `mkudf26 --encrypt` or by `cryptsetup
  luksFormat --sector-size 2048`: the app asks for the passphrase, reads and writes them, and
  Linux opens what it wrote with `cryptsetup open`. The passphrase is not kept. Unlocking takes
  as much memory as the disc was made with (1 GiB by default): on a 2 GB phone Android closes
  other apps to make room, and it takes a few seconds more.
- **Speed**: reading as fast as the drive goes (about 10 MB/s on a BD drive over USB 2); writing
  an optical disc is slower, as every write is read back and checked (1.5 MB/s on a BD-RE at
  its slowest speed).
- **Memory**: what is not on the disc yet waits in RAM (a tenth of the phone's memory, at
  least 128 MB), then in the app's cache folder.
- **New files have no owner** (written as "unspecified"), so every system reads them.
- **Reading, repairing and mounting read-only are free. Writing**, formatting and encrypted
  discs (also opening one) are free in the APK built from this source; in the Google Play
  version they come with a one-time purchase, kept with the Google account.
  The Google Play version needs Android 6 or later (Google's purchase library); this one,
  Android 5.
- **New image** makes a UDF 2.60 image file (plain or encrypted) where you choose, and opens it
  like a disc: no drive needed. Images can be anywhere the system file picker reaches
  (Download, an SD card, other apps' storage).
- **Format** (plain or encrypted) a BD-RE, DVD-RW, DVD+RW, CD-RW, DVD-RAM or an image file as
  UDF 2.60: the label is optional; ticking **Encrypt** asks for the passphrase twice (LUKS2, the
  memory it needs is chosen from the phone's RAM). It erases everything on the disc. A BD-RE
  takes about 7 minutes (the surface is checked), a DVD-RW under a minute, a CD-RW 3 minutes.
- **Unmount before unplugging**: Unmount first writes everything still waiting in memory, and
  says **Safe to unplug** when it is all on the disc. If that write fails, the disc stays
  mounted: nothing is lost, try again. The line above the status shows what is still to be
  written, how fast, about how long, and how much was read back and checked.
- **A DVD-RW written in order** (quick format) keeps its session open: only udf26 reads it like
  that. Unmount asks whether to **close** it (a minute or two): closed, Windows, macOS and Linux
  read it too, and it can still be written later.
- **A write-once disc** (BD-R, DVD-R, DVD+R, CD-R; a blank one is formatted as any other) is
  written after what is already on it, and nothing on it is ever rewritten.
  What you add stays in an open session that only udf26 reads: answer **close** when Unmount
  asks, and other computers see it too. It still takes more data later (a new session; on a
  BD-R that costs nothing, on a DVD-R about 56 MB the first time and 12 MB after). An encrypted
  one asks for its passphrase as any other disc.
- **Advanced Settings** (a button in the bar): what udf26fs and mkudf26 take on a computer's
  command line: write speed (also "up to 8x"), checking writes, closing the session at unmount,
  how soon changes are written, memory for them, always read-only; for a format the UDF
  revision, a second copy of the metadata, a sparable partition, the surface test, the memory
  of the encryption, and the volume name and Encrypt to start with. Nobody has to change them.
  They are **Global**, or of a **kind of disc**: its media ID, which its maker records on every
  disc of a spindle (as "RITEK BR3"); a disc whose media ID has settings of its own takes them,
  and Global for the rest. A faster speed, or checking writes only after a failure, is kept
  only once a disc is written with it without a failed write: otherwise it goes back by itself.
- **Leaving the app while a disc is mounted**: udf26 shows a notification ("udf26: 1 mounted")
  for as long as anything is mounted, formatted or repaired, so that Android keeps it running
  while it is not on screen; allow its notifications when asked (Android 13 and later) to see
  it. Some phones end background apps anyway, whatever the app does: on **Xiaomi** (MIUI,
  HyperOS) open Settings → Apps → udf26 and set **Autostart** on and **Battery saver** to
  **No restrictions**; other makers (Huawei, Samsung, OnePlus, Oppo, Vivo) have similar
  battery settings for an app. Otherwise the phone may close udf26 in the middle of a write:
  the disc then opens read-only the next time and the app offers to repair it.
- **A disc unplugged while it was being written** opens read-only, and the app offers to
  **repair** it (fsck.udf26, a few seconds). Two seconds after the last write the disc is
  marked clean again, so unplugging once the line says everything is on the disc needs no
  repair.
- **Bliss OS / Android-x86**: its kernel can mount a disc in a USB optical drive by itself, and
  then System UI may keep stopping (an Android bug in its storage notification, seen with a UDF
  CD-RW), which also hides udf26's USB permission dialog. Eject that disc in Settings → Storage
  (the drive stays connected), then open udf26.
