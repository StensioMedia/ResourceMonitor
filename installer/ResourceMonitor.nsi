; ResourceMonitor installer (NSIS 3)
; Build: makensis installer/ResourceMonitor.nsi (reads VERSION and expects dist/ResourceMonitor.exe)

Unicode true
!ifdef SIGN_RELEASE
  !uninstfinalize 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "..\tools\sign.ps1" "%1"' = 0
!endif
!include "MUI2.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "Sections.nsh"
!include "WordFunc.nsh"

!ifndef VERSION
  !searchparse /file "..\VERSION" "" VERSION
!endif
!define PAWNIO_VERSION "2.2.0"
!ifndef PAWNIO_SHA256
  !define PAWNIO_SHA256 "1F519A22E47187F70A1379A48CA604981C4FCF694F4E65B734AAA74A9FBA3032"
!endif
!define PAWNIO_URL "https://github.com/namazso/PawnIO.Setup/releases/download/${PAWNIO_VERSION}/PawnIO_setup.exe"

!define APPNAME   "ResourceMonitor"
!define PUBLISHER "Stensio Media"
!define WEBSITE   "https://github.com/StensioMedia/ResourceMonitor"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APPNAME}"

Name "${APPNAME}"
OutFile "..\dist\${APPNAME}-${VERSION}-setup.exe"
InstallDir "$PROGRAMFILES64\${APPNAME}"
InstallDirRegKey HKLM "${UNINSTKEY}" "InstallLocation"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
BrandingText "${APPNAME} ${VERSION}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "FileDescription" "${APPNAME} installer"
VIAddVersionKey "CompanyName" "Stensio Media Enterprise AB"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 Stensio Media Enterprise AB"

!define MUI_ICON   "..\src\icon.ico"
!define MUI_UNICON "..\src\icon.ico"
!define MUI_ABORTWARNING
!define MUI_COMPONENTSPAGE_SMALLDESC
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APPNAME}.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Start ResourceMonitor now"
!define MUI_FINISHPAGE_LINK "Project page on GitHub"
!define MUI_FINISHPAGE_LINK_LOCATION "${WEBSITE}"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "license.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

; ---------------------------------------------------------------------------

Section "ResourceMonitor" SecMain
  SectionIn RO
  SetOutPath "$INSTDIR"

  ; Close a running copy so the files can be replaced (upgrade)
  ${If} ${FileExists} "$INSTDIR\${APPNAME}.exe"
    ExecWait '"$INSTDIR\${APPNAME}.exe" --quit'
  ${EndIf}

  File "..\dist\${APPNAME}.exe"
  File "..\third_party\pawnio\IntelMSR.bin"
  File "..\third_party\pawnio\AMDFamily17.bin"
  File "/oname=LICENSE.txt" "..\LICENSE"
  File "/oname=THIRD_PARTY_NOTICES.md" "..\THIRD_PARTY_NOTICES.md"
  File "/oname=OFL-Barlow.txt" "..\src\fonts\OFL.txt"
  File "/oname=COPYING-PawnIO-modules.txt" "..\third_party\pawnio\COPYING"

  SetShellVarContext all
  CreateShortCut "$SMPROGRAMS\${APPNAME}.lnk" "$INSTDIR\${APPNAME}.exe"

  WriteUninstaller "$INSTDIR\Uninstall.exe"
  SetRegView 64
  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayName"     "${APPNAME}"
  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayVersion"  "${VERSION}"
  WriteRegStr   HKLM "${UNINSTKEY}" "Publisher"       "${PUBLISHER}"
  WriteRegStr   HKLM "${UNINSTKEY}" "URLInfoAbout"    "${WEBSITE}"
  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayIcon"     "$INSTDIR\${APPNAME}.exe"
  WriteRegStr   HKLM "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKLM "${UNINSTKEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr   HKLM "${UNINSTKEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoRepair" 1
  WriteRegDWORD HKLM "${UNINSTKEY}" "EstimatedSize" 300
SectionEnd

Section "Start with Windows" SecAutostart
  ; Creates a logon task with highest privileges (no UAC prompt at logon)
  ExecWait '"$INSTDIR\${APPNAME}.exe" --autostart on'
SectionEnd

Section "PawnIO driver (CPU temperature)" SecPawnIO
  ; PawnIO is a signed open-source driver (https://pawnio.eu). It is downloaded from its
  ; official GitHub releases and installed with its own installer – not bundled here.
  InitPluginsDir
  File "/oname=$PLUGINSDIR\FetchPawnIO.ps1" "FetchPawnIO.ps1"
  DetailPrint "Downloading and verifying PawnIO ${PAWNIO_VERSION} ..."
  nsExec::ExecToStack '"$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\FetchPawnIO.ps1" -Uri "${PAWNIO_URL}" -OutputFile "$PLUGINSDIR\PawnIO_setup.exe" -ExpectedHash "${PAWNIO_SHA256}"'
  Pop $0
  Pop $2
  DetailPrint "$2"
  !ifdef PAWNIO_INSTALL_TEST
    WriteINIStr "$INSTDIR\pawnio-test.ini" Check ExitCode "$0"
    WriteINIStr "$INSTDIR\pawnio-test.ini" Check Detail "$2"
  !endif
  ${If} $0 == 0
    DetailPrint "Installing PawnIO ..."
    ExecWait '"$PLUGINSDIR\PawnIO_setup.exe" -install -silent' $1
    !ifdef PAWNIO_INSTALL_TEST
      WriteINIStr "$INSTDIR\pawnio-test.ini" Driver ExitCode "$1"
    !endif
    ${If} $1 == 3010
      SetRebootFlag true
    ${ElseIf} $1 != 0
    ${AndIfNot} ${Silent}
      ; Fall back to the interactive PawnIO installer only during interactive setup
      ExecWait '"$PLUGINSDIR\PawnIO_setup.exe"'
    ${EndIf}
  ${Else}
    MessageBox MB_OK|MB_ICONINFORMATION "PawnIO could not be downloaded or verified. The setup was not run.$\r$\n$\r$\nResourceMonitor works without it, but shows no CPU temperature.$\r$\nYou can install it later from https://pawnio.eu" /SD IDOK
  ${EndIf}
SectionEnd

LangString DESC_Main      ${LANG_ENGLISH} "The taskbar meter itself (required)."
LangString DESC_Autostart ${LANG_ENGLISH} "Start ResourceMonitor automatically when you sign in."
LangString DESC_PawnIO    ${LANG_ENGLISH} "Downloads and installs the signed PawnIO driver, needed to read the CPU temperature on Intel and supported AMD processors."

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain}      $(DESC_Main)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecAutostart} $(DESC_Autostart)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecPawnIO}    $(DESC_PawnIO)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "ResourceMonitor requires 64-bit Windows 10 or 11." /SD IDOK
    Abort
  ${EndIf}
  SetRegView 64

  ; Offer PawnIO for Intel and AMD systems without an installed driver.
  ReadRegStr $0 HKLM "HARDWARE\DESCRIPTION\System\CentralProcessor\0" "VendorIdentifier"
  StrCpy $2 0
  ${If} $0 == "GenuineIntel"
  ${OrIf} $0 == "AuthenticAMD"
    StrCpy $2 1
  ${EndIf}
  ClearErrors
  EnumRegValue $1 HKLM "SYSTEM\CurrentControlSet\Services\PawnIO" 0
  ${If} ${Errors}
  ${AndIf} $2 == 1
    ; Unsupported AMD families can opt in, but the meter reads only 17h and 19h.
    ${If} $0 == "AuthenticAMD"
      ReadRegStr $3 HKLM "HARDWARE\DESCRIPTION\System\CentralProcessor\0" "Identifier"
      ${WordFind} "$3" " " "+3" $4
      ${If} $4 != 23
      ${AndIf} $4 != 25
        !insertmacro UnselectSection ${SecPawnIO}
        !ifdef PAWNIO_INSTALL_TEST
          ; Simulate selecting the visible component on a different hosted CPU.
          !insertmacro SelectSection ${SecPawnIO}
        !endif
      ${EndIf}
    ${EndIf}
  ${Else}
    !insertmacro UnselectSection ${SecPawnIO}
    ${If} $2 == 0
      SectionSetText ${SecPawnIO} ""
    ${Else}
      SectionSetText ${SecPawnIO} "PawnIO driver (already installed)"
    ${EndIf}
  ${EndIf}
FunctionEnd

; ---------------------------------------------------------------------------

Section "Uninstall"
  ExecWait '"$INSTDIR\${APPNAME}.exe" --quit'
  ExecWait '"$INSTDIR\${APPNAME}.exe" --autostart off'

  Delete "$INSTDIR\${APPNAME}.exe"
  Delete "$INSTDIR\IntelMSR.bin"
  Delete "$INSTDIR\AMDFamily17.bin"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\THIRD_PARTY_NOTICES.md"
  Delete "$INSTDIR\OFL-Barlow.txt"
  Delete "$INSTDIR\COPYING-PawnIO-modules.txt"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"

  SetShellVarContext all
  Delete "$SMPROGRAMS\${APPNAME}.lnk"

  SetRegView 64
  DeleteRegKey HKLM "${UNINSTKEY}"
  DeleteRegKey HKCU "Software\${APPNAME}"
  ; The PawnIO driver is left installed – other tools (e.g. LibreHardwareMonitor) may use it.
SectionEnd
