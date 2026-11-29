param([string]$Base = "pa", [string]$Title = "Tales of Legendia")
# PrintWindow capture for any window class (printwin.ps1 is SDL_app-only, for the port).
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Drawing;
using System.Runtime.InteropServices;
public class PA {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L,T,RR,B; }
}
"@
[void][PA]::SetProcessDPIAware()
$script:found = [IntPtr]::Zero
$wanted = $Title
$cb = [PA+EnumProc]{
  param($h, $l)
  if (-not [PA]::IsWindowVisible($h)) { return $true }
  $sb = New-Object System.Text.StringBuilder 512
  [void][PA]::GetWindowText($h, $sb, 512)
  if ($sb.ToString() -eq $wanted) { $script:found = $h; return $false }
  return $true
}
[void][PA]::EnumWindows($cb, [IntPtr]::Zero)
if ($found -eq [IntPtr]::Zero) { Write-Output "window not found"; exit 1 }
$r = New-Object PA+R
[void][PA]::GetClientRect($found, [ref]$r)
$w = $r.RR - $r.L; $h2 = $r.B - $r.T
if ($w -le 0 -or $h2 -le 0) { Write-Output "bad client rect"; exit 1 }
$bmp = New-Object System.Drawing.Bitmap $w, $h2
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [PA]::PrintWindow($found, $hdc, 2)
$g.ReleaseHdc($hdc)
$g.Dispose()
$nz = 0
for ($y = 0; $y -lt $h2; $y += 7) {
  for ($x = 0; $x -lt $w; $x += 7) {
    $c = $bmp.GetPixel($x, $y)
    if ($c.R -gt 8 -or $c.G -gt 8 -or $c.B -gt 8) { $nz++ }
  }
}
$bmp.Save("$Base.png", [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "$Base.png printwindow=$ok ${w}x${h2} nonblack=$nz"
