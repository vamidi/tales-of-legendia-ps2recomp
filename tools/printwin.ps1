param([string]$Base = "pw", [string]$Title = "TOLRecomp")
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Drawing;
using System.Runtime.InteropServices;
public class PW {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L,T,RR,B; }
}
"@
[void][PW]::SetProcessDPIAware()
$script:found = [IntPtr]::Zero
$wanted = $Title
$cb = [PW+EnumProc]{
  param($h, $l)
  if (-not [PW]::IsWindowVisible($h)) { return $true }
  $cn = New-Object System.Text.StringBuilder 256
  [void][PW]::GetClassName($h, $cn, 256)
  if ($cn.ToString() -ne 'SDL_app') { return $true }
  $sb = New-Object System.Text.StringBuilder 512
  [void][PW]::GetWindowText($h, $sb, 512)
  if ($sb.ToString() -eq $wanted) { $script:found = $h; return $false }
  return $true
}
[void][PW]::EnumWindows($cb, [IntPtr]::Zero)
if ($found -eq [IntPtr]::Zero) { Write-Output "window not found"; exit 1 }
$r = New-Object PW+R
[void][PW]::GetClientRect($found, [ref]$r)
$w = $r.RR - $r.L; $h2 = $r.B - $r.T
if ($w -le 0 -or $h2 -le 0) { Write-Output "bad client rect"; exit 1 }
$bmp = New-Object System.Drawing.Bitmap $w, $h2
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [PW]::PrintWindow($found, $hdc, 2)
$g.ReleaseHdc($hdc)
$g.Dispose()
# Count non-black pixels as a sanity signal for the caller.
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
