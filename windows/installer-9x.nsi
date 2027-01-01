; installer-9x.nsi - the installer for Windows 95, 98 and ME: the driver
; udf26.vxd. Built on Linux by scripts/build-9x-installer.sh (VERSION,
; VERSION4, DRIVER, OUTFILE, LICENSE). ANSI: these systems have no Unicode.
;
;   udf26-VERSION-9x.exe [/S [/D=C:\dir]]
;
; Exit codes: 1 cancelled; 2 could not; 3010 done (it always needs a restart).
Unicode false
SetCompressor /SOLID lzma
Name "udf2.6-tools ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES\udf26"
!define UNINST "Software\Microsoft\Windows\CurrentVersion\Uninstall\udf26"
!define VXD "System\CurrentControlSet\Services\VxD\UDF26"

!include "MUI2.nsh"
!include "WinVer.nsh"
!include "LogicLib.nsh"
!include "manuals.nsh"

VIProductVersion "${VERSION4}"
VIAddVersionKey "ProductName" "udf2.6-tools"
VIAddVersionKey "FileDescription" "udf2.6-tools installer (Windows 95, 98, ME)"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "GPL-3.0-or-later"

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "UDF 2.01, 2.50 and 2.60 in Windows itself: disks to read and write, optical discs to read.$\r$\n$\r$\nIt installs a file system driver, udf26.vxd, and then Windows has to be restarted."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${LICENSE}"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Spanish"

Function .onInit
    ${If} ${IsNT}
        MessageBox MB_OK|MB_ICONSTOP "This installer is for Windows 95, 98 and ME; take the one for your Windows." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
FunctionEnd

Section "udf2.6-tools"
    SetOutPath "$SYSDIR"
    ClearErrors
    File "${DRIVER}"
    ${If} ${Errors}
        MessageBox MB_OK|MB_ICONSTOP "udf26.vxd could not be written." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ; loaded with Windows
    WriteRegStr HKLM "${VXD}" "StaticVxD" "udf26.vxd"
    WriteRegBin HKLM "${VXD}" "Start" 00

    SetOutPath "$INSTDIR"
    File "/oname=README.txt" "README-9x.txt"
    File "/oname=LICENSE.txt" "${LICENSE}"
    WriteUninstaller "$INSTDIR\uninstall.exe"
    CreateDirectory "$SMPROGRAMS\udf2.6-tools"
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\Read me.lnk" "$INSTDIR\README.txt"
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\Uninstall.lnk" "$INSTDIR\uninstall.exe"
    !insertmacro MANUALS_INSTALL
    WriteRegStr HKLM "${UNINST}" "DisplayName" "udf2.6-tools ${VERSION}"
    WriteRegStr HKLM "${UNINST}" "UninstallString" '"$INSTDIR\uninstall.exe"'
    ; the registry to the disk now: many a Windows 98 hangs while it shuts down
    System::Call 'advapi32::RegFlushKey(i 0x80000002)'
    SetRebootFlag true
    SetErrorLevel 3010
SectionEnd

Section "Uninstall"
    DeleteRegKey HKLM "${VXD}"
    Delete /REBOOTOK "$SYSDIR\udf26.vxd"
    Delete "$SMPROGRAMS\udf2.6-tools\Read me.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Uninstall.lnk"
    !insertmacro MANUALS_UNINSTALL
    RMDir "$SMPROGRAMS\udf2.6-tools"
    Delete "$INSTDIR\README.txt"
    Delete "$INSTDIR\LICENSE.txt"
    Delete "$INSTDIR\uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegKey HKLM "${UNINST}"
    System::Call 'advapi32::RegFlushKey(i 0x80000002)'
    SetRebootFlag true
SectionEnd
