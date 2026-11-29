param([string]$Base = "shot", [string]$Proc = "pcsx2-qt", [int]$W = 1000, [int]$H = 720)
$ErrorActionPreference = "SilentlyContinue"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class W3 {
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
}
"@
$p = Get-Process $Proc -ErrorAction SilentlyContinue | Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $p) { Write-Output "no process $Proc"; exit 1 }
$h = $p.MainWindowHandle
if ($h -eq 0) { Write-Output "no main window"; exit 1 }
[void][W3]::ShowWindow($h, 9)
[void][W3]::SetWindowPos($h, [IntPtr]0, 0, 0, $W, $H, 0x0040)
Start-Sleep -Milliseconds 200
$fgWnd = [W3]::GetForegroundWindow()
$fgThread = [W3]::GetWindowThreadProcessId($fgWnd, [ref]([uint32]0))
$myThread = [W3]::GetCurrentThreadId()
[void][W3]::AttachThreadInput($myThread, $fgThread, $true)
[void][W3]::BringWindowToTop($h)
[void][W3]::SetForegroundWindow($h)
[void][W3]::AttachThreadInput($myThread, $fgThread, $false)
Start-Sleep -Milliseconds 500
$r = New-Object W3+RECT
[void][W3]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $hh = $r.B - $r.T
if ($w -le 0 -or $hh -le 0) { Write-Output "bad rect"; exit 1 }
$bmp = New-Object System.Drawing.Bitmap($w, $hh)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.L, $r.T, 0, 0, (New-Object System.Drawing.Size($w, $hh)))
$path = "$($Base)_$(Get-Date -Format 'HHmmss').png"
$bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
Write-Output "$path ($w x $hh) rect=$($r.L),$($r.T)"
