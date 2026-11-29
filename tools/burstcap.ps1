param([string]$Prefix = "burst", [int]$TargetPid = 0, [int]$Count = 25, [int]$DelayMs = 60,
      [int]$StartDelayMs = 1200)
# Burst-capture a window's client area in ONE process (PrintWindow per frame), so a
# short phase (the startup cards last ~2 s here) can be sampled without paying a
# PowerShell start-up per shot.
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Drawing;
using System.Runtime.InteropServices;
public class BC {
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L,T,RR,B; }
}
"@
[void][BC]::SetProcessDPIAware()
$proc = Get-Process -Id $TargetPid
if (-not $proc) { Write-Output "no process"; exit 1 }
$h = $proc.MainWindowHandle
if ($h -eq [IntPtr]::Zero) { Write-Output "no window"; exit 1 }
$r = New-Object BC+R
[void][BC]::GetClientRect($h, [ref]$r)
$w = $r.RR - $r.L; $h2 = $r.B - $r.T
if ($w -le 0 -or $h2 -le 0) { Write-Output "bad rect"; exit 1 }
Start-Sleep -Milliseconds $StartDelayMs
for ($i = 1; $i -le $Count; $i++) {
  $bmp = New-Object System.Drawing.Bitmap $w, $h2
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc()
  [void][BC]::PrintWindow($h, $hdc, 2)
  $g.ReleaseHdc($hdc)
  $g.Dispose()
  $path = "{0}_{1:D3}.png" -f $Prefix, $i
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
  $bmp.Dispose()
  Start-Sleep -Milliseconds $DelayMs
}
Write-Output "captured $Count frames to ${Prefix}_*.png"
