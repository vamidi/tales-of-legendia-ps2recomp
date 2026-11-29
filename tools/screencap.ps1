param([string]$Base = "scr", [string]$Title = "TOLRecomp")
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Drawing;
using System.Runtime.InteropServices;
public class SC {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RC r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct RC { public int L,T,R,B; }
}
"@
[void][SC]::SetProcessDPIAware()
$script:found = [IntPtr]::Zero
$cb = [SC+EnumProc]{
  param($h, $l)
  if (-not [SC]::IsWindowVisible($h)) { return $true }
  $cn = New-Object System.Text.StringBuilder 256
  [void][SC]::GetClassName($h, $cn, 256)
  if ($cn.ToString() -ne 'SDL_app') { return $true }
  $sb = New-Object System.Text.StringBuilder 512
  [void][SC]::GetWindowText($h, $sb, 512)
  if ($sb.ToString() -eq $Title) { $script:found = $h; return $false }
  return $true
}
[void][SC]::EnumWindows($cb, [IntPtr]::Zero)
if ($found -eq [IntPtr]::Zero) { Write-Output "window not found"; exit 1 }
[void][SC]::ShowWindow($found, 9)
[void][SC]::BringWindowToTop($found)
[void][SC]::SetForegroundWindow($found)
Start-Sleep -Milliseconds 400
$r = New-Object SC+RC
[void][SC]::GetWindowRect($found, [ref]$r)
$w = $r.R - $r.L; $h2 = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $h2
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.L, $r.T, 0, 0, (New-Object System.Drawing.Size $w, $h2))
$g.Dispose()
$nz = 0
for ($y = 0; $y -lt $h2; $y += 7) { for ($x = 0; $x -lt $w; $x += 7) { $c = $bmp.GetPixel($x, $y); if ($c.R -gt 8 -or $c.G -gt 8 -or $c.B -gt 8) { $nz++ } } }
$bmp.Save("$Base.png", [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "$Base.png ${w}x${h2} at $($r.L),$($r.T) nonblack=$nz"
