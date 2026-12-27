# Run locally in a 64-bit Windows PowerShell session. No remote installation API.
[CmdletBinding()]
param([ValidateSet('Status','Install','Remove')][string]$Action='Status')
$ErrorActionPreference='Stop'
$name='CraniBoxSession'
$me=[Security.Principal.WindowsIdentity]::GetCurrent()
$sid=$me.User.Value
$taskName="CraniBox session recovery $sid"
$service=Get-CimInstance Win32_Service -Filter "Name='$name'"
$scheduler=New-Object -ComObject Schedule.Service
$scheduler.Connect()
$task=$null
try { $task=$scheduler.GetFolder('\').GetTask($taskName) } catch { if ($_.Exception.HResult -ne -2147024894) { throw } }
if ($Action -eq 'Status') {
    [pscustomobject]@{ServiceInstalled=[bool]$service;Running=($service.State -eq 'Running');RecoveryTaskEnabled=[bool]$task.Enabled;RequiresInteractiveSignIn=$true}
    return
}
if (![Environment]::Is64BitProcess -or !([Security.Principal.WindowsPrincipal]::new($me)).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Use an elevated 64-bit PowerShell as the same Windows user.'
}
$base=[Environment]::GetFolderPath('ProgramFiles')
$dir=Join-Path $base 'CraniBoxSession'
$exe=Join-Path $dir 'cranibox-session.exe'
$binary='"'+$exe+'" '+$sid
$sc=Join-Path ([Environment]::SystemDirectory) 'sc.exe'
function Invoke-ServiceControl([string[]]$Arguments) {
    & $sc @Arguments | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Service control failed with code $LASTEXITCODE" }
}
function Set-RecoveryPermission([bool]$Enable) {
    if (!$task -or $task.Definition.RegistrationInfo.Source -ne 'com.cranibox.node') { if ($Enable) {throw 'No CraniBox recovery task'};return }
    $account=[Security.Principal.NTAccount]::new('NT SERVICE',$name)
    $principal=$account.Translate([Security.Principal.SecurityIdentifier])
    $sd=[Security.AccessControl.RawSecurityDescriptor]::new($task.GetSecurityDescriptor(4))
    $acl=$sd.DiscretionaryAcl
    if (!$acl) {throw 'Missing recovery task ACL'}
    for($i=$acl.Count-1;$i -ge 0;$i--) {
        if ($acl[$i].SecurityIdentifier -eq $principal -and $acl[$i].AceType -eq 'AccessAllowed' -and $acl[$i].AccessMask -eq 0x1200a9) {$acl.RemoveAce($i)}
    }
    if ($Enable) {
        # Read/run this one interactive task only. No permission to change it.
        $ace=[Security.AccessControl.CommonAce]::new(0,0,0x1200a9,$principal,$false,$null)
        $pos=0
        while($pos -lt $acl.Count -and !$acl[$pos].IsInherited){$pos++}
        $acl.InsertAce($pos,$ace)
    }
    $task.SetSecurityDescriptor($sd.GetSddlForm([Security.AccessControl.AccessControlSections]::Access),0x10)
}
if ($Action -eq 'Remove') {
    if (!$service) {return}
    if ($service.PathName -ne $binary -or $service.StartName -ne 'NT AUTHORITY\LocalService') {throw 'Service is not owned by this installation or user'}
    if ((Get-Item -LiteralPath $dir).Attributes -band [IO.FileAttributes]::ReparsePoint) {throw 'Unexpected service directory'}
    Stop-Service -Name $name
    Set-RecoveryPermission $false
    Invoke-ServiceControl @('delete',$name)
    Remove-Item -LiteralPath $exe
    if (!(Get-ChildItem -LiteralPath $dir -Force)) { [IO.Directory]::Delete($dir) }
    return
}
if ($service -or (Test-Path -LiteralPath $dir)) {throw 'Service or destination already exists. Remove the existing service before installing.'}
if (!$task -or !$task.Enabled -or $task.Definition.RegistrationInfo.Source -ne 'com.cranibox.node' -or $task.Definition.Principal.LogonType -ne 3 -or $task.Definition.Principal.RunLevel -ne 0) {
    throw 'Enable Session recovery from the CraniBox tray under this Windows user first.'
}
$principal=$task.Definition.Principal.UserId
if ($principal -ne $sid -and ([Security.Principal.NTAccount]::new($principal)).Translate([Security.Principal.SecurityIdentifier]).Value -ne $sid){ throw 'Unexpected task owner' }
$expected='@@SESSION_SHA256@@'
$payload=[IO.File]::ReadAllBytes((Join-Path $PSScriptRoot 'cranibox-session.exe'))
$hash=[BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($payload)).Replace('-','')
if ($hash -ne $expected) { throw 'Service binary does not match this installation package.' }
$created=$false
$allowed=$false
New-Item -ItemType Directory -Path $dir | Out-Null
try {
    [IO.File]::WriteAllBytes($exe,$payload)
    # Only SCM starts this image. It never loads the per-user desktop executable.
    $svc=Get-CimClass Win32_Service
    $result=Invoke-CimMethod -CimClass $svc -MethodName Create -Arguments @{
        Name=$name;DisplayName='CraniBox Session Recovery';PathName=$binary;
        ServiceType=[byte]16;ErrorControl=[byte]1;StartMode='Automatic';DesktopInteract=$false;
        StartName='NT AUTHORITY\LocalService';ServiceDependencies=[string[]]@('Schedule')
    }
    if ($result.ReturnValue -ne 0){throw "CreateService failed with code $($result.ReturnValue)"}
    $created=$true
    Invoke-ServiceControl @('sidtype',$name,'unrestricted')
    Invoke-ServiceControl @('privs',$name,'SeChangeNotifyPrivilege')
    Set-RecoveryPermission $true
    $allowed=$true
    Start-Service -Name $name
    Get-Service -Name $name
} catch {
    if ($allowed) {Set-RecoveryPermission $false}
    if ($created) {Invoke-ServiceControl @('delete',$name)}
    if (Test-Path -LiteralPath $exe) {Remove-Item -LiteralPath $exe}
    if (!(Get-ChildItem -LiteralPath $dir -Force)) { [IO.Directory]::Delete($dir) }
    throw
}
