<#
.SYNOPSIS
  Keeps a NOAH-held lock "owned" by a live process on the PC.

.DESCRIPTION
  noah/COORDINATION.md treats a lock older than 2 h with no running owner process as stale, and
  BUILD's Enter-NoahLock removes stale locks. The bench runner lives on NOAH, so it starts this
  keeper on the PC and records the keeper's PID in owner.txt. The keeper exits when:
    - the lock directory is gone or no longer carries -Token (released), or
    - -Heartbeat has not been touched for -MaxIdleMinutes (the runner died), so a crashed
      runner's lock becomes stale under the normal rule.
#>
param(
  [Parameter(Mandatory)][string]$LockDir,
  [Parameter(Mandatory)][string]$Token,
  [Parameter(Mandatory)][string]$Heartbeat,
  [int]$MaxIdleMinutes = 20
)
while ($true) {
  Start-Sleep -Seconds 20
  $owner = Join-Path $LockDir 'owner.txt'
  if (-not (Test-Path $owner)) { exit 0 }
  if ((Get-Content -Raw $owner) -notmatch [regex]::Escape($Token)) { exit 0 }
  if (-not (Test-Path $Heartbeat)) { exit 0 }
  if (((Get-Date) - (Get-Item $Heartbeat).LastWriteTime).TotalMinutes -gt $MaxIdleMinutes) { exit 0 }
}
