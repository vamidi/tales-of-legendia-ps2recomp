$ErrorActionPreference = 'Stop'
Set-Location 'D:\Personal\C++\tales-of-legendia-ps2recomp'
$vcvars = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
$out = cmd /c "`"$vcvars`" >NUL 2>&1 && ninja -C build/tol2 -j 12 tol 2>&1"
$out | Select-String -Pattern 'error|FAILED|Linking' | ForEach-Object { $_.Line }
if ($LASTEXITCODE -ne 0) { Write-Output "BUILD FAILED ($LASTEXITCODE)"; exit 1 }
$env:TOL_TITLE_CHAIN='1'
$env:TOL_TITLE_WAKE='1'
$env:TOL_QUIET_XGKICK='1'
$env:TOL_PAD_SCRIPT='console/inputs/startspam.txt'
$env:TOL_PAD_INJECT='1'
$env:TOL_TRACE_TITLESCR='1'
$env:TOL_GFX_SCREENSHOT_DIR='logs/s214/titlescr2'
$env:TOL_GFX_SCREENSHOT_EVERY='120'
New-Item -ItemType Directory -Force logs\s214\titlescr2 | Out-Null
python .opencode\skills\console-tester\run.py boot --runner "build/tol2/src/runtime/tol.exe" --elf "data/CD/SLUS_212.01" --arg=--gs=sdlgpu --seconds 240 --out console\runs --keep 4000 --cwd "D:/Personal/C++/tales-of-legendia-ps2recomp"
