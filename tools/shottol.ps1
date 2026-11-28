param([string]$Base = "tolshot", [string]$Title = "TOLRecomp")
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public class TOLW {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
}
"@
[void][TOLW]::SetProcessDPIAware()
$target = [IntPtr]::Zero
$found = ""
$wanted = $Title
$cb = [TOLW+EnumProc]{
  param($h, $l)
  if (-not [TOLW]::IsWindowVisible($h)) { return $true }
  $sb = New-Object System.Text.StringBuilder 512
  [void][TOLW]::GetWindowText($h, $sb, 512)
  $t = $sb.ToString()
  if ($t -eq $wanted -or $t -like "*$wanted*") {
    $script:target = $h
    $script:found = $t
    return $false
  }
  return $true
}
[void][TOLW]::EnumWindows($cb, [IntPtr]::Zero)
if ($target -eq [IntPtr]::Zero) { Write-Output "window '$Title' not found"; exit 1 }
$r = New-Object TOLW+RECT
[void][TOLW]::GetClientRect($target, [ref]$r)
$p = New-Object TOLW+POINT
[void][TOLW]::ClientToScreen($target, [ref]$p)
$w = $r.R - $r.L; $h2 = $r.B - $r.T
[void][TOLW]::ShowWindow($target, 9)
[void][TOLW]::SetForegroundWindow($target)
Start-Sleep -Milliseconds 350
$bmp = New-Object System.Drawing.Bitmap $w, $h2
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($p.X, $p.Y, 0, 0, (New-Object System.Drawing.Size $w, $h2))
$out = "$Base.png"
$bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
Write-Output "$out '$found' client=${w}x${h2} at=$($p.X),$($p.Y)"
