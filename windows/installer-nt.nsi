; installer-nt.nsi - the installer for 32-bit Windows (XP SP3 and later):
; the native driver udf26.sys and the programs. Built on Linux by
; scripts/build-nt-installer.sh (VERSION, VERSION4, BIN, DRIVER, OUTFILE, LICENSE).
;
;   udf26-VERSION-x86.exe [/S [/D=C:\dir]]
;
; Exit codes: 0 done; 1 cancelled; 2 could not; 3010 done, restart needed
; (an older udf26.sys was running: a file system driver stays until then).
Unicode true
ManifestSupportedOS all
RequestExecutionLevel admin
SetCompressor /SOLID lzma
Name "udf2.6-tools ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES\udf26"
!define UNINST "Software\Microsoft\Windows\CurrentVersion\Uninstall\udf26"

!include "MUI2.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "LogicLib.nsh"
!include "manuals.nsh"
!include "FileFunc.nsh"

VIProductVersion "${VERSION4}"
VIAddVersionKey "ProductName" "udf2.6-tools"
VIAddVersionKey "FileDescription" "udf2.6-tools installer (32-bit Windows)"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "GPL-3.0-or-later"

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "UDF 2.01, 2.50 and 2.60 in Windows itself: disks and USB sticks to read and write, optical discs to read.$\r$\n$\r$\nIt installs a file system driver, udf26.sys. It is not signed by Microsoft."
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

; The right button on a drive (Windows 11: under "Show more options")
LangString MENU_CHECK ${LANG_ENGLISH} "Check and repair UDF (udf26)..."
LangString MENU_CHECK ${LANG_SPANISH} "Revisar y reparar UDF (udf26)..."
LangString MENU_FORMAT ${LANG_ENGLISH} "Format as UDF (udf26)..."
LangString MENU_FORMAT ${LANG_SPANISH} "Formatear como UDF (udf26)..."
!define VERBS "Software\Classes\Drive\shell"
!macro MENU_VERB VERB TEXT
    WriteRegStr HKLM "${VERBS}\udf26.${VERB}" "" "${TEXT}"
    WriteRegStr HKLM "${VERBS}\udf26.${VERB}" "HasLUAShield" ""
    WriteRegStr HKLM "${VERBS}\udf26.${VERB}\command" "" '"$SYSDIR\cmd.exe" /c ""$INSTDIR\udf26-menu.cmd" ${VERB} "%1""'
!macroend

Function .onInit
    ${If} ${RunningX64}
        MessageBox MB_OK|MB_ICONSTOP "This installer is for 32-bit Windows; take the one for 64-bit Windows." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ${IfNot} ${AtLeastWinXP}
        MessageBox MB_OK|MB_ICONSTOP "Windows XP or later is needed." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
FunctionEnd

; The old driver's file goes aside: one in use can be renamed, not replaced.
!macro DRIVER_ASIDE
    ${If} ${FileExists} "$SYSDIR\drivers\udf26.sys"
        GetTempFileName $1 "$SYSDIR\drivers"
        Delete "$1"
        Rename "$SYSDIR\drivers\udf26.sys" "$1"
        Delete /REBOOTOK "$1"
    ${EndIf}
!macroend

Section "udf2.6-tools"
    ; is it running? (the exit code of XP's sc.exe does not tell)
    nsExec::Exec '"$SYSDIR\cmd.exe" /c $SYSDIR\sc.exe query udf26 | $SYSDIR\find.exe "RUNNING"'
    Pop $2
    !insertmacro DRIVER_ASIDE
    SetOutPath "$SYSDIR\drivers"
    ClearErrors
    File "${DRIVER}"
    ${If} ${Errors}
        MessageBox MB_OK|MB_ICONSTOP "udf26.sys could not be written." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    nsExec::ExecToLog '"$SYSDIR\sc.exe" create udf26 type= filesys start= system error= normal binPath= system32\drivers\udf26.sys group= "File System" DisplayName= "UDF 2.60 file system (udf26)"'
    Pop $0
    ${If} $0 != 0
        nsExec::ExecToLog '"$SYSDIR\sc.exe" config udf26 start= system binPath= system32\drivers\udf26.sys'
        Pop $0
    ${EndIf}
    ${If} $0 == 1072                    ; uninstalled and not restarted since: the service goes at the restart
        MessageBox MB_OK|MB_ICONEXCLAMATION "udf2.6-tools was uninstalled and Windows has not restarted since. Restart Windows, then run this installer again." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ${If} $0 != 0
        MessageBox MB_OK|MB_ICONSTOP "The driver could not be registered (sc.exe: $0)." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ${If} $2 == "0"
        SetRebootFlag true              ; the old one goes on until then
        DetailPrint "The new driver starts with the next restart"
    ${Else}
        nsExec::ExecToLog '"$SYSDIR\sc.exe" start udf26'
        Pop $0
        ${If} $0 != 0
            DetailPrint "The driver did not start (sc.exe: $0); it will with the next restart"
            SetRebootFlag true
        ${EndIf}
    ${EndIf}

    SetOutPath "$INSTDIR"
    File "${BIN}/mkudf26.exe"
    File "${BIN}/udf-drive.exe"
    File "${BIN}/udf-inspect.exe"
    File "${BIN}/fsck.udf26.exe"
    File "${BIN}/udf26-tools.exe"
    File "${BIN}/udf26-tc.zip"
    File "udf26-menu.cmd"
    !insertmacro MENU_VERB check "$(MENU_CHECK)"
    !insertmacro MENU_VERB format "$(MENU_FORMAT)"
    File "/oname=README.txt" "README-nt.txt"
    File "/oname=LICENSE.txt" "${LICENSE}"
    WriteUninstaller "$INSTDIR\uninstall.exe"
    SetShellVarContext all
    CreateDirectory "$SMPROGRAMS\udf2.6-tools"
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\udf26 command prompt.lnk" "$SYSDIR\cmd.exe" '/k cd /d "$INSTDIR" & type README.txt'
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\Read me.lnk" "$INSTDIR\README.txt"
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\Uninstall.lnk" "$INSTDIR\uninstall.exe"
    !insertmacro MANUALS_INSTALL

    WriteRegStr HKLM "${UNINST}" "DisplayName" "udf2.6-tools"
    WriteRegStr HKLM "${UNINST}" "DisplayVersion" "${VERSION}"
    WriteRegStr HKLM "${UNINST}" "Publisher" "madgusmx"
    WriteRegStr HKLM "${UNINST}" "URLInfoAbout" "https://github.com/madgusmx/udf2.6-tools"
    WriteRegStr HKLM "${UNINST}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "${UNINST}" "DisplayIcon" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "${UNINST}" "UninstallString" '"$INSTDIR\uninstall.exe"'
    WriteRegStr HKLM "${UNINST}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
    WriteRegDWORD HKLM "${UNINST}" "NoModify" 1
    WriteRegDWORD HKLM "${UNINST}" "NoRepair" 1
    ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
    WriteRegDWORD HKLM "${UNINST}" "EstimatedSize" $0
    ${If} ${RebootFlag}
        SetErrorLevel 3010
    ${EndIf}
SectionEnd

Section "Uninstall"
    ; the driver goes on until the restart, then it is no more
    nsExec::ExecToLog '"$SYSDIR\sc.exe" delete udf26'
    Pop $0
    !insertmacro DRIVER_ASIDE
    SetShellVarContext all
    Delete "$SMPROGRAMS\udf2.6-tools\udf26 command prompt.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Read me.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Uninstall.lnk"
    !insertmacro MANUALS_UNINSTALL
    RMDir "$SMPROGRAMS\udf2.6-tools"
    Delete "$INSTDIR\mkudf26.exe"
    Delete "$INSTDIR\udf-drive.exe"
    Delete "$INSTDIR\udf-inspect.exe"
    Delete "$INSTDIR\fsck.udf26.exe"
    Delete "$INSTDIR\udf26-tools.exe"
    Delete "$INSTDIR\udf26-tc.zip"
    Delete "$INSTDIR\udf26-menu.cmd"
    DeleteRegKey HKLM "${VERBS}\udf26.check"
    DeleteRegKey HKLM "${VERBS}\udf26.format"
    Delete "$INSTDIR\README.txt"
    Delete "$INSTDIR\LICENSE.txt"
    Delete "$INSTDIR\uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegKey HKLM "${UNINST}"
SectionEnd
