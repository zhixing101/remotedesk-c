; RemoteDesk Windows 安装程序（NSIS 3，Unicode）。支持 Windows 7 / 8 / 8.1 / 10 / 11（32/64 位）。
; 构建：makensis -DVERSION=2.0.0 installer/remotedesk.nsi

Unicode true
!include "MUI2.nsh"
!include "x64.nsh"

!ifndef VERSION
  !define VERSION "2.0.0"
!endif
!define APPNAME "RemoteDesk"
!define APPNAME_CN "RemoteDesk 远程协助"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\RemoteDesk"

Name "${APPNAME_CN}"
OutFile "..\dist\RemoteDesk-Setup-${VERSION}.exe"
InstallDir "$PROGRAMFILES\RemoteDesk"
InstallDirRegKey HKLM "Software\RemoteDesk" "InstallDir"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
BrandingText "RemoteDesk ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "RemoteDesk"
VIAddVersionKey /LANG=2052 "FileDescription" "RemoteDesk 远程协助 安装程序"
VIAddVersionKey /LANG=2052 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "RemoteDesk"

!define MUI_ICON "..\res\remotedesk.ico"
!define MUI_UNICON "..\res\remotedesk.ico"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\RemoteDesk.exe"
!define MUI_FINISHPAGE_RUN_TEXT "立即运行 RemoteDesk"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Section "RemoteDesk" SecMain
  SectionIn RO
  ; 若正在运行则先关闭
  nsExec::Exec 'taskkill /F /IM RemoteDesk.exe'
  SetOutPath "$INSTDIR"
  File "..\build\win\RemoteDesk.exe"
  File "..\README.txt"
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  CreateDirectory "$SMPROGRAMS\RemoteDesk"
  CreateShortCut "$SMPROGRAMS\RemoteDesk\RemoteDesk 远程协助.lnk" "$INSTDIR\RemoteDesk.exe"
  CreateShortCut "$SMPROGRAMS\RemoteDesk\卸载 RemoteDesk.lnk" "$INSTDIR\Uninstall.exe"
  CreateShortCut "$DESKTOP\RemoteDesk 远程协助.lnk" "$INSTDIR\RemoteDesk.exe"

  ; 防火墙放行（P2P 需要接收对方的 UDP 包）
  nsExec::Exec 'netsh advfirewall firewall delete rule name="RemoteDesk"'
  nsExec::Exec 'netsh advfirewall firewall add rule name="RemoteDesk" dir=in action=allow program="$INSTDIR\RemoteDesk.exe" enable=yes profile=any'

  WriteRegStr HKLM "Software\RemoteDesk" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayName" "${APPNAME_CN}"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${UNINST_KEY}" "Publisher" "RemoteDesk"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\RemoteDesk.exe"
  WriteRegStr HKLM "${UNINST_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoRepair" 1
  WriteRegDWORD HKLM "${UNINST_KEY}" "EstimatedSize" 400
SectionEnd

Section "Uninstall"
  nsExec::Exec 'taskkill /F /IM RemoteDesk.exe'
  nsExec::Exec 'netsh advfirewall firewall delete rule name="RemoteDesk"'
  Delete "$INSTDIR\RemoteDesk.exe"
  Delete "$INSTDIR\README.txt"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"
  Delete "$SMPROGRAMS\RemoteDesk\*.lnk"
  RMDir "$SMPROGRAMS\RemoteDesk"
  Delete "$DESKTOP\RemoteDesk 远程协助.lnk"
  DeleteRegKey HKLM "${UNINST_KEY}"
  DeleteRegKey HKLM "Software\RemoteDesk"
  ; 用户配置（设备码等）保留在 %APPDATA%\RemoteDesk，重装后设备码不变
SectionEnd
