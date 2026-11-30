<#
.SYNOPSIS
  Sign in at power-up and lock at once, so the owner's session (Steam and other startup apps)
  is already loaded when a stream starts.

.DESCRIPTION
  presign.ps1 install     Register the SYSTEM startup task 'NOAH stream-unlock presign' (runs 'run'
                          30 s after boot). Copy this script to C:\Program Files\NOAH\stream-unlock first.
  presign.ps1 uninstall   Remove the task. Boots then stay signed out until a stream signs in.
  presign.ps1 run         (the task) If nobody is signed in and no stream is active, ask the stream-unlock
                          provider to sign in (noah-unlock.exe signal), then lock the session at once.

  Why: with stream unlock alone, Windows signs in only when a stream starts, so Steam starts cold
  and Big Picture takes a long time to appear. Signing in at boot lets Steam load behind the lock
  screen.

  Exposure: between sign-in and lock (about 1-3 s) the desktop is visible on the PC's own monitor.
  After that the session is locked, as if the owner had locked it. The password is never written
  anywhere new; the provider uses the LSA secret it already has.

  If a stream starts during the sign-in, the session is not locked here: the stream is using it.
  Log: C:\ProgramData\NOAH\stream-unlock\presign.log
#>
[CmdletBinding()]
param([Parameter(Mandatory, Position = 0)][ValidateSet('install', 'uninstall', 'run')][string]$Action)
$ErrorActionPreference = 'Stop'
$Dir = 'C:\Program Files\NOAH\stream-unlock'
$Exe = Join-Path $Dir 'noah-unlock.exe'
$TaskName = 'NOAH stream-unlock presign'
$LogFile = 'C:\ProgramData\NOAH\stream-unlock\presign.log'

function Log([string]$m) {
  try { Add-Content -LiteralPath $LogFile -Value ('{0} {1}' -f (Get-Date).ToString('o'), $m) } catch {}
}
function Get-State { (& $Exe state 2>&1 | Out-String).Trim() }
function Test-Stream {
  $ids = @(Get-Process sunshine -ErrorAction SilentlyContinue).Id
  if (-not $ids.Count) { return $false }
  return @(Get-NetUDPEndpoint -LocalPort 47998 -ErrorAction SilentlyContinue |
      Where-Object { $ids -contains $_.OwningProcess }).Count -gt 0
}
function Lock-Console {
  $u = (Get-CimInstance Win32_ComputerSystem).UserName
  if (-not $u) { throw 'no console user to lock' }
  $name = 'NOAH-presign-lock-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
  $a = New-ScheduledTaskAction -Execute 'rundll32.exe' -Argument 'user32.dll,LockWorkStation'
  $p = New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive
  Register-ScheduledTask -TaskName $name -Action $a -Principal $p | Out-Null
  try { Start-ScheduledTask -TaskName $name; Start-Sleep -Seconds 2 }
  finally { Unregister-ScheduledTask -TaskName $name -Confirm:$false }
}

switch ($Action) {
  'install' {
    $script = Join-Path $Dir 'presign.ps1'
    if (-not (Test-Path -LiteralPath $script)) { throw "copy presign.ps1 to $Dir first" }
    $act = New-ScheduledTaskAction -Execute 'powershell.exe' `
      -Argument "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$script`" run"
    $trig = New-ScheduledTaskTrigger -AtStartup
    $trig.Delay = 'PT30S'
    $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 5)
    $prin = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName $TaskName -Action $act -Trigger $trig -Settings $set -Principal $prin -Force | Out-Null
    "task '$TaskName' registered"
  }
  'uninstall' {
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    "task '$TaskName' removed"
  }
  'run' {
    $st = Get-State
    Log "run: $st"
    if ($st -match 'signed_in=yes') { Log 'someone is already signed in; nothing to do'; exit 0 }
    if (Test-Stream) { Log 'a stream is active; Sunshine handles the sign-in'; exit 0 }
    $out = (& $Exe signal 60 2>&1 | Out-String).Trim() -replace '\s+', ' '
    $code = $LASTEXITCODE
    Log "signal exit $code`: $out"
    if ($code -ne 0) { exit 1 }
    if (Test-Stream) { Log 'a stream started during sign-in; leaving the session unlocked for it'; exit 0 }
    Lock-Console
    for ($i = 0; $i -lt 10 -and -not ((Get-State) -match 'wts=locked'); $i++) { Start-Sleep -Milliseconds 500 }
    $st = Get-State
    Log "after lock: $st"
    if ($st -notmatch 'wts=locked') { Log 'ERROR the session did not lock'; exit 1 }
    exit 0
  }
}
