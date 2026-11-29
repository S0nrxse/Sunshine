<#
.SYNOPSIS
  Switch the gaming PC between stock Sunshine and a Sunshine-NOAH build.

.DESCRIPTION
  switch.ps1 stock        Stop SunshineNoahService, start the stock SunshineService.
  switch.ps1 <build-id>   Stop whichever runs, point SunshineNoahService at
                          D:\sunshine-noah\builds\<build-id>\tools\sunshinesvc.exe, start it.
  switch.ps1 arm-<name>   Like a build id, but run the bench arm instance D:\sunshine-noah\arms\<name>
                          (a copy of a build with its own config\sunshine.conf; see
                          noah/bench/host/arm.ps1). The stock config is not touched.
  switch.ps1 status       Show both services, the running sunshine.exe and serverinfo.

  Design:
  - The stock install (C:\Program Files\Sunshine, SunshineService, automatic) is never
    modified. Only its running state changes. It stays the boot default.
  - SunshineNoahService mirrors the stock service (own process, LocalSystem, normal
    error control, same description) but is demand-start, so a reboot always comes
    back on stock. Upstream's sunshinesvc.exe is a SERVICE_WIN32_OWN_PROCESS, so it
    runs unchanged under the second service name: it launches Sunshine.exe from its
    parent directory into the active console session (winsta0\default) as SYSTEM,
    restarts it on session change, and stops it with Ctrl-C.
  - Each build's 'config' is a junction to C:\Program Files\Sunshine\config, so the
    fork uses the same sunshine.conf, apps.json, sunshine_state.json and credentials
    (pairings keep working). Sunshine's own log is that directory's sunshine.log.
  - Exactly one runs: the target starts only after both services are stopped and no
    sunshine.exe remains. Health = sunshine.exe from the expected directory and
    http://127.0.0.1:47989/serverinfo returning the host XML.
  - Any failure while switching to a build restores stock. The 'finally' block starts
    stock if neither service runs.
  - Refuses while a stream is active (sunshine.exe holding UDP 47998) unless -Force.
  - Holds the 'service' lock (or checks that the caller holds it, with -NoLock) and
    logs every step to D:\sunshine-noah\switch.log.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File D:\sunshine-noah\bin\switch.ps1 stock
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory, Position = 0)][string]$Target,
  [string]$Agent = 'build',
  [switch]$NoLock,              # the caller already holds the 'service' lock as -Agent
  [int]$LockWaitMinutes = 0,
  [switch]$Force,               # switch even while a stream is active
  [int]$HealthTimeoutSec = 90
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
. "$PSScriptRoot\common.ps1"

function Log([string]$m) { Write-NoahLog -Path $NoahSwitchLog -Message "[$Agent] $m" }

function Get-SunshineProcess {
  @(Get-CimInstance Win32_Process -Filter "Name='sunshine.exe'" | ForEach-Object {
      [pscustomobject]@{ Id = [int]$_.ProcessId; Path = $_.ExecutablePath; Session = $_.SessionId }
    })
}

function Get-Svc([string]$Name) { Get-CimInstance Win32_Service -Filter "Name='$Name'" -ErrorAction SilentlyContinue }

function Get-ServerInfo {
  try {
    $r = Invoke-WebRequest -UseBasicParsing -TimeoutSec 4 -Uri 'http://127.0.0.1:47989/serverinfo'
    # PowerShell 5.1 returns Byte[] for Sunshine's content type.
    $body = if ($r.Content -is [byte[]]) { [Text.Encoding]::UTF8.GetString($r.Content) } else { [string]$r.Content }
    if ($body -match '<hostname>') { return $body }
  } catch { }
  return $null
}

function Test-StreamActive {
  # @(...) with ForEach-Object: under StrictMode, '.Id' on an empty result throws.
  $ids = @(Get-SunshineProcess | ForEach-Object { $_.Id })
  if ($ids.Count -eq 0) { return $false }
  return [bool](Get-NetUDPEndpoint -LocalPort 47998 -ErrorAction SilentlyContinue |
      Where-Object { $ids -contains $_.OwningProcess })
}

function Get-Active {
  <# 'stock', a build id, 'none', or 'both' #>
  $s = Get-Svc $StockService; $n = Get-Svc $NoahService
  $sRun = $s -and $s.State -ne 'Stopped'; $nRun = $n -and $n.State -ne 'Stopped'
  if ($sRun -and $nRun) { return 'both' }
  if ($sRun) { return 'stock' }
  if ($nRun) {
    if ($n.PathName -match '\\builds\\([^\\]+)\\tools\\') { return $Matches[1] }
    if ($n.PathName -match '\\arms\\([^\\]+)\\tools\\') { return 'arm-' + $Matches[1] }
    return 'noah:unknown'
  }
  return 'none'
}

function Stop-Svc([string]$Name, [int]$TimeoutSec = 45) {
  $svc = Get-Svc $Name
  if (-not $svc -or $svc.State -eq 'Stopped') { return }
  Log "stopping $Name (pid $($svc.ProcessId))"
  & sc.exe stop $Name | Out-Null
  $deadline = (Get-Date).AddSeconds($TimeoutSec)
  while ((Get-Date) -lt $deadline) {
    if ((Get-Svc $Name).State -eq 'Stopped') { return }
    Start-Sleep -Milliseconds 500
  }
  # sunshinesvc gives Sunshine 20 s for Ctrl-C; past our timeout, kill the wrapper.
  # Its job object (KILL_ON_JOB_CLOSE) then ends sunshine.exe too.
  $svc = Get-Svc $Name
  Log "WARN $Name did not stop in $TimeoutSec s; killing pid $($svc.ProcessId)"
  if ($svc.ProcessId) { Stop-Process -Id $svc.ProcessId -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Seconds 2
  if ((Get-Svc $Name).State -ne 'Stopped') { throw "$Name will not stop" }
}

function Wait-NoSunshine([int]$TimeoutSec = 30) {
  $deadline = (Get-Date).AddSeconds($TimeoutSec)
  while ((Get-Date) -lt $deadline) {
    if (-not (Get-SunshineProcess)) { return }
    Start-Sleep -Milliseconds 500
  }
  $left = Get-SunshineProcess
  Log "WARN sunshine.exe still running after services stopped: $(($left | ForEach-Object { "$($_.Id) $($_.Path)" }) -join ', '); killing"
  $left | ForEach-Object { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Seconds 2
  if (Get-SunshineProcess) { throw 'sunshine.exe will not exit' }
}

function Start-Svc([string]$Name) {
  Log "starting $Name"
  Start-Service -Name $Name
}

function Wait-Healthy([string]$ExpectedExe, [int]$TimeoutSec) {
  <# True when sunshine.exe runs from ExpectedExe and serverinfo answers. #>
  $deadline = (Get-Date).AddSeconds($TimeoutSec)
  while ((Get-Date) -lt $deadline) {
    $p = Get-SunshineProcess
    $ok = @($p | Where-Object { $_.Path -and ($_.Path -ieq $ExpectedExe) })
    $foreign = $p | Where-Object { $_.Path -and ($_.Path -ine $ExpectedExe) }
    if ($foreign) { Log "WARN unexpected sunshine.exe: $(($foreign | ForEach-Object { $_.Path }) -join ', ')" }
    if ($ok.Count -gt 0) {
      $xml = Get-ServerInfo
      if ($xml) {
        $hn = if ($xml -match '<hostname>([^<]*)</hostname>') { $Matches[1] } else { '?' }
        Log "healthy: pid $($ok[0].Id) session $($ok[0].Session) $ExpectedExe; serverinfo hostname '$hn'"
        return $true
      }
    }
    Start-Sleep -Seconds 1
  }
  return $false
}

function Restore-Stock {
  # Stock needs about 25 s to serve serverinfo (the encoder probe runs first), so a
  # short -HealthTimeoutSec for a build must not shorten the stock restore.
  $stockTimeout = [math]::Max($HealthTimeoutSec, 90)
  Log 'restoring stock'
  try { Stop-Svc $NoahService } catch { Log "WARN $_" }
  Wait-NoSunshine
  $s = Get-Svc $StockService
  if ($s.State -eq 'Stopped') { Start-Svc $StockService }
  if (Wait-Healthy (Join-Path $StockDir 'sunshine.exe') $stockTimeout) { Log 'stock restored'; return $true }
  # One retry: restart the stock service.
  Log 'WARN stock not healthy; restarting it once'
  Stop-Svc $StockService; Wait-NoSunshine; Start-Svc $StockService
  if (Wait-Healthy (Join-Path $StockDir 'sunshine.exe') $stockTimeout) { Log 'stock restored'; return $true }
  Log "ERROR stock service state $((Get-Svc $StockService).State) but serverinfo does not answer"
  return $false
}

function Set-NoahService([string]$BuildDir) {
  $bin = Join-Path $BuildDir 'tools\sunshinesvc.exe'
  $quoted = '"' + $bin + '"'
  $svc = Get-Svc $NoahService
  if (-not $svc) {
    Log "creating $NoahService -> $bin"
    New-Service -Name $NoahService -BinaryPathName $quoted -DisplayName 'Sunshine NOAH Service' `
      -StartupType Manual -Description 'Sunshine-NOAH fork build (D:\sunshine-noah). Stock SunshineService remains the default.' | Out-Null
  } elseif ($svc.PathName -ne $quoted) {
    Log "pointing $NoahService at $bin"
    $r = Invoke-CimMethod -InputObject $svc -MethodName Change -Arguments @{ PathName = $quoted }
    if ($r.ReturnValue -ne 0) { throw "Win32_Service.Change failed: $($r.ReturnValue)" }
  }
  # Mirror the stock service; demand start so that boot always brings up stock.
  # Like stock: no SCM recovery actions (sunshinesvc itself restarts a crashed sunshine.exe).
  & sc.exe config $NoahService type= own start= demand error= normal obj= LocalSystem | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "sc.exe config $NoahService failed: $LASTEXITCODE" }
}

function Set-FirewallRules([string]$Exe, [string]$BuildId) {
  # Same scope as the stock 'Sunshine' rules (inbound, TCP+UDP, LocalSubnet), so LAN
  # clients reach the fork and Windows shows no firewall prompt on the console.
  $name = "Sunshine-NOAH $BuildId"
  if (Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue) { return }
  foreach ($proto in 'TCP', 'UDP') {
    New-NetFirewallRule -DisplayName $name -Group 'Sunshine-NOAH' -Direction Inbound -Action Allow `
      -Protocol $proto -Program $Exe -RemoteAddress LocalSubnet -Profile Any | Out-Null
  }
  Log "added firewall rules '$name' (TCP/UDP, LocalSubnet)"
}

function Show-Status {
  foreach ($n in $StockService, $NoahService) {
    $s = Get-Svc $n
    if ($s) { '{0,-20} {1,-8} {2,-7} {3}' -f $n, $s.State, $s.StartMode, $s.PathName } else { '{0,-20} (not installed)' -f $n }
  }
  "active: $(Get-Active)"
  Get-SunshineProcess | ForEach-Object { "sunshine.exe pid $($_.Id) session $($_.Session) $($_.Path)" }
  "stream active: $(Test-StreamActive)"
  $xml = Get-ServerInfo
  'serverinfo: ' + $(if ($xml -and $xml -match '<hostname>([^<]*)</hostname>') { "ok, hostname '$($Matches[1])'" } else { 'no answer' })
  $l = Join-Path $NoahLocks 'service'
  if (Test-Path $l) { $o = Read-NoahLockOwner $l; "service lock: $($o['agent']) ($($o['purpose']), since $($o['start']))" } else { 'service lock: free' }
}

if ($Target -eq 'status') { Show-Status; exit 0 }

$locked = $false
$exitCode = 0
try {
  if ($NoLock) { Assert-NoahLockHeld -Name 'service' -Agent $Agent }
  else { $locked = Enter-NoahLock -Name 'service' -Agent $Agent -Purpose "switch to $Target" -WaitMinutes $LockWaitMinutes }

  $from = Get-Active
  Log "switch requested: $from -> $Target"
  if (Test-StreamActive) {
    if (-not $Force) { throw 'a stream is active (UDP 47998 held); refusing to switch (use -Force)' }
    Log 'WARN switching during an active stream (-Force)'
  }

  if ($Target -eq 'stock') {
    if (-not (Restore-Stock)) { $exitCode = 2 }
  } else {
    if ($Target -notmatch '^[A-Za-z0-9._-]+$') { throw "invalid build id '$Target'" }
    $isArm = $Target -match '^arm-(.+)$'
    $dir = if ($isArm) { Join-Path (Join-Path $NoahRoot 'arms') $Matches[1] } else { Join-Path $NoahBuilds $Target }
    $exe = Join-Path $dir 'sunshine.exe'
    foreach ($req in 'sunshine.exe', 'tools\sunshinesvc.exe', 'assets\web\index.html', 'build-info.json') {
      if (-not (Test-Path (Join-Path $dir $req))) { throw "build '$Target' is incomplete: missing $req" }
    }
    $cfg = Get-Item (Join-Path $dir 'config') -ErrorAction SilentlyContinue
    if ($isArm) {
      # A bench arm has its own config directory (sunshine.conf only; the state, apps, keys and
      # log paths in it point at the stock files). It must never be a link to the stock config.
      if (-not $cfg -or ($cfg.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
          -not (Test-Path (Join-Path $dir 'config\sunshine.conf')) -or -not (Test-Path (Join-Path $dir 'arm.json'))) {
        throw "$dir is not a prepared arm (config\sunshine.conf and arm.json in a real directory)"
      }
    } else {
      if (-not $cfg) {
        New-Item -ItemType Junction -Path (Join-Path $dir 'config') -Target $StockConfig | Out-Null
        $cfg = Get-Item (Join-Path $dir 'config')
      }
      if (-not ($cfg.Attributes -band [IO.FileAttributes]::ReparsePoint) -or ($cfg.Target -notcontains $StockConfig)) {
        throw "$dir\config must be a junction to $StockConfig"
      }
    }
    try {
      Stop-Svc $NoahService
      Stop-Svc $StockService
      Wait-NoSunshine
      Set-FirewallRules $exe $Target
      Set-NoahService $dir
      Start-Svc $NoahService
      if (-not (Wait-Healthy $exe $HealthTimeoutSec)) {
        throw "build '$Target' did not become healthy in $HealthTimeoutSec s"
      }
      Log "switched to $Target"
    } catch {
      Log "ERROR switching to ${Target}: $_"
      if (-not (Restore-Stock)) { $exitCode = 2 } else { $exitCode = 1 }
    }
  }
} catch {
  Log "ERROR $_"
  if ($exitCode -eq 0) { $exitCode = 1 }
} finally {
  # Never leave both stopped.
  try {
    if ((Get-Active) -eq 'none') {
      Log 'WARN no Sunshine service running; starting stock'
      if (-not (Restore-Stock)) { $exitCode = 2 }
    }
  } catch { Log "ERROR while ensuring a service runs: $_"; $exitCode = 2 }
  if ($locked) { Exit-NoahLock -Name 'service' -Agent $Agent }
}
Show-Status
exit $exitCode
