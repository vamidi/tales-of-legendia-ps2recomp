param(
  [string]$Dir = "D:\Personal\C++\tales-of-legendia-ps2recomp\logs\refseq",
  [string]$Out = "D:\Personal\C++\tales-of-legendia-ps2recomp\logs\refseq\montage.png",
  [int]$SrcX = 0, [int]$SrcY = 40, [int]$SrcW = 980, [int]$SrcH = 895,
  [int]$Cols = 3, [int]$CellW = 326, [int]$CellH = 298
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$files = Get-ChildItem -Path $Dir -Filter "t*.png" | Sort-Object Name
$rows = [math]::Ceiling($files.Count / $Cols)
$bmp = New-Object System.Drawing.Bitmap(($Cols * $CellW), ($rows * $CellH))
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.Clear([System.Drawing.Color]::FromArgb(40, 40, 40))
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$font = New-Object System.Drawing.Font("Consolas", 14, [System.Drawing.FontStyle]::Bold)
$brush = [System.Drawing.Brushes]::Yellow
$i = 0
foreach ($f in $files) {
  $src = [System.Drawing.Image]::FromFile($f.FullName)
  $col = $i % $Cols; $row = [math]::Floor($i / $Cols)
  $dst = New-Object System.Drawing.Rectangle(($col * $CellW), ($row * $CellH), $CellW, $CellH)
  $cropX = [math]::Min($SrcX, $src.Width - 1); $cropY = [math]::Min($SrcY, $src.Height - 1)
  $cropW = [math]::Min($SrcW, $src.Width - $cropX); $cropH = [math]::Min($SrcH, $src.Height - $cropY)
  $srcRect = New-Object System.Drawing.Rectangle($cropX, $cropY, $cropW, $cropH)
  $g.DrawImage($src, $dst, $srcRect, [System.Drawing.GraphicsUnit]::Pixel)
  $g.DrawString($f.BaseName, $font, $brush, ($col * $CellW + 4), ($row * $CellH + 2))
  $src.Dispose()
  $i++
}
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "$Out ($($files.Count) frames, ${Cols}x${rows})"

