@echo off
rem udf26-menu.cmd check|format "X:\"  - what the right button on a drive runs
setlocal
set "WHAT=%~1"
set "DRV=%~d2"
set "HERE=%~dp0"
title udf26: %WHAT% %DRV%
if "%DRV%"=="" goto usage
if /i "%WHAT%"=="check" goto admin
if /i "%WHAT%"=="format" goto admin
:usage
echo usage: udf26-menu.cmd check^|format X:
goto end

rem Opening a drive takes an administrator
:admin
fltmc >nul 2>&1
if not errorlevel 1 goto %WHAT%
if "%~3"=="elevated" goto noadmin
powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -ArgumentList '%WHAT%','%DRV%','elevated' -Verb RunAs" >nul 2>&1
if not errorlevel 1 exit /b 0
:noadmin
echo This needs an administrator.
goto end

:check
"%HERE%fsck.udf26.exe" %DRV%
goto end

:format
if /i "%DRV%"=="%SystemDrive%" echo %DRV% is the drive Windows runs from.& goto end
vol %DRV% 2>nul
echo.
echo Everything on %DRV% will be ERASED, and it will be formatted as UDF.
echo.
set "SURE="
set /p "SURE=To go on, write the drive's letter (%DRV%): "
if /i "%SURE%"=="%DRV%" goto sure
if /i "%SURE%:"=="%DRV%" goto sure
echo Nothing was done.
goto end
:sure
echo.
echo   1  UDF 2.60   the newest: Windows Vista and later, Linux with udf2.6-tools
echo   2  UDF 2.50   the same, for programs or players that ask for it
echo   3  UDF 2.01   the most compatible: any Linux too, and older systems to read
echo.
set "REV="
set "N="
set /p "N=Version (Enter: 1): "
if not defined N set "N=1"
if "%N%"=="1" set "REV=2.60"
if "%N%"=="2" set "REV=2.50"
if "%N%"=="3" set "REV=2.01"
if not defined REV echo Nothing was done.& goto end
set "LABEL="
set /p "LABEL=Name for the disc (Enter: UDF26): "
if not defined LABEL set "LABEL=UDF26"
set "LABEL=%LABEL:"=%"
"%HERE%mkudf26.exe" -r %REV% -L "%LABEL%" %DRV%

:end
echo.
pause
