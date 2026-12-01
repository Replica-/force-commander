# Writes a test profile whose progress slot (flag at 0x14, length-prefixed string at
# 0x769) names a mission, starts Campaign headless and screenshots the loading screen.
#   tools\profile-mission.ps1 -Text miss5 -Flag 1 -Out build\shots\pm_miss5
param([string]$Text, [int]$Flag = 1, [string]$Out, [string]$Template = "$PSScriptRoot\..\game\Resource\Players\FoCom000.sfe.cheat")
$profile = "$PSScriptRoot\..\game\Resource\Players\FoCom000.sfe"
if (-not (Test-Path $Template)) { Copy-Item $profile $Template }
$b = [IO.File]::ReadAllBytes($Template)
[BitConverter]::GetBytes([int]$Flag).CopyTo($b, 0x14)
for ($i = 0x76d; $i -lt $b.Length; $i++) { $b[$i] = 0 }
[BitConverter]::GetBytes([int]$Text.Length).CopyTo($b, 0x769)
[Text.Encoding]::ASCII.GetBytes($Text).CopyTo($b, 0x76d)
[IO.File]::WriteAllBytes($profile, $b)
$in = '9000:move=-700/-700,11000:move=330/180,12500:click,16000:move=-700/-700,18000:move=155/157,19500:click,21000:move=-700/-700,23000:move=711/527,24500:click,27000:move=-700/-700,29000:move=242/179,30500:click'
& "$PSScriptRoot\headless-test.ps1" -Seconds 60 -Shots t36000,t45000,t55000 -InputScript $in -Out $Out | Out-Null
