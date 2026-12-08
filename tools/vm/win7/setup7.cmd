@echo off
rem setup7.cmd - first logon of a Windows 7 test VM (run by autounattend.xml
rem from the helper CD, as the auto-logged administrator). Installs the
rem VirtIO serial driver and the QEMU guest agent from virtio-win 0.1.173 (the
rem last with Windows 7 drivers), so Proxmox can run commands in the guest
rem (qm guest exec), keeps the VM awake, and stops Windows Update from
rem restarting it. Log: C:\setup7.log; C:\setup7.done when finished.
set LOG=C:\setup7.log
echo setup7 started %DATE% %TIME% > %LOG%
if /i "%PROCESSOR_ARCHITECTURE%"=="AMD64" (set VA=amd64& set GA=qemu-ga-x86_64.msi) else (set VA=x86& set GA=qemu-ga-i386.msi)
set VIO=
for %%d in (D E F G H I J) do if exist %%d:\vioserial\w7\%VA%\vioser.inf set VIO=%%d:
echo arch %VA%, virtio-win on %VIO% >> %LOG%
if "%VIO%"=="" goto novio

rem trust Red Hat's driver publisher certificate (no "install this device software?" prompt)
certutil -f -addstore TrustedPublisher %~dp0redhat.cer >> %LOG% 2>&1
pnputil -i -a %VIO%\vioserial\w7\%VA%\vioser.inf >> %LOG% 2>&1
msiexec /i %VIO%\guest-agent\%GA% /qn /norestart /l*v C:\qemu-ga.log
echo qemu-ga msiexec exit %ERRORLEVEL% >> %LOG%
sc config QEMU-GA start= auto >> %LOG% 2>&1
net start QEMU-GA >> %LOG% 2>&1
:novio

rem never sleep, never blank the screen, no password expiry, no automatic updates
powercfg -change -monitor-timeout-ac 0
powercfg -change -standby-timeout-ac 0
powercfg -change -hibernate-timeout-ac 0
wmic useraccount where name='User' set PasswordExpires=false >> %LOG% 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\WindowsUpdate\Auto Update" /v AUOptions /t REG_DWORD /d 1 /f >> %LOG% 2>&1
echo setup7 finished %DATE% %TIME% >> %LOG%
echo done > C:\setup7.done
