# Combines PNG screenshots side by side (scaled to a common height) for quick review.
#   tools\strip.ps1 -Files a.png,b.png -Out strip.png [-Height 360]
param([string[]]$Files, [string]$Out, [int]$Height = 360)
Add-Type -AssemblyName System.Drawing
$imgs = $Files | % { [System.Drawing.Image]::FromFile((Resolve-Path $_).Path) }
$widths = $imgs | % { [int]($_.Width * $Height / $_.Height) }
$total = [int](($widths | Measure-Object -Sum).Sum + 8 * ($imgs.Count - 1))
$bmp = New-Object System.Drawing.Bitmap $total, $Height
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.Clear([System.Drawing.Color]::Magenta)
$x = 0
for ($i = 0; $i -lt $imgs.Count; $i++) { $g.DrawImage($imgs[$i], $x, 0, $widths[$i], $Height); $x += $widths[$i] + 8 }
$bmp.Save($Out)
$imgs | % Dispose
"strip: $Out"
