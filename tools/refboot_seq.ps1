param(
  [string]$Iso = "D:\Personal\C++\tales-of-legendia-ps2recomp\data\Tales of Legendia (USA).iso",
  [string]$OutDir = "D:\Personal\C++\tales-of-legendia-ps2recomp\logs\refseq2",
  [int]$StartSec = 3,
  [int]$EndSec = 45,
  [int]$EveryMs = 1500,
  [int]$WinW = 1120,
  [int]$WinH = 860
)
$ErrorActionPreference = "SilentlyContinue"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class WX {
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
}
"@
[void][WX]::SetProcessDPIAware()

Get-Process pcsx2-qt -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 1500

$exe = "C:\PCSX2-MCP-v1.0.0\pcsx2-qt.exe"
$p = Start-Process -FilePath $exe -ArgumentList @("-fastboot", "`"$Iso`"") -PassThru
Write-Output "launched pid=$($p.Id)"

function Place-Window($h) {
    [void][WX]::ShowWindow($h, 9)
    [void][WX]::SetWindowPos($h, [IntPtr]0, 0, 0, $WinW, $WinH, 0x0040)
    [void][WX]::BringWindowToTop($h)
    $fg = [WX]::GetForegroundWindow()
    $ft = [WX]::GetWindowThreadProcessId($fg, [ref]([uint32]0))
    $mt = [WX]::GetCurrentThreadId()
    [void][WX]::AttachThreadInput($mt, $ft, $true)
    [void][WX]::SetForegroundWindow($h)
    [void][WX]::AttachThreadInput($mt, $ft, $false)
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$next = $StartSec * 1000
$screen = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
while ($sw.Elapsed.TotalMilliseconds -lt $EndSec * 1000) {
    if ($sw.Elapsed.TotalMilliseconds -lt $next) { Start-Sleep -Milliseconds 100; continue }
    $t = $sw.Elapsed.TotalSeconds
    $next += $EveryMs
    $proc = Get-Process pcsx2-qt -ErrorAction SilentlyContinue | Sort-Object StartTime -Descending | Select-Object -First 1
    if (-not $proc) { Write-Output "process gone at $([math]::Round($t,1))s"; break }
    $h = $proc.MainWindowHandle
    if ($h -eq 0) { Write-Output ("t={0:F1} no window yet" -f $t); continue }
    Place-Window $h
    Start-Sleep -Milliseconds 90
    $r = New-Object WX+RECT
    [void][WX]::GetWindowRect($h, [ref]$r)
    $x = [math]::Max(0, $r.L); $y = [math]::Max(0, $r.T)
    $x2 = [math]::Min($screen.Width, $r.R); $y2 = [math]::Min($screen.Height, $r.B)
    $w = $x2 - $x; $hh = $y2 - $y
    if ($w -le 8 -or $hh -le 8) { Write-Output ("t={0:F1} offscreen rect {1},{2},{3},{4}" -f $t, $r.L, $r.T, $r.R, $r.B); continue }
    $bmp = New-Object System.Drawing.Bitmap($w, $hh)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($x, $y, 0, 0, (New-Object System.Drawing.Size($w, $hh)))
    $name = Join-Path $OutDir ("t{0:d3}.png" -f [int]$t)
    $bmp.Save($name, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Output ("captured t={0,5:F1}s ${w}x${hh} -> {1}" -f $t, (Split-Path $name -Leaf))
}
Write-Output "done"
