; Machine-wide CraniBox installer hooks:
; 1. Adds `$INSTDIR\bin\cranibox.cmd` to the Machine PATH.
; 2. Silently installs the bundled, signature-verified MttVDD virtual display driver.
; 3. Migrates any legacy per-user CraniBox state once and installs/starts the
;    `CraniBox` Windows Service (boot-time online node + console login/lock/UAC desktop).

!macro CRANIBOX_MACHINE_PATH OPERATION
  System::Call 'Kernel32::SetEnvironmentVariable(t "CRANIBOX_BIN", t "$INSTDIR\bin")'
  nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$$d = $$env:CRANIBOX_BIN; $$k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $$true); $$p = [string]$$k.GetValue('Path', '', 'DoNotExpandEnvironmentNames'); $$parts = @($$p -split ';' | Where-Object { $$_ -and $$_ -ne $$d }); if ('${OPERATION}' -eq 'add') { $$parts += $$d }; $$k.SetValue('Path', ($$parts -join ';'), 'ExpandString'); [Environment]::SetEnvironmentVariable('CRANIBOX_PATH_CHANGED', $$null, 'Machine')"`
  Pop $0
!macroend

!macro NSIS_HOOK_PREINSTALL
  ; Stop any running CraniBox service and desktop/runtime processes before replacing binaries.
  nsExec::Exec `"$SYSDIR\sc.exe" stop CraniBox`
  Pop $0
  nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "for ($$i=0; $$i -lt 25; $$i++) { $$s = Get-Service -Name CraniBox -ErrorAction SilentlyContinue; if (-not $$s -or $$s.Status -eq 'Stopped') { break }; Start-Sleep -Milliseconds 300 }; Get-Process -Name cranibox -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 300"`
  Pop $0
!macroend

!macro NSIS_HOOK_POSTINSTALL
  CreateDirectory "$INSTDIR\bin"
  FileOpen $0 "$INSTDIR\bin\cranibox.cmd" w
  FileWrite $0 `@"%~dp0..\cranibox.exe" %*$\r$\n`
  FileClose $0
  !insertmacro CRANIBOX_MACHINE_PATH add

  ; Clean up legacy per-user recovery tasks and AppData autostart entries on upgrade.
  nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$$s = New-Object -ComObject Schedule.Service; $$s.Connect(); $$root = $$s.GetFolder('\'); foreach ($$t in $$root.GetTasks(0)) { if ($$t.Name -like 'CraniBox session recovery *' -and $$t.Definition.RegistrationInfo.Source -eq 'com.cranibox.node') { try { $$root.DeleteTask($$t.Name, 0) } catch {} } }"`
  Pop $0

  ; Silently verify and install the bundled MttVDD virtual display driver (zero prompts).
  nsExec::Exec `"$INSTDIR\cranibox.exe" --cranibox-install-bundled-vdd`
  Pop $0

  ; Migrate any legacy per-user state once, configure ACLs, and install/start the CraniBox service.
  nsExec::Exec `"$INSTDIR\cranibox.exe" --windows-service-install`
  Pop $0
!macroend

!macro NSIS_HOOK_PREUNINSTALL
  ; Leave the service installed during in-place updates; remove it on a real uninstall.
  ${If} $UpdateMode != 1
    nsExec::Exec `"$INSTDIR\cranibox.exe" --windows-service-uninstall`
    Pop $0
  ${EndIf}
!macroend

!macro NSIS_HOOK_POSTUNINSTALL
  !insertmacro CRANIBOX_MACHINE_PATH remove
  Delete "$INSTDIR\bin\cranibox.cmd"
  RMDir "$INSTDIR\bin"
!macroend
