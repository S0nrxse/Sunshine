<#
.SYNOPSIS
  Install the Sunshine-NOAH Windows toolchain: MSYS2 (UCRT64) at D:\msys64, the
  UCRT64 packages that upstream's docs/building.md and CI install, and native
  Windows Node.js (the MSYS2 nodejs package cannot load Rolldown's native binding).

.DESCRIPTION
  Idempotent. Every download is checked against the pinned SHA-256 in common.ps1
  and against the publisher's checksum file. Run elevated (OpenSSH sessions of an
  administrator are elevated).

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File D:\sunshine-noah\bin\setup-toolchain.ps1
#>
[CmdletBinding()]
param(
  [switch]$SkipUpdate  # skip 'pacman -Syu' when MSYS2 is already installed
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
. "$PSScriptRoot\common.ps1"

$downloads = Join-Path $NoahRoot 'downloads'
New-Item -ItemType Directory -Force $downloads, (Join-Path $NoahRoot 'tools') | Out-Null
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Get-VerifiedDownload {
  param([string]$Url, [string]$OutFile, [string]$Sha256, [string]$ChecksumUrl, [string]$ChecksumName)
  if (-not (Test-Path $OutFile) -or (Get-FileHash -Algorithm SHA256 $OutFile).Hash -ne $Sha256.ToUpper()) {
    Write-Host "downloading $Url"
    Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $OutFile
  }
  $actual = (Get-FileHash -Algorithm SHA256 $OutFile).Hash.ToLower()
  $published = (Invoke-WebRequest -UseBasicParsing -Uri $ChecksumUrl).Content
  if ($published -is [byte[]]) { $published = [Text.Encoding]::ASCII.GetString($published) }
  $line = ($published -split "`n" | Where-Object { $_ -match [regex]::Escape($ChecksumName) } | Select-Object -First 1)
  if (-not $line) { throw "no checksum for $ChecksumName in $ChecksumUrl" }
  $publishedHash = ($line.Trim() -split '\s+')[0].ToLower()
  Write-Host "sha256 actual    $actual"
  Write-Host "sha256 published $publishedHash ($ChecksumUrl)"
  Write-Host "sha256 pinned    $Sha256"
  if ($actual -ne $publishedHash -or $actual -ne $Sha256.ToLower()) {
    Remove-Item -Force $OutFile
    throw "checksum mismatch for $OutFile"
  }
}

# --- MSYS2 -------------------------------------------------------------------
$msysBash = Join-Path $NoahMsys2 'usr\bin\bash.exe'
if (-not (Test-Path $msysBash)) {
  $installer = Join-Path $downloads $Msys2File
  $base = "https://github.com/msys2/msys2-installer/releases/download/$Msys2Tag"
  Get-VerifiedDownload -Url "$base/$Msys2File" -OutFile $installer -Sha256 $Msys2Sha256 `
    -ChecksumUrl "$base/$Msys2File.sha256" -ChecksumName $Msys2File
  $sig = Get-AuthenticodeSignature $installer
  Write-Host "authenticode: $($sig.Status) $($sig.SignerCertificate.Subject)"
  Write-Host "installing MSYS2 to $NoahMsys2"
  $p = Start-Process -FilePath $installer -Wait -PassThru -NoNewWindow -ArgumentList @(
    'in', '--confirm-command', '--accept-messages', '--root', ($NoahMsys2 -replace '\\', '/'))
  if ($p.ExitCode -ne 0 -or -not (Test-Path $msysBash)) { throw "MSYS2 installer failed: exit $($p.ExitCode)" }
  # First login creates the home directory and pacman keyring.
  Invoke-Msys2 'true' | Out-Null
  $SkipUpdate = $false
}

# First login normally creates the pacman keyring; make sure it exists.
if (-not (Test-Path (Join-Path $NoahMsys2 'etc\pacman.d\gnupg\pubring.gpg'))) {
  Invoke-Msys2 'rm -rf /etc/pacman.d/gnupg; pacman-key --init && pacman-key --populate msys2; gpgconf --kill all' | Out-Null
}

if (-not $SkipUpdate) {
  # The first -Syu may update the MSYS2 runtime and end the shell; the second finishes.
  Invoke-Msys2 'pacman -Syu --noconfirm' -AllowFail | Out-Null
  Invoke-Msys2 'pacman -Syu --noconfirm' | Out-Null
}

# docs/building.md and .github/workflows/ci-windows.yml (UCRT64), plus ninja and ccache.
$t = 'mingw-w64-ucrt-x86_64'
$packages = @(
  'git',
  "$t-boost", "$t-cmake", "$t-ninja", "$t-ccache", "$t-cppwinrt", "$t-curl-winssl",
  "$t-doxygen", "$t-graphviz", "$t-gcc", "$t-miniupnpc", "$t-nlohmann-json", "$t-onevpl",
  "$t-openssl", "$t-opus", "$t-toolchain", "$t-qt6-static", "$t-MinHook", "$t-nsis"
)
Invoke-Msys2 ("pacman -S --needed --noconfirm " + ($packages -join ' ')) | Out-Null

$toolchainDir = Join-Path $NoahRoot 'toolchain'
New-Item -ItemType Directory -Force $toolchainDir | Out-Null
Invoke-Msys2 "pacman -Q > /d/sunshine-noah/toolchain/packages.txt" | Out-Null

# --- Node.js (native) --------------------------------------------------------
if (-not (Test-Path (Join-Path $NodeDir 'node.exe'))) {
  $zip = Join-Path $downloads $NodeFile
  $base = "https://nodejs.org/dist/$NodeVersion"
  Get-VerifiedDownload -Url "$base/$NodeFile" -OutFile $zip -Sha256 $NodeSha256 `
    -ChecksumUrl "$base/SHASUMS256.txt" -ChecksumName $NodeFile
  & "$env:SystemRoot\System32\tar.exe" -xf $zip -C (Join-Path $NoahRoot 'tools')
  if ($LASTEXITCODE -ne 0) { throw "extracting $zip failed" }
}

# --- Layout and summary -------------------------------------------------------
New-Item -ItemType Directory -Force $NoahBuilds, $NoahLocks, $NoahLogs, (Join-Path $NoahRoot 'ccache') | Out-Null
Write-Host '--- toolchain ---'
Invoke-Msys2 'gcc --version | head -1; cmake --version | head -1; echo "ninja $(ninja --version)"; ccache --version | head -1; git --version' | Out-Null
& (Join-Path $NodeDir 'node.exe') --version
Write-Host "packages: $(Join-Path $toolchainDir 'packages.txt')"
