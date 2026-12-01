# Upscales dumped textures (game\textures\dump\*.png) with Real-ESRGAN into game\textures\.
# Each texture is upscaled laid out 3x3 and the middle is cropped, so tiling textures
# (terrain) still join seamlessly at their edges.
#   tools\upscale-textures.ps1 [-Scale 4] [-Model realesrgan-x4plus] [-Filter '256x256*']
param(
    [int]$Scale = 4,
    [string]$Model = 'realesrgan-x4plus',
    [string]$Filter = '*.png',
    [string]$Exe = 'C:\development\realesrgan\realesrgan-ncnn-vulkan.exe',
    [string]$Dump = "$PSScriptRoot\..\game\textures\dump",
    [string]$OutDir = "$PSScriptRoot\..\game\textures"
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$work = Join-Path ([IO.Path]::GetTempPath()) "fc-upscale-$PID"
$tiled = New-Item -ItemType Directory -Force "$work\in"
$up = New-Item -ItemType Directory -Force "$work\out"
$files = Get-ChildItem $Dump -Filter $Filter
foreach ($f in $files) {
    $im = [Drawing.Image]::FromFile($f.FullName)
    $w = $im.Width; $h = $im.Height
    $bmp = New-Object Drawing.Bitmap (3 * $w), (3 * $h), ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.CompositingMode = 'SourceCopy'
    foreach ($y in 0..2) { foreach ($x in 0..2) { $g.DrawImage($im, $x * $w, $y * $h, $w, $h) } }
    $g.Dispose(); $im.Dispose()
    $bmp.Save("$tiled\$($f.Name)", [Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}
& $Exe -i $tiled -o $up -n $Model -s $Scale -f png 2>&1 | Out-Null
$done = 0
foreach ($f in $files) {
    $src = "$up\$($f.Name)"
    if (-not (Test-Path $src)) { Write-Warning "no output for $($f.Name)"; continue }
    $big = [Drawing.Image]::FromFile($src)
    $w = $big.Width / 3; $h = $big.Height / 3
    $crop = New-Object Drawing.Bitmap $w, $h, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($crop)
    $g.CompositingMode = 'SourceCopy'
    $g.DrawImage($big, (New-Object Drawing.Rectangle 0, 0, $w, $h), (New-Object Drawing.Rectangle $w, $h, $w, $h), 'Pixel')
    $g.Dispose(); $big.Dispose()
    $crop.Save((Join-Path $OutDir $f.Name), [Drawing.Imaging.ImageFormat]::Png)
    $crop.Dispose()
    $done++
}
Remove-Item -Recurse -Force $work
"$done of $($files.Count) texture(s) upscaled ${Scale}x into $OutDir"
