<#
.SYNOPSIS
  Keep a Sunshine-NOAH build or arm running across reboots, with stock as the boot default.

.DESCRIPTION
  boot-target.ps1 set <target>   Remember <target> (a build id or arm-<name>) and register the
                                 startup task 'Sunshine-NOAH boot target'.
  boot-target.ps1 clear          Forget the target and remove the task. The next boot stays on stock.
  boot-target.ps1 run            (the task) If a target is remembered, switch to it with switch.ps1.
  boot-target.ps1 status         Show the remembered target and the task.

  Why: SunshineNoahService is demand-start, so every boot comes back on stock SunshineService, and
  the PC powers itself off when idle. Without this, a trial of the fork ends at the first reboot.
  The design of switch.ps1 is unchanged: stock starts first at every boot, and if the switch fails,
  switch.ps1 restores stock.

  The target is stored in D:\sunshine-noah\boot-target.txt. The task runs as SYSTEM 60 s after startup.
  'set' does not switch now; run 'switch.ps1 <target>' for that.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory, Position = 0)][ValidateSet('set', 'clear', 'run', 'status')][string]$Action,
  [Parameter(Position = 1)][string]$Target
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
. "$PSScriptRoot\common.ps1"

$TaskName = 'Sunshine-NOAH boot target'
$TargetFile = 'D:\sunshine-noah\boot-target.txt'
function Log([string]$m) { Write-NoahLog -Path $NoahSwitchLog -Message "[boot-target] $m" }

switch ($Action) {
  'set' {
    if ($Target -notmatch '^[A-Za-z0-9._-]+$' -or $Target -eq 'stock') { throw "invalid target '$Target'" }
    Set-Content -LiteralPath $TargetFile -Value $Target -Encoding ascii
    $script = Join-Path $PSScriptRoot 'boot-target.ps1'
    $act = New-ScheduledTaskAction -Execute 'powershell.exe' `
      -Argument "-NoProfile -ExecutionPolicy Bypass -File `"$script`" run"
    $trig = New-ScheduledTaskTrigger -AtStartup
    $trig.Delay = 'PT60S'
    $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 15)
    $prin = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName $TaskName -Action $act -Trigger $trig -Settings $set -Principal $prin -Force | Out-Null
    Log "boot target set to $Target"
    "boot target: $Target (task '$TaskName' registered)"
  }
  'clear' {
    Remove-Item -LiteralPath $TargetFile -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    Log 'boot target cleared'
    'boot target cleared; the next boot stays on stock'
  }
  'run' {
    if (-not (Test-Path -LiteralPath $TargetFile)) { Log 'run: no boot target'; exit 0 }
    $t = (Get-Content -LiteralPath $TargetFile -TotalCount 1).Trim()
    Log "run: switching to boot target $t"
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'switch.ps1') $t `
      -Agent 'boot-target' -LockWaitMinutes 10
    $code = $LASTEXITCODE
    Log "run: switch.ps1 exited $code"
    exit $code
  }
  'status' {
    if (Test-Path -LiteralPath $TargetFile) { "boot target: $((Get-Content -LiteralPath $TargetFile -TotalCount 1).Trim())" }
    else { 'boot target: none (boots on stock)' }
    $task = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($task) { "task: $($task.State)" } else { 'task: not registered' }
  }
}
