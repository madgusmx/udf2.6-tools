; installer.nsi - the Windows installer of udf2.6-tools, built on Linux by
; scripts/build-win-installer.sh (which gives VERSION, VERSION4, BIN, WINFSP,
; WINFSP_VERSION and OUTFILE).
;
;   udf26-VERSION-x64.exe            asks
;   udf26-VERSION-x64.exe /S [/D=C:\dir]   silent (/D last, without quotes)
;
; Exit codes: 0 done; 1 cancelled; 2 could not; 3010 done, restart needed.
;
; It carries the official WinFsp MSI, unmodified, and installs it when there is
; none or an older one. WinFsp stays when udf2.6-tools goes.
Unicode true
ManifestDPIAware true
ManifestSupportedOS all
RequestExecutionLevel admin
SetCompressor /SOLID lzma
Name "udf2.6-tools ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\udf26"
!define UNINST "Software\Microsoft\Windows\CurrentVersion\Uninstall\udf26"

!include "MUI2.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "LogicLib.nsh"
!include "manuals.nsh"
!include "WordFunc.nsh"
!include "FileFunc.nsh"

VIProductVersion "${VERSION4}"
VIAddVersionKey "ProductName" "udf2.6-tools"
VIAddVersionKey "FileDescription" "udf2.6-tools installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "GPL-3.0-or-later"

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "Reads and writes UDF 2.01, 2.50 and 2.60: DVD-RW, DVD+RW, BD-RE, USB sticks and disks.$\r$\n$\r$\nIt works on WinFsp, installed along if it is missing:$\r$\n$\r$\nWinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos$\r$\nhttps://github.com/winfsp/winfsp"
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
LangString W7_UPDATES ${LANG_ENGLISH} "This Windows 7 does not know SHA-256 signatures yet, and will not load WinFsp's driver: formatting, checking and repairing will work, mounting will not.$\r$\n$\r$\nInstall Microsoft's updates KB4490628 and then KB4474419 (catalog.update.microsoft.com), restart, and it will."
LangString W7_UPDATES ${LANG_SPANISH} "Este Windows 7 aún no conoce las firmas SHA-256 y no cargará el controlador de WinFsp: se podrá formatear, revisar y reparar, pero no montar.$\r$\n$\r$\nInstale las actualizaciones de Microsoft KB4490628 y después KB4474419 (catalog.update.microsoft.com), reinicie, y montará."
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

; A mounted disc: some udf26fs is running, perhaps with data not written yet
; (each has its pipe, \\.\pipe\udf26fs.PID). Never ended from here, nor WinFsp
; changed under it; the person unmounts it.
!macro NOT_MOUNTED
    FindFirst $0 $1 "\\.\pipe\udf26fs.*"
    FindClose $0
    ${If} $1 == ""
    ${AndIf} ${FileExists} "$INSTDIR\udf26fs.exe"  ; one older than the pipe: its file is in use
        ClearErrors
        FileOpen $0 "$INSTDIR\udf26fs.exe" a
        ${If} ${Errors}
            StrCpy $1 "in use"
        ${Else}
            FileClose $0
        ${EndIf}
    ${EndIf}
    ${If} $1 != ""
        MessageBox MB_OK|MB_ICONSTOP "A disc is mounted with udf26fs: unmount it first (udf26fs -u X:) and wait until it says that the disc can be removed." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
!macroend

Function .onInit
    ${IfNot} ${RunningX64}
        MessageBox MB_OK|MB_ICONSTOP "This installer is for 64-bit Windows." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ${IfNot} ${AtLeastWin7}
        MessageBox MB_OK|MB_ICONSTOP "Windows 7 or later is needed." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
    ; SHA-256 signatures on drivers came to Windows 7 with KB3033929 (its
    ; ci.dll), and are in every later one, KB4474419 among them
    ${If} ${IsWin7}
        ${DisableX64FSRedirection}
        ${GetFileVersion} "$SYSDIR\ci.dll" $0
        ${EnableX64FSRedirection}
        ${VersionCompare} "$0" "6.1.7601.18741" $1
        ${If} $1 = 2
            MessageBox MB_OK|MB_ICONEXCLAMATION "$(W7_UPDATES)" /SD IDOK
        ${EndIf}
    ${EndIf}
    SetRegView 64
    ${If} $INSTDIR == "$PROGRAMFILES64\udf26"       ; no /D: where it was last time
        ReadRegStr $0 HKLM "${UNINST}" "InstallLocation"
        ${If} $0 != ""
            StrCpy $INSTDIR $0
        ${EndIf}
    ${EndIf}
FunctionEnd

Section "WinFsp"
    !insertmacro NOT_MOUNTED
    ; the version there: that of its DLL
    SetRegView 32
    ReadRegStr $1 HKLM "SOFTWARE\WinFsp" "InstallDir"
    SetRegView 64
    StrCpy $2 ""
    ${If} $1 != ""
    ${AndIf} ${FileExists} "$1bin\winfsp-x64.dll"
        ${GetFileVersion} "$1bin\winfsp-x64.dll" $2
    ${EndIf}
    ${If} $2 != ""
        ${VersionCompare} "$2" "${WINFSP_VERSION}" $3        ; 2: older than ours
        ${If} $3 != 2
            DetailPrint "WinFsp $2 is installed: left as it is"
            Return
        ${EndIf}
    ${EndIf}
    DetailPrint "Installing WinFsp ${WINFSP_VERSION}..."
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File "/oname=winfsp.msi" "${WINFSP}"
    ExecWait '"$SYSDIR\msiexec.exe" /i "$PLUGINSDIR\winfsp.msi" /qn /norestart' $0
    ${If} $0 = 3010
        SetRebootFlag true
    ${ElseIf} $0 <> 0
        DetailPrint "WinFsp: msiexec ended with $0"
        MessageBox MB_OK|MB_ICONSTOP "WinFsp could not be installed (msiexec error $0). On Windows 7 it needs the updates KB4474419 and KB4490628." /SD IDOK
        SetErrorLevel 2
        Quit
    ${EndIf}
SectionEnd

Section "udf2.6-tools"
    SetOutPath "$INSTDIR"
    File "${BIN}/udf26fs.exe"
    File "${BIN}/mkudf26.exe"
    File "${BIN}/udf-drive.exe"
    File "${BIN}/udf-inspect.exe"
    File "${BIN}/fsck.udf26.exe"
    File "${BIN}/udf26-tools.exe"
    File "${BIN}/udf26-tc.zip"
    File "udf26-menu.cmd"
    !insertmacro MENU_VERB check "$(MENU_CHECK)"
    !insertmacro MENU_VERB format "$(MENU_FORMAT)"
    File "${BIN}/udf26top.exe"
    File "README.txt"
    File "path.ps1"
    File "/oname=LICENSE.txt" "${LICENSE}"
    WriteUninstaller "$INSTDIR\uninstall.exe"

    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\path.ps1" add "$INSTDIR"'
    Pop $0
    ${If} $0 != 0
        DetailPrint "PATH left as it was; the Start menu's prompt works without it"
    ${EndIf}
    SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=3000

    SetShellVarContext all
    CreateDirectory "$SMPROGRAMS\udf2.6-tools"
    SetOutPath "$INSTDIR"
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\udf26 command prompt.lnk" "$SYSDIR\cmd.exe" '/k cd /d "$INSTDIR" & type README.txt'
    ; taking the drive's letter needs an administrator: the shortcut's "run as" flag
    nsExec::ExecToLog `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "$$f='$SMPROGRAMS\udf2.6-tools\udf26 command prompt.lnk'; $$b=[IO.File]::ReadAllBytes($$f); $$b[21]=$$b[21] -bor 32; [IO.File]::WriteAllBytes($$f,$$b)"`
    Pop $0
    CreateShortCut "$SMPROGRAMS\udf2.6-tools\udf26top.lnk" "$INSTDIR\udf26top.exe"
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

Function un.onInit
    SetRegView 64
FunctionEnd

Section "Uninstall"
    !insertmacro NOT_MOUNTED
    nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\path.ps1" remove "$INSTDIR"'
    Pop $0
    SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=3000
    SetShellVarContext all
    Delete "$SMPROGRAMS\udf2.6-tools\udf26 command prompt.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\udf26top.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Read me.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Uninstall.lnk"
    !insertmacro MANUALS_UNINSTALL
    RMDir "$SMPROGRAMS\udf2.6-tools"
    ; only what was put there: the folder goes if nothing else is in it
    Delete "$INSTDIR\udf26fs.exe"
    Delete "$INSTDIR\mkudf26.exe"
    Delete "$INSTDIR\udf-drive.exe"
    Delete "$INSTDIR\udf-inspect.exe"
    Delete "$INSTDIR\fsck.udf26.exe"
    Delete "$INSTDIR\udf26-tools.exe"
    Delete "$INSTDIR\udf26-tc.zip"
    Delete "$INSTDIR\udf26-menu.cmd"
    DeleteRegKey HKLM "${VERBS}\udf26.check"
    DeleteRegKey HKLM "${VERBS}\udf26.format"
    Delete "$INSTDIR\udf26top.exe"
    Delete "$INSTDIR\README.txt"
    Delete "$INSTDIR\path.ps1"
    Delete "$INSTDIR\LICENSE.txt"
    Delete "$INSTDIR\uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegKey HKLM "${UNINST}"
    DetailPrint "WinFsp was left installed (Settings, Apps, WinFsp)"
SectionEnd
