# Sunshine-NOAH shared helpers for the gaming PC (Windows PowerShell 5.1).
# Dot-source from the other scripts: . "$PSScriptRoot\common.ps1"
# Keep this file ASCII only: PowerShell 5.1 reads BOM-less scripts as ANSI.

Set-StrictMode -Version 2.0

$script:NoahRoot      = 'D:\sunshine-noah'
$script:NoahMsys2     = 'D:\msys64'
$script:NoahLocks     = Join-Path $NoahRoot 'locks'
$script:NoahBuilds    = Join-Path $NoahRoot 'builds'
$script:NoahLogs      = Join-Path $NoahRoot 'logs'
$script:NoahSwitchLog = Join-Path $NoahRoot 'switch.log'

$script:StockDir      = 'C:\Program Files\Sunshine'
$script:StockConfig   = 'C:\Program Files\Sunshine\config'
$script:StockService  = 'SunshineService'
$script:NoahService   = 'SunshineNoahService'

# Pinned toolchain. setup-toolchain.ps1 verifies these hashes against the
# publisher's checksum files at download time as well.
$script:Msys2Tag      = '2026-11-20'
$script:Msys2File     = 'msys2-x86_64-20261120.exe'
$script:Msys2Sha256   = '8b715fa9e2a667f5c21b34a02d75185eead325370b9a7e5851cf56ae09160370'
$script:NodeVersion   = 'v26.13.1'
$script:NodeFile      = 'node-v26.13.1-win-x64.zip'
$script:NodeSha256    = 'e2edda75bfb089654705cf65a13b58933bfd5f57148e8ebda916f58a2474f1f7'
$script:NodeDir       = Join-Path $NoahRoot 'tools\node-v26.13.1-win-x64'

function Get-NoahTimestamp {
  <# ISO-8601 local time with offset. #>
  return (Get-Date).ToString('yyyy-MM-ddTHH:mm:ss.fffzzz')
}

function Write-NoahLog {
  <# Append one line to a log file and echo it. #>
  param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][string]$Message)
  $line = '{0} {1}' -f (Get-NoahTimestamp), $Message
  $dir = Split-Path -Parent $Path
  if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
  Add-Content -Path $Path -Value $line -Encoding ASCII
  Write-Host $line
}

function Read-NoahLockOwner {
  <# Parse owner.txt (key: value lines) of a lock directory. Returns a hashtable. #>
  param([Parameter(Mandatory)][string]$LockDir)
  $info = @{}
  $file = Join-Path $LockDir 'owner.txt'
  if (Test-Path $file) {
    foreach ($l in Get-Content $file -ErrorAction SilentlyContinue) {
      if ($l -match '^\s*([A-Za-z_]+)\s*[:=]\s*(.*)$') { $info[$Matches[1].ToLower()] = $Matches[2].Trim() }
    }
  }
  return $info
}

function Test-NoahLockStale {
  <# COORDINATION.md: stale = older than 2 h and no running owner process. #>
  param([Parameter(Mandatory)][string]$LockDir)
  $item = Get-Item $LockDir -ErrorAction SilentlyContinue
  if (-not $item) { return $false }
  $age = (Get-Date) - $item.CreationTime
  if ($age.TotalHours -lt 2) { return $false }
  $owner = Read-NoahLockOwner $LockDir
  if ($owner.ContainsKey('pid') -and ($owner['host'] -eq $env:COMPUTERNAME -or -not $owner.ContainsKey('host'))) {
    $p = $owner['pid'] -as [int]
    if ($p -and (Get-Process -Id $p -ErrorAction SilentlyContinue)) { return $false }
  }
  return $true
}

function Enter-NoahLock {
  <#
    Take a lock directory atomically. Waits up to WaitMinutes (0 = fail at once).
    Owner pid defaults to this PowerShell process; pass -OwnerPid 0 for a lock
    that outlives this process (multi-step holders on NOAH).
  #>
  param(
    [Parameter(Mandatory)][string]$Name,
    [Parameter(Mandatory)][string]$Agent,
    [Parameter(Mandatory)][string]$Purpose,
    [int]$WaitMinutes = 0,
    [int]$OwnerPid = $PID
  )
  if (-not (Test-Path $NoahLocks)) { New-Item -ItemType Directory -Force $NoahLocks | Out-Null }
  $dir = Join-Path $NoahLocks $Name
  $deadline = (Get-Date).AddMinutes($WaitMinutes)
  $announced = $false
  while ($true) {
    # New-Item without -Force fails if the directory exists, which makes this atomic.
    # (CreateDirectory would succeed on an existing directory.)
    $made = New-Item -ItemType Directory -Path $dir -ErrorAction SilentlyContinue
    if ($made) {
      $lines = @(
        "agent: $Agent",
        "purpose: $Purpose",
        "start: $(Get-NoahTimestamp)",
        "pid: $OwnerPid",
        "host: $env:COMPUTERNAME"
      )
      Set-Content -Path (Join-Path $dir 'owner.txt') -Value $lines -Encoding ASCII
      return $true
    } else {
      if (Test-NoahLockStale $dir) {
        Write-Warning "lock '$Name' is stale; removing it"
        Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
        continue
      }
      $owner = Read-NoahLockOwner $dir
      $who = ('{0} ({1}, since {2})' -f $owner['agent'], $owner['purpose'], $owner['start'])
      if ((Get-Date) -ge $deadline) {
        throw "lock '$Name' is held by $who"
      }
      if (-not $announced) { Write-Host "waiting for lock '$Name', held by $who"; $announced = $true }
      Start-Sleep -Seconds 15
    }
  }
}

function Exit-NoahLock {
  <# Release a lock this agent holds. Refuses to remove another agent's lock unless -Force. #>
  param([Parameter(Mandatory)][string]$Name, [Parameter(Mandatory)][string]$Agent, [switch]$Force)
  $dir = Join-Path $NoahLocks $Name
  if (-not (Test-Path $dir)) { return }
  $owner = Read-NoahLockOwner $dir
  if (-not $Force -and $owner.ContainsKey('agent') -and $owner['agent'] -ne $Agent) {
    throw "lock '$Name' belongs to '$($owner['agent'])', not '$Agent'"
  }
  Remove-Item -Recurse -Force $dir
}

function Assert-NoahLockHeld {
  <# Throw unless the named lock exists and is owned by Agent. #>
  param([Parameter(Mandatory)][string]$Name, [Parameter(Mandatory)][string]$Agent)
  $dir = Join-Path $NoahLocks $Name
  if (-not (Test-Path $dir)) { throw "lock '$Name' is not held (expected owner '$Agent')" }
  $owner = Read-NoahLockOwner $dir
  if ($owner['agent'] -ne $Agent) { throw "lock '$Name' is held by '$($owner['agent'])', not '$Agent'" }
}

function New-Msys2Script {
  <#
    Write a bash script to D:\sunshine-noah\tmp (LF line endings) and return its
    MSYS path. Scripts go through a file because PowerShell 5.1 does not escape
    embedded double quotes when it passes arguments to native programs.
  #>
  param([Parameter(Mandatory)][string]$Command)
  $dir = Join-Path $NoahRoot 'tmp'
  if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
  $file = Join-Path $dir ('cmd-{0}.sh' -f [guid]::NewGuid().ToString('N'))
  [IO.File]::WriteAllText($file, (($Command -replace "`r`n", "`n") + "`n"), (New-Object Text.UTF8Encoding($false)))
  $env:MSYSTEM = 'UCRT64'
  $env:CHERE_INVOKING = '1'
  $env:MSYS2_PATH_TYPE = 'minimal'
  # OpenSSH sets HOME=C:\Users\<user>; MSYS2 would use it verbatim. Let it pick /home/<user>.
  Remove-Item Env:HOME -ErrorAction SilentlyContinue
  return @{ Win = $file; Msys = ('/' + $file.Substring(0, 1).ToLower() + ($file.Substring(2) -replace '\\', '/')) }
}

function Invoke-Msys2 {
  <#
    Run bash commands in the MSYS2 UCRT64 environment. Streams output.
    Throws on non-zero exit unless -AllowFail. Returns the exit code.
  #>
  param([Parameter(Mandatory)][string]$Command, [switch]$AllowFail)
  $bash = Join-Path $NoahMsys2 'usr\bin\bash.exe'
  $s = New-Msys2Script $Command
  try {
    # Out-Host keeps bash output off the pipeline. Do not add 2>&1: under
    # $ErrorActionPreference = 'Stop', PowerShell 5.1 turns redirected native
    # stderr lines into terminating errors.
    & $bash -l $s.Msys | Out-Host
    $code = $LASTEXITCODE
  } finally { Remove-Item $s.Win -ErrorAction SilentlyContinue }
  if ($code -ne 0 -and -not $AllowFail) { throw "msys2 command failed ($code): $(($Command -split "`n" | Where-Object { $_ -and $_ -notmatch '^(set|export) ' } | Select-Object -First 1))" }
  return $code
}

function Get-Msys2Output {
  <# Run bash commands in MSYS2 UCRT64 and return stdout as one trimmed string. #>
  param([Parameter(Mandatory)][string]$Command)
  $bash = Join-Path $NoahMsys2 'usr\bin\bash.exe'
  $s = New-Msys2Script $Command
  try {
    $out = & $bash -l $s.Msys
    $code = $LASTEXITCODE
  } finally { Remove-Item $s.Win -ErrorAction SilentlyContinue }
  if ($code -ne 0) { throw "msys2 command failed ($code): $Command" }
  return (($out | ForEach-Object { "$_" }) -join "`n").Trim()
}

function Remove-NoahBuildDir {
  <#
    Delete a build directory safely. Its 'config' entry is a junction to the
    stock config; remove the link itself first so nothing follows it.
  #>
  param([Parameter(Mandatory)][string]$Path)
  if (-not (Test-Path $Path)) { return }
  $full = (Resolve-Path $Path).Path
  if (-not $full.StartsWith($NoahBuilds + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "refusing to delete '$full': not under $NoahBuilds"
  }
  Get-ChildItem -LiteralPath $full -Force -Recurse -Attributes ReparsePoint -ErrorAction SilentlyContinue |
    Sort-Object { $_.FullName.Length } -Descending |
    ForEach-Object { [System.IO.Directory]::Delete($_.FullName, $false) }
  if (Get-ChildItem -LiteralPath $full -Force -Recurse -Attributes ReparsePoint -ErrorAction SilentlyContinue) {
    throw "reparse points remain under '$full'; not deleting"
  }
  Remove-Item -LiteralPath $full -Recurse -Force
}
