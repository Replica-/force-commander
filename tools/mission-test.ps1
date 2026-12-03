# Headless: click into the first campaign mission (tools\nav-desert-training.txt), then run
# extra input steps and take screenshots. Retries when the menu route misses (menu timing
# varies from run to run). A run counts as "in the mission" when the first screenshot shows
# the mission HUD's yellow radar cone (bottom-left corner).
#
#   tools\mission-test.ps1 -Extra '50000:move=-50/0' -Shots t52000 -Aspect 16:9 -Out build\shots\x
param(
    [string]$Extra = '',
    [string[]]$Shots = @('t50000'),
    [string]$Aspect = '16:9',
    [int]$Seconds = 60,
    [string]$Out = "$PSScriptRoot\..\build\shots\mission",
    [int]$Tries = 3,
    [string]$Affinity = '',
    [string]$Game = "$PSScriptRoot\..\game",  # e.g. ..\game2 (second test copy)
    [int]$Size = -1                           # game resolution index (-1 = as configured)
)
Add-Type -AssemblyName System.Drawing
$nav = (Get-Content "$PSScriptRoot\nav-desert-training.txt" -Raw).Trim()
if ($Extra) { $nav = "$nav,$Extra" }

function Test-MissionHud([string]$png) {
    if (-not (Test-Path $png)) { return $false }
    $img = New-Object System.Drawing.Bitmap $png
    try {
        # Radar cone: bottom-left, roughly x 3%..25%, y 75%..98% of the frame (smaller and
        # further into the corner with the compact HUD).
        $yellow = 0; $total = 0
        for ($y = [int]($img.Height * 0.75); $y -lt [int]($img.Height * 0.99); $y += 2) {
            for ($x = [int]($img.Width * 0.01); $x -lt [int]($img.Width * 0.25); $x += 2) {
                $c = $img.GetPixel($x, $y); $total++
                if ($c.R -gt 170 -and $c.G -gt 140 -and $c.B -lt 90) { $yellow++ }
            }
        }
        return ($yellow / $total) -gt 0.004
    } finally { $img.Dispose() }
}

for ($i = 1; $i -le $Tries; $i++) {
    & "$PSScriptRoot\headless-test.ps1" -Seconds $Seconds -Shots $Shots -InputScript $nav -Aspect $Aspect -Affinity $Affinity -Game $Game -Size $Size -Out $Out | Out-Null
    $first = Join-Path $Out ("shot_" + ($Shots[0]) + ".png")
    if (Test-MissionHud $first) { "in mission (try $i)"; return }
    "menu route missed (try $i)"
}
throw "could not reach the mission in $Tries tries"
