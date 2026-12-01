# Headless: writes a modified copy of the player profile (dword value at a range of
# offsets), opens the player screen and screenshots it, then restores the profile.
#   tools\profile-probe.ps1 -From 0x14 -To 0x768 -Value 1 -Out build\shots\probe1
param([int]$From, [int]$To, [int]$Value = 1, [string]$Out)
$profile = "$PSScriptRoot\..\game\Resource\Players\FoCom000.sfe"
$backup = "$profile.fcbak"
if (-not (Test-Path $backup)) { Copy-Item $profile $backup }
try {
    $b = [IO.File]::ReadAllBytes($backup)
    for ($o = $From; $o + 4 -le $To; $o += 4) {
        $isName = ($o -lt 0x14) -or ($o -ge 0x768)
        if (-not $isName) { [BitConverter]::GetBytes([int]$Value).CopyTo($b, $o) }
    }
    [IO.File]::WriteAllBytes($profile, $b)
    $in = '9000:move=-1000/-1000,10000:move=300/175,12000:click,14000:click'
    & "$PSScriptRoot\headless-test.ps1" -Seconds 22 -Shots t19000 -InputScript $in -Out $Out | Out-Null
} finally {
    Copy-Item $backup $profile -Force
}
