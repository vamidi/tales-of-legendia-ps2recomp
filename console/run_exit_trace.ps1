$ErrorActionPreference = 'Stop'
Set-Location 'D:\Personal\C++\tales-of-legendia-ps2recomp'
$env:TOL_TITLE_CHAIN='1'
$env:TOL_TITLE_WAKE='1'
$env:TOL_QUIET_XGKICK='1'
$env:TOL_PAD_SCRIPT='console/inputs/startspam.txt'
$env:TOL_TRACE_PC='0x204704,0x2048B0,0x2055B0,0x205F80,0x205FA0'
python .opencode\skills\console-tester\run.py boot --runner "build/tol2/src/runtime/tol.exe" --elf "data/CD/SLUS_212.01" --arg=--gs=sdlgpu --seconds 240 --out console\runs --keep 4000 --cwd "D:/Personal/C++/tales-of-legendia-ps2recomp"
