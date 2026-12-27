# Scheduled only after a local tray confirmation. No stored password or elevation.
$ErrorActionPreference = 'Stop'
$sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$name = "CraniBox session recovery $sid"
$scheduler = New-Object -ComObject Schedule.Service
$scheduler.Connect()
$root = $scheduler.GetFolder('\')
$existing = $null
try { $existing = $root.GetTask($name) } catch {
    if ($_.Exception.HResult -ne -2147024894) { throw }
}
if ($existing -and $existing.Definition.RegistrationInfo.Source -ne 'com.cranibox.node') {
    throw 'Another application owns this task name.'
}
if ($env:CRANIBOX_RECOVERY -eq 'remove') {
    if ($existing) { $root.DeleteTask($name, 0) }
    return
}
if ($env:CRANIBOX_RECOVERY -eq 'status') {
    if ($existing -and $existing.Enabled) { 'enabled' } else { 'disabled' }
    return
}
if ($env:CRANIBOX_RECOVERY -ne 'enable') { throw 'Unknown recovery action' }
$task = $scheduler.NewTask(0)
$task.RegistrationInfo.Source = 'com.cranibox.node'
$task.RegistrationInfo.Description = 'Start CraniBox after sign-in and recover after an unexpected exit. Managed from the CraniBox tray.'
$task.Principal.UserId = $sid
$task.Principal.LogonType = 3 # TASK_LOGON_INTERACTIVE_TOKEN
$task.Principal.RunLevel = 0 # TASK_RUNLEVEL_LUA
$task.Settings.MultipleInstances = 2 # Ignore additional triggers while running
$task.Settings.ExecutionTimeLimit = 'PT0S'
$task.Settings.DisallowStartIfOnBatteries = $false
$task.Settings.StopIfGoingOnBatteries = $false
$task.Settings.RestartInterval = 'PT1M'
$task.Settings.RestartCount = 3
$logon = $task.Triggers.Create(9)
$logon.UserId = $sid
foreach ($transition in @(1, 3, 8)) { # console connect, remote connect, session unlock
    $trigger = $task.Triggers.Create(11)
    $trigger.UserId = $sid
    $trigger.StateChange = $transition
}
$action = $task.Actions.Create(0)
$action.Path = $env:CRANIBOX_APP_EXE
$action.Arguments = '--background'
$root.RegisterTaskDefinition($name, $task, 6, $sid, $null, 3) | Out-Null
