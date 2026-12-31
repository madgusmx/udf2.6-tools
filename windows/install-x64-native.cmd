@echo off
rem install.cmd - udf26.sys for 64-bit Windows, UNTESTED: see README.txt.
rem   install.cmd          copy it and register it (starts with Windows)
rem   install.cmd remove   unregister it and delete it
setlocal
rem (from a 32-bit prompt System32 is redirected: Sysnative is the real one)
set SYS=%SystemRoot%\System32
if exist "%SystemRoot%\Sysnative\drivers" set SYS=%SystemRoot%\Sysnative
if /i "%~1"=="remove" goto remove
copy /y "%~dp0udf26.sys" "%SYS%\drivers\udf26.sys" >nul || goto fail
sc query udf26 >nul 2>&1
if errorlevel 1 (
    sc create udf26 type= filesys start= system error= normal binPath= System32\drivers\udf26.sys group= "File System" DisplayName= "UDF 2.60 file system (udf26, UNTESTED x64)" >nul || goto fail
) else (
    sc config udf26 start= system binPath= System32\drivers\udf26.sys >nul || goto fail
)
echo udf26.sys (UNTESTED, 64-bit) installed: restart Windows.
exit /b 0
:remove
sc stop udf26 >nul 2>&1
sc delete udf26 >nul 2>&1
del "%SYS%\drivers\udf26.sys" >nul 2>&1
echo udf26.sys removed: restart Windows.
exit /b 0
:fail
echo It could not be installed: run it as an administrator.
exit /b 2
