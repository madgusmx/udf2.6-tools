udf26.sys for 64-bit Windows - UNTESTED
=======================================

*** This driver has not been tried on any Windows yet. ***
*** Use it only on a machine you can repair, and keep  ***
*** backups of every disc you write with it.           ***

What it is: the same file system driver that 32-bit Windows (XP, 7, 10) use
from WIN32\, built for x64. It reads and writes UDF 2.60 (and 2.01, 2.50)
on disks, USB sticks and optical discs, rewritable and write-once.

The normal way on 64-bit Windows is still udf26fs, from WIN64\ (it runs on
WinFsp and needs no signed driver). This one is for whoever wants to try a
driver in the kernel instead.

Signing: it is not signed.
- Windows XP x64 and Server 2003 x64 load it as it is (they may warn once).
- Windows Vista, 7, 8, 10 and 11 (64-bit) refuse unsigned kernel drivers.
  It loads only with signature enforcement off: at each start, press F8
  (Windows 7) or Advanced startup > Startup Settings (10, 11) and choose
  "Disable driver signature enforcement". With Secure Boot on, that option
  may not be there.

To install, as an administrator, from this folder:

    install.cmd

It copies udf26.sys to %SystemRoot%\System32\drivers and registers it as a
file system that starts with Windows. Restart. To remove it:

    install.cmd remove

then restart. If Windows does not start because of it, start in Safe Mode
(it is not loaded there) and run "install.cmd remove".

When it loads it says "udf26: UNTESTED build (64-bit)" in the kernel debug
output (DebugView, or a kernel debugger).

Please tell how it went: https://www.cdrecord.net
