# Headless benchmark: runs the first mission (uncapped, nothing on screen, muted) and
# summarises fcfix's frame-time reports for the menu and mission phases.
#
#   tools\bench.ps1 -Label baseline [-Affinity 1] [-Env @{FCFIX_SOMETHING='1'}]
param(
    [string]$Label = 'run',
    [string]$Affinity = '',
    [hashtable]$Env = @{},
    [string]$Aspect = '16:9'
)
foreach ($k in $Env.Keys) { Set-Item "Env:$k" $Env[$k] }
try {
    & "$PSScriptRoot\mission-test.ps1" -Extra '52000:move=150/0,54000:move=-300/0' -Shots t48500 -Seconds 62 `
        -Aspect $Aspect -Affinity $Affinity -Out "$PSScriptRoot\..\build\shots\bench" | Out-Null
} finally {
    foreach ($k in $Env.Keys) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
}
$log = Get-Content "$PSScriptRoot\..\game\fcfix.log"
$rows = foreach ($line in $log) {
    if ($line -match '^\[\s*([\d.]+)\] frames \(3s\): (\d+), avg ([\d.]+) fps \(([\d.]+) ms\), 99% under ([\d.]+) ms, worst ([\d.]+) ms') {
        [pscustomobject]@{ t = [double]$Matches[1]; fps = [double]$Matches[3]; p99 = [double]$Matches[5]; worst = [double]$Matches[6] }
    }
}
# The mission phase is the last ~4 reports (after the objectives screen closes).
$mission = $rows | Select-Object -Last 4
$menu = $rows | Select-Object -Skip 2 -First 3
function Summ($r) {
    if (-not $r) { return 'n/a' }
    "{0,6:N0} fps avg, 99% frames under {1,5:N2} ms, worst {2,6:N1} ms" -f ($r | Measure-Object fps -Average).Average,
        ($r | Measure-Object p99 -Maximum).Maximum, ($r | Measure-Object worst -Maximum).Maximum
}
"{0,-22} menu:    {1}" -f $Label, (Summ $menu)
"{0,-22} mission: {1}" -f $Label, (Summ $mission)
