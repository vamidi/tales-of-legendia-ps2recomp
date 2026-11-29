param([string]$Base = "shot", [string]$Proc = "pcsx2-qt", [int]$W = 0, [int]$H = 0)
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class WC {
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
}
"@
[void][WC]::SetProcessDPIAware()
$p = Get-Process $Proc -ErrorAction SilentlyContinue | Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $p) { Write-Output "no process $Proc"; exit 1 }
$h = $p.MainWindowHandle
if ($h -eq 0) { $p.Refresh(); $h = $p.MainWindowHandle }
if ($h -eq 0) { Write-Output "no main window"; exit 1 }
[void][WC]::ShowWindow($h, 9)
[void][WC]::BringWindowToTop($h)
$fgWnd = [WC]::GetForegroundWindow()
$fgThread = [WC]::GetWindowThreadProcessId($fgWnd, [ref]([uint32]0))
$myThread = [WC]::GetCurrentThreadId()
[void][WC]::AttachThreadInput($myThread, $fgThread, $true)
[void][WC]::SetForegroundWindow($h)
[void][WC]::AttachThreadInput($myThread, $fgThread, $false)
Start-Sleep -Milliseconds 150
$cr = New-Object WC+RECT
if (-not [WC]::GetClientRect($h, [ref]$cr)) { Write-Output "no client rect"; exit 1 }
$pt = New-Object WC+POINT
$pt.X = 0; $pt.Y = 0
[void][WC]::ClientToScreen($h, [ref]$pt)
$w = $cr.R - $cr.L; $hh = $cr.B - $cr.T
if ($w -le 8 -or $hh -le 8) { Write-Output "bad client rect ${w}x${hh}"; exit 1 }
$bmp = New-Object System.Drawing.Bitmap($w, $hh)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($pt.X, $pt.Y, 0, 0, (New-Object System.Drawing.Size($w, $hh)))
$path = "$($Base).png"
$bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
Write-Output "$path client=${w}x${hh} at=$($pt.X),$($pt.Y)"
