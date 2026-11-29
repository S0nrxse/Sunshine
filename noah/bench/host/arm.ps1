<#
.SYNOPSIS
  Prepare or remove a bench arm instance: a copy of a Sunshine-NOAH build with its own sunshine.conf.

.DESCRIPTION
  arm.ps1 prepare -Name abr -Build 85685fbc12 -OverridesB64 <base64 UTF-8 JSON object>
  arm.ps1 remove  -Name abr
  arm.ps1 remove-all

  Why: the stock and fork services share C:\Program Files\Sunshine\config (BUILD's builds have a
  'config' junction to it), and sunshinesvc.exe starts Sunshine.exe without arguments, so a fork
  build cannot be given its own config file. Sunshine's appdata() on Windows is <exe dir>\config.
  An arm instance is therefore a copy of D:\sunshine-noah\builds\<build> in
  D:\sunshine-noah\arms\<name>, without the junction, with a real config\ directory holding only
  sunshine.conf:
    - the stock sunshine.conf bytes, minus any line that sets an overridden key (Sunshine keeps
      the first occurrence of a key),
    - path keys that point at the stock state: file_apps, file_state, credentials_file, pkey,
      cert and log_path (pairings, the web login, the apps list and the shared log as before),
    - the arm's overrides.
  switch.ps1 arm-<name> runs it under SunshineNoahService. The stock config is only read.
  The display-device state (display_device.state) and portal_token live in the arm's own
  config\ directory.

  The arm directory contains no junctions, so removing it cannot follow a link into the build or
  the stock config. Firewall rules 'Sunshine-NOAH arm-<name>' (added by switch.ps1) are removed
  with the arm.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory, Position = 0)][ValidateSet('prepare', 'remove', 'remove-all')][string]$Action,
  [string]$Name,
  [string]$Build,
  [string]$OverridesB64 = ''
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Root = 'D:\sunshine-noah'
$Arms = Join-Path $Root 'arms'
$StockConfig = 'C:\Program Files\Sunshine\config'
$StockConf = Join-Path $StockConfig 'sunshine.conf'

function Assert-NotRunning([string]$Dir) {
  $p = @(Get-CimInstance Win32_Process -Filter "Name='sunshine.exe' OR Name='sunshinesvc.exe'" |
      Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($Dir + '\', 'OrdinalIgnoreCase') })
  if ($p.Count) { throw "arm in $Dir is running (pid $($p[0].ProcessId)); switch away first" }
}

function Remove-Arm([string]$N) {
  $dir = Join-Path $Arms $N
  Get-NetFirewallRule -DisplayName "Sunshine-NOAH arm-$N" -ErrorAction SilentlyContinue | Remove-NetFirewallRule
  if (-not (Test-Path $dir)) { return }
  Assert-NotRunning $dir
  $links = @(Get-ChildItem -LiteralPath $dir -Recurse -Force -Attributes ReparsePoint -ErrorAction SilentlyContinue)
  if ($links.Count) { throw "refusing to delete $dir`: it contains reparse points ($($links[0].FullName))" }
  Remove-Item -LiteralPath $dir -Recurse -Force
}

if ($Action -eq 'remove-all') {
  if (Test-Path $Arms) { Get-ChildItem -LiteralPath $Arms -Directory | ForEach-Object { Remove-Arm $_.Name } }
  Get-NetFirewallRule -DisplayName 'Sunshine-NOAH arm-*' -ErrorAction SilentlyContinue | Remove-NetFirewallRule
  'removed all arms'
  exit 0
}
if ($Name -notmatch '^[A-Za-z0-9._-]+$') { throw "invalid arm name '$Name'" }
if ($Action -eq 'remove') { Remove-Arm $Name; "removed arm $Name"; exit 0 }

# --- prepare
if ($Build -notmatch '^[A-Za-z0-9._-]+$') { throw "invalid build id '$Build'" }
$src = Join-Path (Join-Path $Root 'builds') $Build
foreach ($req in 'sunshine.exe', 'tools\sunshinesvc.exe', 'build-info.json') {
  if (-not (Test-Path (Join-Path $src $req))) { throw "build '$Build' is missing $req" }
}
$overrides = [ordered]@{}
if ($OverridesB64) {
  $json = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($OverridesB64))
  $obj = ConvertFrom-Json $json
  foreach ($p in $obj.PSObject.Properties) { $overrides[$p.Name] = [string]$p.Value }
}
foreach ($k in $overrides.Keys) {
  if ($k -notmatch '^[a-z0-9_]+$') { throw "invalid config key '$k'" }
  if ($overrides[$k] -match "[`r`n]") { throw "value of '$k' contains a newline" }
}

$dir = Join-Path $Arms $Name
New-Item -ItemType Directory -Force $Arms | Out-Null
Remove-Arm $Name
# /E copy subdirectories, /XJ skip junctions (the build's 'config' -> stock config).
$null = & robocopy $src $dir /E /XJ /NFL /NDL /NJH /NJS /NP /R:2 /W:1
if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($LASTEXITCODE)" }
if (Test-Path (Join-Path $dir 'config')) { throw "unexpected $dir\config after the copy" }
New-Item -ItemType Directory (Join-Path $dir 'config') | Out-Null

$stockBytes = [IO.File]::ReadAllBytes($StockConf)
$stockHash = (Get-FileHash -Algorithm SHA256 $StockConf).Hash.ToLower()
$stockText = [Text.Encoding]::UTF8.GetString($stockBytes)
$pathKeys = [ordered]@{
  file_apps        = Join-Path $StockConfig 'apps.json'
  file_state       = Join-Path $StockConfig 'sunshine_state.json'
  credentials_file = Join-Path $StockConfig 'sunshine_state.json'
  pkey             = Join-Path $StockConfig 'credentials\cakey.pem'
  cert             = Join-Path $StockConfig 'credentials\cacert.pem'
  log_path         = Join-Path $StockConfig 'sunshine.log'
}
$set = @{}
foreach ($k in $pathKeys.Keys) { $set[$k] = 1 }
foreach ($k in $overrides.Keys) { $set[$k] = 1 }
$kept = foreach ($line in ($stockText -split "`r?`n")) {
  if ($line -match '^\s*([A-Za-z0-9_]+)\s*=' -and $set.ContainsKey($Matches[1])) { "# (arm overrides) $line" } else { $line }
}
$out = New-Object Collections.Generic.List[string]
$out.AddRange([string[]]$kept)
if ($out.Count -and $out[$out.Count - 1] -eq '') { $out.RemoveAt($out.Count - 1) }
$out.Add('')
$out.Add("# --- Sunshine-NOAH bench arm '$Name' (build $Build), generated $((Get-Date).ToString('o'))")
$out.Add("# stock sunshine.conf sha256 $stockHash; stock state, apps, keys and log are used in place")
foreach ($k in $pathKeys.Keys) { $out.Add("$k = $($pathKeys[$k])") }
foreach ($k in $overrides.Keys) { $out.Add("$k = $($overrides[$k])") }
$conf = Join-Path $dir 'config\sunshine.conf'
[IO.File]::WriteAllText($conf, (($out -join "`n") + "`n"), (New-Object Text.UTF8Encoding($false)))

$exeHash = (Get-FileHash -Algorithm SHA256 (Join-Path $dir 'sunshine.exe')).Hash.ToLower()
$srcHash = (Get-FileHash -Algorithm SHA256 (Join-Path $src 'sunshine.exe')).Hash.ToLower()
if ($exeHash -ne $srcHash) { throw 'copied sunshine.exe differs from the build' }
$info = [ordered]@{ name = $Name; build = $Build; overrides = $overrides; stock_conf_sha256 = $stockHash
  sunshine_exe_sha256 = $exeHash; created = (Get-Date).ToString('o') }
[IO.File]::WriteAllText((Join-Path $dir 'arm.json'), ($info | ConvertTo-Json -Depth 4), (New-Object Text.UTF8Encoding($false)))
# Stock config must be untouched by preparing an arm.
if ((Get-FileHash -Algorithm SHA256 $StockConf).Hash.ToLower() -ne $stockHash) { throw 'stock sunshine.conf changed while preparing' }
"prepared arm $Name build $Build exe $($exeHash.Substring(0, 12)) overrides $(($overrides.Keys | ForEach-Object { "$_=$($overrides[$_])" }) -join ' ')"
