<#
.SYNOPSIS
  Take, release or show a shared PC lock (see noah/COORDINATION.md).

.DESCRIPTION
  For holders whose work spans several commands (for example a NOAH script that
  switches, checks and switches back). The lock records pid 0, so only the 2-hour
  age rule makes it stale. Single-command scripts (build-windows.ps1, switch.ps1)
  take their own locks.

.EXAMPLE
  lock.ps1 acquire service -Agent build -Purpose 'verify 63d35f702e' -WaitMinutes 120
  lock.ps1 release service -Agent build
  lock.ps1 status
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory, Position = 0)][ValidateSet('acquire', 'release', 'status')][string]$Action,
  [Parameter(Position = 1)][string]$Name,
  [string]$Agent = 'build',
  [string]$Purpose = 'multi-step',
  [int]$WaitMinutes = 0,
  [switch]$Force
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"

switch ($Action) {
  'acquire' {
    if (-not $Name) { throw 'lock name required' }
    Enter-NoahLock -Name $Name -Agent $Agent -Purpose $Purpose -WaitMinutes $WaitMinutes -OwnerPid 0 | Out-Null
    "acquired $Name as $Agent"
  }
  'release' {
    if (-not $Name) { throw 'lock name required' }
    Exit-NoahLock -Name $Name -Agent $Agent -Force:$Force
    "released $Name"
  }
  'status' {
    $dirs = Get-ChildItem $NoahLocks -Directory -ErrorAction SilentlyContinue
    if (-not $dirs) { 'no locks held' }
    foreach ($d in $dirs) {
      $o = Read-NoahLockOwner $d.FullName
      '{0}: {1} ({2}) since {3}{4}' -f $d.Name, $o['agent'], $o['purpose'], $o['start'],
        $(if (Test-NoahLockStale $d.FullName) { ' [stale]' } else { '' })
    }
  }
}
