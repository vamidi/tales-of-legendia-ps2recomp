$ErrorActionPreference = 'Stop'
Set-Location 'D:\Personal\C++\tales-of-legendia-ps2recomp'
$env:TOL_TITLE_CHAIN='1'
$env:TOL_TITLE_WAKE='1'
$env:TOL_QUIET_XGKICK='1'
$env:TOL_PAD_SCRIPT='console/inputs/startspam.txt'
$env:TOL_PAD_INJECT='1'
Write-Output "starting tol.exe - close the game window to end this run"
& '.\build\tol2\src\runtime\tol.exe' '.\data\CD\SLUS_212.01' '--gs=sdlgpu'
Write-Output "tol.exe exited with $LASTEXITCODE"
