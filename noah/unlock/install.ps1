<#
.SYNOPSIS
  Install, update or remove the NOAH stream-unlock credential provider (elevated PowerShell).

.DESCRIPTION
  install.ps1 install -From <dir>   copy noah-unlock-provider.dll and noah-unlock.exe from <dir> to
                                    C:\Program Files\NOAH\stream-unlock and register the provider
  install.ps1 uninstall [-ClearSecret]
                                    unregister, delete the files (and the stored credential)
  install.ps1 status                noah-unlock status, file hashes

  Files go under Program Files, so only administrators (and SYSTEM, TrustedInstaller) can replace
  them. A DLL that LogonUI has loaded cannot be overwritten; it is renamed to *.old-<stamp> first
  (a loaded DLL can be renamed) and removed on a later run.

  Recovery without this script (any elevated shell, also over SSH):
    reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{BE7D013D-A7BD-47CD-80EF-4C12FF4C4981}" /f
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory, Position = 0)][ValidateSet('install', 'uninstall', 'status')][string]$Action,
  [string]$From,
  [switch]$ClearSecret
)
$ErrorActionPreference = 'Stop'
$Dest = 'C:\Program Files\NOAH\stream-unlock'
$Clsid = '{BE7D013D-A7BD-47CD-80EF-4C12FF4C4981}'
$CpKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$Clsid"
$ComKey = "HKLM:\SOFTWARE\Classes\CLSID\$Clsid"
$Files = 'noah-unlock-provider.dll', 'noah-unlock.exe'
$Exe = Join-Path $Dest 'noah-unlock.exe'

function Remove-Stale {
  Get-ChildItem -LiteralPath $Dest -Filter '*.old-*' -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue }
}

function Copy-Replacing([string]$Src, [string]$Dst) {
  if (Test-Path -LiteralPath $Dst) {
    try { Copy-Item -LiteralPath $Src -Destination $Dst -Force; return } catch {
      $old = "$Dst.old-$((Get-Date).ToString('yyyyMMddHHmmss'))"
      Rename-Item -LiteralPath $Dst -NewName (Split-Path $old -Leaf)
      Write-Output "renamed in-use $(Split-Path $Dst -Leaf) to $(Split-Path $old -Leaf)"
    }
  }
  Copy-Item -LiteralPath $Src -Destination $Dst
}

switch ($Action) {
  'install' {
    if (-not $From) { throw '-From <dir> is required' }
    foreach ($f in $Files) { if (-not (Test-Path -LiteralPath (Join-Path $From $f))) { throw "$From is missing $f" } }
    New-Item -ItemType Directory -Force $Dest | Out-Null
    Remove-Stale
    foreach ($f in $Files) { Copy-Replacing (Join-Path $From $f) (Join-Path $Dest $f) }
    foreach ($f in $Files) {
      $a = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $From $f)).Hash
      $b = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $Dest $f)).Hash
      if ($a -ne $b) { throw "copy of $f differs" }
    }
    & $Exe register (Join-Path $Dest 'noah-unlock-provider.dll')
    if ($LASTEXITCODE -ne 0) { throw "register failed ($LASTEXITCODE)" }
    Write-Output "installed to $Dest"
  }
  'uninstall' {
    if (Test-Path -LiteralPath $Exe) {
      if ($ClearSecret) { & $Exe clear }
      & $Exe unregister
    }
    # Also without the exe: the credential provider key is what makes LogonUI load the DLL.
    Remove-Item -LiteralPath $CpKey -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $ComKey -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $Dest) {
      foreach ($f in Get-ChildItem -LiteralPath $Dest -File) {
        try { Remove-Item -LiteralPath $f.FullName -Force } catch {
          Rename-Item -LiteralPath $f.FullName -NewName "$($f.Name).old-$((Get-Date).ToString('yyyyMMddHHmmss'))"
          Write-Output "$($f.Name) is in use; renamed, delete it after the next sign-in"
        }
      }
    }
    if ($ClearSecret) { Remove-Item -LiteralPath 'HKLM:\SOFTWARE\NOAH\StreamUnlock' -Recurse -Force -ErrorAction SilentlyContinue }
    Write-Output "unregistered$(if ($ClearSecret) { ' and credential cleared' })"
  }
  'status' {
    if (Test-Path -LiteralPath $Exe) { & $Exe status } else { Write-Output 'not installed' }
    foreach ($f in $Files) {
      $p = Join-Path $Dest $f
      if (Test-Path -LiteralPath $p) { Write-Output "$f sha256 $((Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLower())" }
    }
    Write-Output "provider key: $(Test-Path -LiteralPath $CpKey)"
  }
}
