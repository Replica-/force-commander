# Runs the game headless (hidden desktop, nothing on screen) and converts the
# screenshots fcfix.dll saves to PNG.
#
#   tools\headless-test.ps1 -Seconds 30 -Shots t8000,t15000 [-Size 0] [-Out shots\run1]
#   Shots: a number is a frame; "t<ms>" is time since the game window was set up.
param(
    [int]$Seconds = 30,
    [string[]]$Shots = @('t8000', 't15000'),
    [int]$Size = -1,
    [string]$InputScript = '',   # e.g. '8000:click,9000:key=27'
    [string]$Aspect = '',        # e.g. '16:9': widescreen for this run; PNGs are stretched to it
    [string]$Affinity = '',      # e.g. '0' (all cores) or '1': CPU mask for this run
    [string]$Out = "$PSScriptRoot\..\build\shots",
    [string]$Game = "$PSScriptRoot\..\game"
)
$ErrorActionPreference = 'Stop'
$Game = (Resolve-Path $Game).Path
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
Get-ChildItem $Game -Filter 'fcfix_shot_*.bmp' | Remove-Item

$args = @('--headless', "--seconds=$Seconds", "--shots=$($Shots -join ',')")
if ($Size -ge 0) { $args += "--size=$Size" }
if ($InputScript) { $args += "--input=$InputScript" }
if ($Aspect) { $args += "--aspect=$Aspect" }
if ($Affinity) { $args += "--affinity=$Affinity" }
if ($env:FCTEST_SPLIT_THREADS) { $args += "--split-threads=$($env:FCTEST_SPLIT_THREADS)" }
$ratio = 0
if ($Aspect -match '^(\d+(?:\.\d+)?):(\d+(?:\.\d+)?)$') { $ratio = [double]$Matches[1] / [double]$Matches[2] }
elseif ($Aspect -match '^\d+(\.\d+)?$') { $ratio = [double]$Aspect }
$p = Start-Process "$Game\FCLauncher.exe" -ArgumentList $args -PassThru
if (-not $p.WaitForExit(($Seconds + 60) * 1000)) {
    # Should never happen: the launcher closes the game itself. Clean up anyway.
    Get-Process focom, FCLauncher -ErrorAction SilentlyContinue | Stop-Process -Force
    throw "launcher did not finish in time"
}
"launcher exit code: $($p.ExitCode)"
if ($p.ExitCode -ne 0) { Get-Content "$Game\fclauncher.log" | Select-String 'ERROR' | % Line }

Add-Type -AssemblyName System.Drawing
foreach ($bmp in Get-ChildItem $Game -Filter 'fcfix_shot_*.bmp') {
    $name = $bmp.BaseName
    if ($name -match '^fcfix_shot_10+(\d+)$' -and $name.Length -ge 20) { $name = 'shot_t' + [int]$Matches[1] }
    $png = Join-Path $Out ($name + '.png')
    $img = [System.Drawing.Image]::FromFile($bmp.FullName)
    if ($ratio -gt 1.34 -and $name -notmatch 'present') {  # present shots are dgVoodoo's real output
        # Show it as the wide screen would: dgVoodoo stretches the frame to the display.
        $wide = New-Object System.Drawing.Bitmap ([int]($img.Height * $ratio)), $img.Height
        $g = [System.Drawing.Graphics]::FromImage($wide)
        $g.InterpolationMode = 'HighQualityBilinear'
        $g.DrawImage($img, 0, 0, $wide.Width, $wide.Height)
        $wide.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
        $wide.Dispose()
    } else {
        $img.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
    }
    $img.Dispose()
    Remove-Item $bmp.FullName
    "screenshot: $png"
}
