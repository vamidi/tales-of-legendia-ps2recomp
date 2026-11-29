param([string]$Base = "pc", [int]$TargetPid = 0)
# PrintWindow capture for a PID's main window, whatever its title/class.
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Drawing;
using System.Runtime.InteropServices;
public class PP {
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L,T,RR,B; }
}
"@
[void][PP]::SetProcessDPIAware()
$proc = Get-Process -Id $TargetPid
if (-not $proc) { Write-Output "no process"; exit 1 }
$h = $proc.MainWindowHandle
if ($h -eq [IntPtr]::Zero) { Write-Output "no main window"; exit 1 }
$r = New-Object PP+R
[void][PP]::GetClientRect($h, [ref]$r)
$w = $r.RR - $r.L; $h2 = $r.B - $r.T
if ($w -le 0 -or $h2 -le 0) { Write-Output "bad client rect"; exit 1 }
$bmp = New-Object System.Drawing.Bitmap $w, $h2
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [PP]::PrintWindow($h, $hdc, 2)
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
Write-Output "$Base.png printwindow=$ok ${w}x${h2} nonblack=$nz title=$($proc.MainWindowTitle)"

