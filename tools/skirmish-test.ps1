# Headless: host a skirmish (tools\nav-skirmish.txt: Multiplayer -> TCP/IP -> Host, one
# computer opponent, Rebels on The Dune Sea, in the mission at ~60 s), then run extra input
# steps and take screenshots. Retries when the menu route misses; a run counts when fcfix
# logged the mission layout.
#
#   tools\skirmish-test.ps1 -Extra '64000:hold=87/6000' -Shots t63500,t70500 -Out build\shots\x
param(
    [string]$Extra = '',
    [string[]]$Shots = @('t64000'),
    [string]$Aspect = '16:9',
    [int]$Seconds = 80,
    [string]$Out = "$PSScriptRoot\..\build\shots\skirmish",
    [int]$Tries = 4,
    [string]$Game = "$PSScriptRoot\..\game"
)
$nav = (Get-Content "$PSScriptRoot\nav-skirmish.txt" -Raw).Trim()
if ($Extra) { $nav = "$nav,$Extra" }
$log = "$Game\fcfix.log"
if (-not $env:FCFIX_FREE_CURSOR) { $env:FCFIX_FREE_CURSOR = '1'; $setCursor = $true }
try {
    for ($i = 1; $i -le $Tries; $i++) {
        & "$PSScriptRoot\headless-test.ps1" -Seconds $Seconds -Shots $Shots -InputScript $nav -Aspect $Aspect -Out $Out -Game $Game | Out-Null
        if (Select-String -Path $log -Pattern 'Compact HUD: mission' -Quiet) { "in skirmish (try $i)"; return }
        "menu route missed (try $i)"
    }
    throw "could not reach the skirmish in $Tries tries"
} finally {
    if ($setCursor) { Remove-Item Env:FCFIX_FREE_CURSOR }
}
