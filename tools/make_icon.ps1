# make_icon.ps1 <icon.dat (JPEG)> <out.ico>: the game's own icon, from the player's dump, as the exe's icon.
param([string]$In, [string]$Out)
Add-Type -AssemblyName System.Drawing
$src = [System.Drawing.Image]::FromFile((Resolve-Path $In).Path)
$png = @()
$sizes = 256, 64, 48, 32, 16
foreach ($n in $sizes) {
    $b = New-Object System.Drawing.Bitmap $n, $n
    $g = [System.Drawing.Graphics]::FromImage($b)
    $g.InterpolationMode = 'HighQualityBicubic'
    $g.DrawImage($src, 0, 0, $n, $n)
    $g.Dispose()
    $m = New-Object System.IO.MemoryStream
    $b.Save($m, [System.Drawing.Imaging.ImageFormat]::Png)
    $png += , $m.ToArray()
    $b.Dispose()
}
$src.Dispose()
$w = New-Object System.IO.BinaryWriter ([System.IO.File]::Create([System.IO.Path]::GetFullPath([System.IO.Path]::Combine((Get-Location).Path, $Out))))
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$at = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $d = [byte]($sizes[$i] % 256)
    $w.Write($d); $w.Write($d); $w.Write([byte]0); $w.Write([byte]0); $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([uint32]$png[$i].Length); $w.Write([uint32]$at)
    $at += $png[$i].Length
}
foreach ($p in $png) { $w.Write($p) }
$w.Close()