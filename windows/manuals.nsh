; manuals.nsh - "Manuals" in the Start menu, for the three installers (installer.nsi, installer-nt.nsi,
; installer-9x.nsi). From the disc, the PDF of Windows' language is copied from its MANUALS folder (one
; copy on the disc for every installer; English when that language has none); an installer that came
; alone leaves a link to the manuals' page on www.cdrecord.net in that language.
;
;   !insertmacro MANUALS_INSTALL     after SetOutPath "$INSTDIR" and CreateDirectory of the Start menu folder
;   !insertmacro MANUALS_UNINSTALL

!define MANUALS_SITE "https://www.cdrecord.net/cms/manuales-udf26-"

; $R9 = the language of the manuals (es, en, de, ...), from Windows' display language
!macro MANUALS_LANGUAGE
    StrCpy $R8 0
    System::Call 'kernel32::GetUserDefaultUILanguage() i .R8'      ; Windows 2000 and later ("error" on 9x)
    ${If} $R8 == "error"
    ${OrIf} $R8 == 0
    ${OrIf} $R8 == ""
        System::Call 'kernel32::GetUserDefaultLangID() i .R8'      ; Windows 9x
    ${EndIf}
    IntOp $R8 $R8 & 0x3FF                                          ; the primary language
    StrCpy $R9 en
    ${Switch} $R8
        ${Case} 10
            StrCpy $R9 es
            ${Break}
        ${Case} 7
            StrCpy $R9 de
            ${Break}
        ${Case} 17
            StrCpy $R9 ja
            ${Break}
        ${Case} 4
            StrCpy $R9 zh
            ${Break}
        ${Case} 57
            StrCpy $R9 hi
            ${Break}
        ${Case} 18
            StrCpy $R9 ko
            ${Break}
        ${Case} 22
            StrCpy $R9 pt
            ${Break}
        ${Case} 12
            StrCpy $R9 fr
            ${Break}
        ${Case} 16
            StrCpy $R9 it
            ${Break}
        ${Case} 19
            StrCpy $R9 nl
            ${Break}
        ${Case} 21
            StrCpy $R9 pl
            ${Break}
        ${Case} 25
            StrCpy $R9 ru
            ${Break}
        ${Case} 34
            StrCpy $R9 uk
            ${Break}
        ${Case} 31
            StrCpy $R9 tr
            ${Break}
        ${Case} 1
            StrCpy $R9 ar
            ${Break}
        ${Case} 13
            StrCpy $R9 he
            ${Break}
        ${Case} 41
            StrCpy $R9 fa
            ${Break}
        ${Case} 69
            StrCpy $R9 bn
            ${Break}
        ${Case} 73
            StrCpy $R9 ta
            ${Break}
        ${Case} 30
            StrCpy $R9 th
            ${Break}
        ${Case} 42
            StrCpy $R9 vi
            ${Break}
        ${Case} 33
            StrCpy $R9 id
            ${Break}
        ${Case} 65
            StrCpy $R9 sw
            ${Break}
        ${Case} 8
            StrCpy $R9 el
            ${Break}
    ${EndSwitch}
!macroend

!macro MANUALS_INSTALL
    !insertmacro MANUALS_LANGUAGE
    ; the disc's folder: beside the installer's folder (WIN64, WIN32, WIN9X) or in it
    StrCpy $R8 ""
    ${If} ${FileExists} "$EXEDIR\..\MANUALS\udf26-manual-en.pdf"
        StrCpy $R8 "$EXEDIR\..\MANUALS"
    ${ElseIf} ${FileExists} "$EXEDIR\MANUALS\udf26-manual-en.pdf"
        StrCpy $R8 "$EXEDIR\MANUALS"
    ${EndIf}
    ${If} $R8 != ""
        ${IfNot} ${FileExists} "$R8\udf26-manual-$R9.pdf"
            StrCpy $R9 en
        ${EndIf}
        ClearErrors
        CopyFiles /SILENT "$R8\udf26-manual-$R9.pdf" "$INSTDIR"
        ${IfNot} ${Errors}
            DetailPrint "Manual: udf26-manual-$R9.pdf"
            CreateShortCut "$SMPROGRAMS\udf2.6-tools\Manuals.lnk" "$INSTDIR\udf26-manual-$R9.pdf"
        ${Else}
            StrCpy $R8 ""
        ${EndIf}
    ${EndIf}
    ${If} $R8 == ""
        DetailPrint "Manuals: ${MANUALS_SITE}$R9/"
        WriteINIStr "$SMPROGRAMS\udf2.6-tools\Manuals.url" "InternetShortcut" "URL" "${MANUALS_SITE}$R9/"
    ${EndIf}
!macroend

!macro MANUALS_UNINSTALL
    Delete "$SMPROGRAMS\udf2.6-tools\Manuals.lnk"
    Delete "$SMPROGRAMS\udf2.6-tools\Manuals.url"
    Delete "$INSTDIR\udf26-manual-*.pdf"
!macroend
