Unicode true
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "WinVer.nsh"

!ifndef APP_ID
  !define APP_ID "Remmina4Win"
!endif
!ifndef APP_NAME
  !define APP_NAME "Remmina4Win"
!endif
!ifndef APP_DIR
  !define APP_DIR "Remmina4Win"
!endif
!define SETTINGS_KEY "Software\${APP_ID}"
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APP_ID}"
!define PROFILE_ID "${APP_ID}.Profile"

Name "${APP_NAME} ${APP_VERSION}"
OutFile "${OUTPUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP_DIR}"
InstallDirRegKey HKCU "${SETTINGS_KEY}" "InstallDir"
RequestExecutionLevel user
SetCompressor /SOLID lzma
SetCompressorDictSize 32
ManifestSupportedOS all
ShowInstDetails show
ShowUninstDetails show

VIProductVersion "${APP_FILE_VERSION}"
VIAddVersionKey /LANG=1033 "ProductName" "${APP_NAME}"
VIAddVersionKey /LANG=1033 "CompanyName" "Remmina4Win contributors"
VIAddVersionKey /LANG=1033 "FileDescription" "Remmina4Win installer"
VIAddVersionKey /LANG=1033 "LegalCopyright" "Remmina4Win contributors"
VIAddVersionKey /LANG=1033 "FileVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${APP_VERSION}"

!define MUI_ICON "${APP_ICON}"
!define MUI_UNICON "${APP_ICON}"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\bin\remmina.exe"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${STAGE_DIR}\COPYING"
!insertmacro MUI_PAGE_COMPONENTS
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE ValidateDirectory
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH
!insertmacro MUI_LANGUAGE "English"

Var ExistingInstall

Function .onInit
  SetShellVarContext current
  SetRegView 64
  ${IfNot} ${RunningX64}
  ${OrIfNot} ${AtLeastWin10}
    MessageBox MB_ICONSTOP|MB_OK "This installer requires 64-bit Windows 10 or later." /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
FunctionEnd

Function ValidateDirectory
  StrCpy $ExistingInstall 0
  ReadRegStr $0 HKCU "${SETTINGS_KEY}" "InstallDir"
  StrCmp $0 "" check_empty
  StrCmp $0 $INSTDIR check_existing
  IfFileExists "$0\.remmina-install" different_location check_empty

check_existing:
  IfFileExists "$INSTDIR\.remmina-install" 0 check_empty
  IfFileExists "$INSTDIR\Uninstall.exe" 0 invalid_directory
  StrCpy $ExistingInstall 1
  Return

check_empty:
  ClearErrors
  FindFirst $0 $1 "$INSTDIR\*"
  IfErrors valid_directory
next_entry:
  StrCmp $1 "" close_directory
  StrCmp $1 "." find_next
  StrCmp $1 ".." find_next
  FindClose $0
  Goto invalid_directory
find_next:
  FindNext $0 $1
  IfErrors close_directory next_entry
close_directory:
  FindClose $0
valid_directory:
  Return

different_location:
  MessageBox MB_ICONEXCLAMATION|MB_OK "Upgrade Remmina4Win in its existing installation folder, or uninstall it first to change the location." /SD IDOK
  Abort
invalid_directory:
  MessageBox MB_ICONEXCLAMATION|MB_OK "Choose an empty directory or the existing Remmina4Win installation folder." /SD IDOK
  Abort
FunctionEnd

Section "Remmina4Win (required)" SecMain
  SectionIn RO
  Call ValidateDirectory
  ${If} $ExistingInstall == 1
    ClearErrors
    ExecWait '"$INSTDIR\Uninstall.exe" /S _?=$INSTDIR' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
      MessageBox MB_ICONSTOP|MB_OK "The existing Remmina4Win installation could not be removed. Close Remmina4Win and retry." /SD IDOK
      SetErrorLevel 2
      Abort
    ${EndIf}
  ${EndIf}

  SetOutPath "$INSTDIR"
  File /r "${STAGE_DIR}\*"
  FileOpen $0 "$INSTDIR\.remmina-install" w
  FileWrite $0 "${APP_ID} ${APP_VERSION}$\r$\n"
  FileClose $0
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  SetOutPath "$INSTDIR\bin"
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\Remmina4Win.lnk" "$INSTDIR\bin\remmina.exe"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\Uninstall.lnk" "$INSTDIR\Uninstall.exe"

  WriteRegStr HKCU "${SETTINGS_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "Publisher" "Remmina4Win contributors"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayIcon" "$INSTDIR\bin\remmina.exe"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "${UNINSTALL_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegStr HKCU "${UNINSTALL_KEY}" "URLInfoAbout" "https://github.com/goodspeed34/remmina4win"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "HelpLink" "https://github.com/goodspeed34/remmina4win/issues"
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoRepair" 1
  SectionGetSize ${SecMain} $0
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "EstimatedSize" $0

  WriteRegStr HKCU "Software\Classes\${PROFILE_ID}" "" "Remmina4Win connection profile"
  WriteRegStr HKCU "Software\Classes\${PROFILE_ID}\DefaultIcon" "" '"$INSTDIR\bin\remmina.exe",0'
  WriteRegStr HKCU "Software\Classes\${PROFILE_ID}\shell\open\command" "" '"$INSTDIR\bin\remmina.exe" -c "%1"'
  WriteRegStr HKCU "Software\Classes\.remmina\OpenWithProgids" "${PROFILE_ID}" ""
  WriteRegStr HKCU "Software\Classes\.rdp\OpenWithProgids" "${PROFILE_ID}" ""
  WriteRegStr HKCU "Software\Classes\.vv\OpenWithProgids" "${PROFILE_ID}" ""
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section "Compact application binaries (NTFS)" SecCompact
  SetOutPath "$INSTDIR\bin"
  nsExec::ExecToLog '"$SYSDIR\compact.exe" /C /EXE:XPRESS4K /S /I /Q *.dll *.exe'
  Pop $0
  ${If} $0 != 0
    DetailPrint "Windows compression is unavailable for some application binaries. Installation will continue."
  ${EndIf}
  SetOutPath "$INSTDIR\lib"
  nsExec::ExecToLog '"$SYSDIR\compact.exe" /C /EXE:XPRESS4K /S /I /Q *.dll'
  Pop $0
  ${If} $0 != 0
    DetailPrint "Windows compression is unavailable for some plugin libraries."
  ${EndIf}
  SetOutPath "$INSTDIR\bin"
SectionEnd

Section /o "Desktop shortcut" SecDesktop
  CreateShortCut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\bin\remmina.exe"
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain} "The native Remmina4Win client, RDP, VNC and SPICE plugins, and runtime libraries."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCompact} "Use fast, transparent Windows compression to save disk space. Available on NTFS."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} "Add a shortcut to the desktop."
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Function un.onInit
  SetShellVarContext current
  SetRegView 64
FunctionEnd

Function un.CheckUnlocked
  IfFileExists "$INSTDIR\bin\remmina.exe" 0 check_cli
  ClearErrors
  FileOpen $0 "$INSTDIR\bin\remmina.exe" a
  IfErrors running
  FileClose $0
check_cli:
  IfFileExists "$INSTDIR\bin\remmina-cli.exe" 0 unlocked
  ClearErrors
  FileOpen $0 "$INSTDIR\bin\remmina-cli.exe" a
  IfErrors running
  FileClose $0
unlocked:
  Return
running:
  MessageBox MB_ICONEXCLAMATION|MB_OK "Close Remmina4Win before uninstalling or upgrading." /SD IDOK
  SetErrorLevel 2
  Abort
FunctionEnd

Section "Uninstall"
  Call un.CheckUnlocked
  SetOutPath "$TEMP"
  ClearErrors
  !include "${UNINSTALL_MANIFEST}"
  Delete "$INSTDIR\.remmina-install"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"

  Delete "$SMPROGRAMS\${APP_NAME}\Remmina4Win.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\Uninstall.lnk"
  RMDir "$SMPROGRAMS\${APP_NAME}"
  Delete "$DESKTOP\${APP_NAME}.lnk"
  DeleteRegValue HKCU "Software\Classes\.remmina\OpenWithProgids" "${PROFILE_ID}"
  DeleteRegValue HKCU "Software\Classes\.rdp\OpenWithProgids" "${PROFILE_ID}"
  DeleteRegValue HKCU "Software\Classes\.vv\OpenWithProgids" "${PROFILE_ID}"
  DeleteRegKey HKCU "Software\Classes\${PROFILE_ID}"
  DeleteRegKey HKCU "${UNINSTALL_KEY}"
  DeleteRegKey HKCU "${SETTINGS_KEY}"
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
  Goto uninstall_done
uninstall_failed:
  MessageBox MB_ICONSTOP|MB_OK "Some Remmina4Win files could not be removed. Close applications using them and retry." /SD IDOK
  SetErrorLevel 2
  Abort
uninstall_done:
SectionEnd
