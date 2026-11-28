<#
.SYNOPSIS
  Sunshine-NOAH bench host sampler: 1 Hz CSV of Sunshine and system load on the gaming PC.

.DESCRIPTION
  Writes CSV to stdout (one line per second, flushed), so the runner on NOAH can capture it over
  SSH. Columns:
    epoch_ms               UTC Unix time of the sample (aligns with the client's epoch_ms)
    sunshine_cpu_pct       CPU of all sunshine* processes, as % of all logical processors (12)
    sunshine_private_ws    "Working Set - Private" of sunshine* processes, bytes
    sunshine_private_bytes Private bytes (commit) of sunshine* processes
    sunshine_pids          PIDs sampled (a restart shows up here)
    system_cpu_pct         100 - Idle, as % of all logical processors
    nvenc_pct, gpu_pct     latest nvidia-smi utilization.encoder / utilization.gpu
  CPU percentages come from raw performance counters (Win32_PerfRawData_PerfProc_Process,
  100 ns CPU time and timestamps), so they are exact deltas between samples.

  -Mode quiet samples for -Seconds and prints one summary line:
    quiet,<avg system_cpu_pct>,<max>,<sunshine_private_ws>,<top processes by CPU>
#>
param(
  [int]$Seconds = 100,
  [ValidateSet("sample", "quiet")][string]$Mode = "sample"
)
$ErrorActionPreference = "Stop"
$ncpu = [Environment]::ProcessorCount
$inv = [Globalization.CultureInfo]::InvariantCulture
$smi = "C:\Windows\System32\nvidia-smi.exe"
$smiOut = Join-Path $env:TEMP ("noah-bench-smi-" + [guid]::NewGuid().ToString() + ".csv")
$smiProc = $null
if ($Mode -eq "sample" -and (Test-Path $smi)) {
  $smiProc = Start-Process -FilePath $smi -NoNewWindow -PassThru -RedirectStandardOutput $smiOut `
    -ArgumentList "--query-gpu=utilization.encoder,utilization.gpu", "--format=csv,noheader,nounits", "-lms", "1000"
}

function Snap {
  $rows = Get-CimInstance -ClassName Win32_PerfRawData_PerfProc_Process `
    -Property Name, IDProcess, PercentProcessorTime, WorkingSetPrivate, PrivateBytes, Timestamp_Sys100NS
  $snap = @{ ts = 0; idle = 0; sun = @{}; all = @{} }
  foreach ($r in $rows) {
    if ($r.Name -eq "_Total") { $snap.ts = [double]$r.Timestamp_Sys100NS; continue }
    if ($r.Name -eq "Idle") { $snap.idle = [double]$r.PercentProcessorTime; continue }
    $snap.all["$($r.Name)#$($r.IDProcess)"] = [double]$r.PercentProcessorTime
    if ($r.Name -like "sunshine*") {
      $snap.sun[[int]$r.IDProcess] = @{ cpu = [double]$r.PercentProcessorTime; ws = [double]$r.WorkingSetPrivate; pb = [double]$r.PrivateBytes }
    }
  }
  if ($snap.ts -eq 0) { $snap.ts = [double]$rows[0].Timestamp_Sys100NS }
  return $snap
}

function SmiLast {
  if (-not $smiProc -or -not (Test-Path $smiOut)) { return @("", "") }
  try {
    $line = Get-Content -Path $smiOut -Tail 1 -ErrorAction Stop
    if ($line -match '^\s*(\d+)\s*,\s*(\d+)') { return @($Matches[1], $Matches[2]) }
  } catch { }
  return @("", "")
}

$prev = Snap
$start = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
$sysVals = New-Object System.Collections.Generic.List[double]
$cpuByProc = @{}
if ($Mode -eq "sample") {
  [Console]::Out.WriteLine("epoch_ms,sunshine_cpu_pct,sunshine_private_ws,sunshine_private_bytes,sunshine_pids,system_cpu_pct,nvenc_pct,gpu_pct")
  [Console]::Out.Flush()
}
try {
  for ($i = 1; $i -le $Seconds; $i++) {
    $wait = ($start + 1000 * $i) - [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
    if ($wait -gt 0) { Start-Sleep -Milliseconds $wait }
    $cur = Snap
    $now = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
    $dt = $cur.ts - $prev.ts
    if ($dt -le 0) { $prev = $cur; continue }
    $sunCpu = 0.0; $ws = 0.0; $pb = 0.0
    foreach ($procId in $cur.sun.Keys) {
      $c = $cur.sun[$procId]
      if ($prev.sun.ContainsKey($procId)) { $sunCpu += ($c.cpu - $prev.sun[$procId].cpu) }
      $ws += $c.ws; $pb += $c.pb
    }
    $sunPct = 100.0 * $sunCpu / $dt / $ncpu
    $sysPct = 100.0 - 100.0 * ($cur.idle - $prev.idle) / $dt / $ncpu
    if ($sysPct -lt 0) { $sysPct = 0 }
    $sysVals.Add($sysPct)
    if ($Mode -eq "quiet") {
      foreach ($k in $cur.all.Keys) {
        if ($prev.all.ContainsKey($k)) {
          $d = 100.0 * ($cur.all[$k] - $prev.all[$k]) / $dt / $ncpu
          if ($cpuByProc.ContainsKey($k)) { $cpuByProc[$k] += $d } else { $cpuByProc[$k] = $d }
        }
      }
    } else {
      $g = SmiLast
      $pids = ($cur.sun.Keys | Sort-Object) -join " "
      $line = [string]::Format($inv, "{0},{1:F3},{2:F0},{3:F0},{4},{5:F3},{6},{7}", $now, $sunPct, $ws, $pb, $pids, $sysPct, $g[0], $g[1])
      [Console]::Out.WriteLine($line)
      [Console]::Out.Flush()
    }
    $prev = $cur
  }
} finally {
  if ($smiProc) { try { Stop-Process -Id $smiProc.Id -Force -ErrorAction SilentlyContinue } catch { } }
  Remove-Item -Force -ErrorAction SilentlyContinue $smiOut
}
if ($Mode -eq "quiet") {
  $avg = ($sysVals | Measure-Object -Average).Average
  $max = ($sysVals | Measure-Object -Maximum).Maximum
  $n = [Math]::Max(1, $sysVals.Count)
  $top = $cpuByProc.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 5 |
    ForEach-Object { [string]::Format($inv, "{0}={1:F2}", $_.Key, ($_.Value / $n)) }
  $ws = ($prev.sun.Values | ForEach-Object { $_.ws } | Measure-Object -Sum).Sum
  [Console]::Out.WriteLine([string]::Format($inv, "quiet,{0:F3},{1:F3},{2:F0},{3}", $avg, $max, $ws, ($top -join " ")))
}
