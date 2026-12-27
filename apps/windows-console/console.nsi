Unicode true
!include "MUI2.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!define NAME "CraniBox Windows Console"
!define SVC "CraniBoxConsole"
!define ARP "Software\Microsoft\Windows\CurrentVersion\Uninstall\CraniBoxConsole"
!define IMAGE "cranibox-console.exe"
!define MUI_ICON "../node-desktop/src-tauri/icons/icon.ico"
!define MUI_UNICON "../node-desktop/src-tauri/icons/icon.ico"
Name "${NAME}"
OutFile "../../target/Cranibox_Console_${VERSION}_x64-setup.exe"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
ShowInstDetails show
ShowUninstDetails show
!define MUI_WELCOMEPAGE_TITLE "安装 CraniBox 无人值守桌面"
!define MUI_WELCOMEPAGE_TEXT "此组件将作为 Windows 系统服务开机启动。配对的设备可以查看并控制本机登录界面和登录后的控制台桌面。请仅配对您信任的设备。$\r$\n$\r$\n安装期间会打开一次配对窗口。请在查看端 CraniBox 中粘贴邀请，核对两端验证码，在本机输入 ALLOW 并回车。$\r$\n$\r$\nWindows 仍会要求正常登录。卸载此组件会停止服务并撤销此配对。"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Function .onInit
  IfSilent 0 +2
  Abort
  ${IfNot} ${RunningX64}
    Abort
  ${EndIf}
  SetRegView 64
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

Section
  ; Ignore command-line directory overrides. Never adopt a pre-existing folder or service.
  StrCpy $INSTDIR "$PROGRAMFILES64\CraniBoxConsole"
  System::Call 'kernel32::GetFileAttributesW(w "$INSTDIR") i.r0'
  StrCmp $0 -1 0 exists
  ClearErrors
  ReadRegStr $0 HKLM "SYSTEM\CurrentControlSet\Services\${SVC}" "ImagePath"
  IfErrors +2
  Goto exists
  ClearErrors
  CreateDirectory "$INSTDIR"
  IfErrors failed
  ; Set the owner to Administrators. Neither the program nor its credentials
  ; may inherit write/read access for ordinary or non-elevated user processes.
  nsExec::ExecToStack '"$SYSDIR\icacls.exe" "$INSTDIR" /setowner *S-1-5-32-544'
  Pop $0
  Pop $1
  StrCmp $0 0 0 clean
  nsExec::ExecToStack '"$SYSDIR\icacls.exe" "$INSTDIR" /inheritance:r /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F"'
  Pop $0
  Pop $1
  StrCmp $0 0 0 clean
  SetOutPath "$INSTDIR"
  File "../../target/x86_64-pc-windows-msvc/release/${IMAGE}"
  nsExec::ExecToStack '"$SYSDIR\icacls.exe" "$INSTDIR\${IMAGE}" /setowner *S-1-5-32-544'
  Pop $0
  Pop $1
  StrCmp $0 0 0 clean
  CreateDirectory "$INSTDIR\state"
  DetailPrint "请在新窗口中与查看端完成配对。"
  ClearErrors
  ExecWait '"$INSTDIR\${IMAGE}" --pair' $0
  IfErrors clean
  StrCmp $0 0 0 clean
  ClearErrors
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  IfErrors clean
  ; Create only. No service reconfiguration, shell expansion or external service account.
  StrCpy $2 '$\"$INSTDIR\${IMAGE}$\" --service'
  System::Call 'advapi32::OpenSCManagerW(p 0,p 0,i 3) p.r0'
  StrCmp $0 0 clean
  System::Call 'advapi32::CreateServiceW(p r0,w "${SVC}",w "${NAME}",i 0x10010,i 16,i 2,i 1,w r2,p 0,p 0,p 0,p 0,p 0) p.r1'
  System::Call 'advapi32::CloseServiceHandle(p r0)'
  StrCmp $1 0 clean
  System::Call 'advapi32::StartServiceW(p r1,i 0,p 0) i.r0'
  ${If} $0 = 0
    System::Call 'advapi32::DeleteService(p r1)'
    System::Call 'advapi32::CloseServiceHandle(p r1)'
    Goto clean
  ${EndIf}
  System::Call 'advapi32::CloseServiceHandle(p r1)'
  WriteRegStr HKLM "${ARP}" "DisplayName" "${NAME}"
  WriteRegStr HKLM "${ARP}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${ARP}" "Publisher" "CraniBox"
  WriteRegStr HKLM "${ARP}" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
  WriteRegDWORD HKLM "${ARP}" "NoModify" 1
  WriteRegDWORD HKLM "${ARP}" "NoRepair" 1
  StrCpy $3 40
wait_host:
  IfFileExists "$INSTDIR\state\console.ready" bound
  Sleep 500
  IntOp $3 $3 - 1
  IntCmp $3 0 waiting waiting wait_host
waiting:
  MessageBox MB_ICONEXCLAMATION "服务已注册，20 秒内未检测到控制台宿主。请检查 Windows 服务及系统事件记录。尚未验证远程画面。"
  Goto done
bound:
  DetailPrint "控制台宿主已启动。请在查看端选择 Windows Console 并测试实际画面。"
  Goto done
exists:
  MessageBox MB_ICONSTOP "发现已有服务或安装目录。请先从 Windows 设置中卸载旧的 CraniBox Windows Console。"
  Abort
clean:
  SetOutPath "$TEMP"
  Delete "$INSTDIR\${IMAGE}"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir /r "$INSTDIR\state"
  RMDir "$INSTDIR"
failed:
  MessageBox MB_ICONSTOP "安装未完成。请检查管理员权限、配对结果与服务状态。"
  Abort
done:
SectionEnd

Section "Uninstall"
  StrCpy $INSTDIR "$PROGRAMFILES64\CraniBoxConsole"
  ReadRegStr $0 HKLM "SYSTEM\CurrentControlSet\Services\${SVC}" "ImagePath"
  StrCmp $0 '$\"$INSTDIR\${IMAGE}$\" --service' 0 failed
  nsExec::ExecToStack '"$SYSDIR\sc.exe" stop ${SVC}'
  Pop $0
  Pop $1
  StrCmp $0 1062 stopped
  StrCmp $0 0 0 failed
  Sleep 4000
stopped:
  nsExec::ExecToStack '"$SYSDIR\sc.exe" delete ${SVC}'
  Pop $0
  Pop $1
  StrCmp $0 0 0 failed
  DeleteRegKey HKLM "${ARP}"
  DeleteRegKey HKLM "SOFTWARE\CraniBoxConsole\ServiceDiag"
  DeleteRegKey /ifempty HKLM "SOFTWARE\CraniBoxConsole"
  SetOutPath "$TEMP"
  Delete /REBOOTOK "$INSTDIR\${IMAGE}"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir /r /REBOOTOK "$INSTDIR\state"
  RMDir /REBOOTOK "$INSTDIR"
  Goto done
failed:
  MessageBox MB_ICONSTOP "无法确认此服务的安装位置或停止服务。已保留安装文件。"
  Abort
done:
SectionEnd
