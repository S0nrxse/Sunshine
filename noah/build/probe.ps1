<#
.SYNOPSIS
  Describe the running Sunshine: which binary, its build-info, the encoder probe
  from its log, and idle memory. Read-only.

.DESCRIPTION
  Waits until sunshine.exe has run for -SettleSec seconds, then samples its
  private working set (perf counter 'Working Set - Private') and private bytes
  every 5 s for -SampleSec seconds. The encoder lines come from
  C:\Program Files\Sunshine\config\sunshine.log, which both stock and fork builds
  write (Sunshine rotates it at start, so it holds the current run).
  Prints one JSON object.

.EXAMPLE
  probe.ps1 -SettleSec 60 -SampleSec 60
#>
[CmdletBinding()]
param([int]$SettleSec = 60, [int]$SampleSec = 60)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"

$proc = @(Get-CimInstance Win32_Process -Filter "Name='sunshine.exe'")
if ($proc.Count -ne 1) { throw "expected one sunshine.exe, found $($proc.Count)" }
$p = $proc[0]
$started = $p.CreationDate
$exe = $p.ExecutablePath

$wait = $SettleSec - ((Get-Date) - $started).TotalSeconds
if ($wait -gt 0) { Start-Sleep -Seconds ([math]::Ceiling($wait)) }

$wsp = @(); $pb = @()
$end = (Get-Date).AddSeconds($SampleSec)
do {
  $perf = Get-CimInstance Win32_PerfRawData_PerfProc_Process -Filter "IDProcess=$($p.ProcessId)"
  if (-not $perf) { throw 'sunshine.exe exited while sampling' }
  $wsp += [double]$perf.WorkingSetPrivate
  $pb += [double]$perf.PrivateBytes
  if ((Get-Date) -lt $end) { Start-Sleep -Seconds 5 }
} while ((Get-Date) -lt $end)

function Stat($xs) {
  $s = $xs | Sort-Object
  $mid = [int][math]::Floor(($s.Count - 1) / 2)
  $med = if ($s.Count % 2) { $s[$mid] } else { ($s[$mid] + $s[$mid + 1]) / 2 }
  [ordered]@{ median_mb = [math]::Round($med / 1MB, 2); min_mb = [math]::Round($s[0] / 1MB, 2); max_mb = [math]::Round($s[-1] / 1MB, 2); n = $s.Count }
}

$log = Join-Path $StockConfig 'sunshine.log'
# Cast to [string]: Get-Content lines carry provider properties that ConvertTo-Json would dump.
$lines = @(Get-Content $log -ErrorAction SilentlyContinue | ForEach-Object { [string]$_ })
$version = $lines | Where-Object { $_ -match 'Sunshine version:' } | Select-Object -Last 1
$encoders = @($lines | Where-Object { $_ -match 'Found (H\.264|HEVC|AV1) encoder:' })
# The log belongs to this process if its first entry is not older than the process.
$logFresh = $false
if ($lines.Count -and $lines[0] -match '^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)') {
  $first = [datetime]::ParseExact($Matches[1], 'yyyy-MM-dd HH:mm:ss', $null)
  $logFresh = $first -ge $started.AddSeconds(-5)
}
$infoFile = Join-Path (Split-Path -Parent $exe) 'build-info.json'
$info = if (Test-Path $infoFile) { Get-Content -Raw $infoFile | ConvertFrom-Json } else { $null }

[ordered]@{
  exe                      = $exe
  pid                      = [int]$p.ProcessId
  session                  = [int]$p.SessionId
  started                  = $started.ToString('yyyy-MM-ddTHH:mm:sszzz')
  build_id                 = $(if ($info) { $info.build_id } else { 'stock' })
  sha                      = $(if ($info) { $info.sha } else { $null })
  log_is_this_run          = $logFresh
  log_version_line         = $version
  encoder_lines            = $encoders
  nvenc_hevc               = [bool]($encoders -match 'Found HEVC encoder: hevc_nvenc \[nvenc\]')
  private_working_set      = Stat $wsp
  private_bytes            = Stat $pb
  settle_s                 = $SettleSec
  sample_s                 = $SampleSec
} | ConvertTo-Json -Depth 4
