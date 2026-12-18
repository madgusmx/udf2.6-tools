; launcher.nsi - setup.exe at the root of the ISO (scripts/build-iso.sh): which
; Windows is this, and its installer started. One 32-bit ANSI program, that
; any Windows since 95 can run.
;
;   setup.exe [/S [/D=C:\dir]]     the options go on to the installer, its exit code comes back
Unicode false
ManifestSupportedOS all
RequestExecutionLevel admin
Name "udf2.6-tools ${VERSION}"
OutFile "${OUTFILE}"
SilentInstall silent
VIProductVersion "${VERSION4}"
VIAddVersionKey "ProductName" "udf2.6-tools"
VIAddVersionKey "FileDescription" "udf2.6-tools setup (any Windows)"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "GPL-3.0-or-later"
!include "x64.nsh"
!include "WinVer.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"

Var DIR
Section
    ${GetParameters} $R0
    StrCpy $DIR ""
    ${If} ${IsNativeARM64}
        StrCpy $1 "There is no udf2.6-tools for Windows on ARM yet."
    ${ElseIf} ${RunningX64}
        ${If} ${AtLeastWin7}
            StrCpy $DIR "WIN64"
        ${Else}
            StrCpy $1 "On 64-bit Windows, udf2.6-tools needs Windows 7 or later."
        ${EndIf}
    ${ElseIf} ${AtLeastWinXP}
        StrCpy $DIR "WIN32"
    ${ElseIfNot} ${IsNT}
        StrCpy $DIR "WIN9X"
    ${Else}
        StrCpy $1 "udf2.6-tools needs Windows XP or later, or Windows 95, 98 or ME."
    ${EndIf}
    ${If} $DIR != ""
        FindFirst $0 $2 "$EXEDIR\$DIR\udf26-*.exe"
        FindClose $0
        ${If} $2 != ""
            SetOutPath "$TEMP"                  ; the disc is not held
            ClearErrors
            ExecWait '"$EXEDIR\$DIR\$2" $R0' $0
            ${If} ${Errors}
                SetErrorLevel 2
            ${Else}
                SetErrorLevel $0
            ${EndIf}
            Return
        ${EndIf}
        ${If} $DIR == "WIN64"
            StrCpy $1 "This disc has no 64-bit installer: it comes on the full disc, for a donation of 5 to 15 USD (see Donations on the page below). On this disc: Windows XP, 7 and 10 32-bit, Windows 95 and 98, and Linux."
        ${Else}
            StrCpy $1 "The installer is not in $EXEDIR\$DIR."
        ${EndIf}
    ${EndIf}
    ${GetOptions} "$R0" "/S" $2
    ${If} ${Errors}
        MessageBox MB_OK|MB_ICONINFORMATION "$1$\r$\n$\r$\nhttps://github.com/madgusmx/udf2.6-tools"
    ${EndIf}
    SetErrorLevel 2
SectionEnd
