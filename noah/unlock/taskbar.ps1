<#
.SYNOPSIS
  Turn taskbar auto-hide off for a stream and restore it afterwards (runs as the signed-in user).

.DESCRIPTION
  taskbar.ps1 off       If auto-hide is on, turn it off and remember that it was on.
  taskbar.ps1 restore   If 'off' turned it off, turn auto-hide back on.
  taskbar.ps1 status    Print the current state.

  Why: with auto-hide on, Windows keeps a 1-2 px strip at the bottom edge for the hidden taskbar,
  and Steam Big Picture's borderless window leaves it showing for the whole stream. With auto-hide
  off, Big Picture covers the taskbar completely.

  Used as a Sunshine prep command for the Steam Big Picture app (do: off, undo: restore). Uses
  SHAppBarMessage(ABM_SETSTATE), which applies at once without restarting Explorer.
  The marker file is %LOCALAPPDATA%\NOAH\taskbar-autohide-was-on.
#>
[CmdletBinding()]
param([Parameter(Mandatory, Position = 0)][ValidateSet('off', 'restore', 'status')][string]$Mode)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NoahTaskbar {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int l, t, r, b; }
  [StructLayout(LayoutKind.Sequential)] public struct APPBARDATA {
    public int cbSize; public IntPtr hWnd; public uint uCallbackMessage; public uint uEdge; public RECT rc; public IntPtr lParam;
  }
  [DllImport("shell32.dll")] static extern UIntPtr SHAppBarMessage(uint msg, ref APPBARDATA d);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindow(string c, string w);
  static APPBARDATA Data() {
    var d = new APPBARDATA(); d.cbSize = Marshal.SizeOf(typeof(APPBARDATA)); d.hWnd = FindWindow("Shell_TrayWnd", null); return d;
  }
  public static uint Get() { var d = Data(); return (uint) SHAppBarMessage(4, ref d); }
  public static void Set(uint state) { var d = Data(); d.lParam = (IntPtr) state; SHAppBarMessage(10, ref d); }
}
'@
$ABS_AUTOHIDE = 1
$marker = Join-Path $env:LOCALAPPDATA 'NOAH\taskbar-autohide-was-on'
$state = [NoahTaskbar]::Get()

switch ($Mode) {
  'off' {
    if ($state -band $ABS_AUTOHIDE) {
      New-Item -ItemType Directory -Force (Split-Path $marker) | Out-Null
      Set-Content -LiteralPath $marker -Value (Get-Date).ToString('o')
      [NoahTaskbar]::Set($state -band (-bnot $ABS_AUTOHIDE))
    }
  }
  'restore' {
    if (Test-Path -LiteralPath $marker) {
      [NoahTaskbar]::Set($state -bor $ABS_AUTOHIDE)
      Remove-Item -LiteralPath $marker -Force
    }
  }
}
$now = [NoahTaskbar]::Get()
"autohide=$([bool]($now -band $ABS_AUTOHIDE)) marker=$(Test-Path -LiteralPath $marker)"
