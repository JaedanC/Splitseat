# Run display_try.ps1 under an IddCx trace and print the framework's decoded messages
# (needs C:\Users\jaeca\tmf from the public IddCx.pdb; see README). VM research helper, elevated.
param([int]$Flags = 5, [int]$TransmissionType = 3, [int]$MaxMonitors = 1, [int]$Wait = 15, [int]$SkipConfigUpdate = 0, [int]$ModeCount = 4)
$t = "C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64"
$etl = "C:\Users\jaeca\idd.etl"; $txt = "C:\Users\jaeca\idd.txt"
Remove-Item $etl, $txt -ErrorAction SilentlyContinue
logman stop iddtrace -ets 2>$null | Out-Null
logman start iddtrace -p "{D92BCB52-FA78-406F-A9A5-2037509FADEA}" 0xffffffffffffffff 0xff -ets -o $etl | Out-Null
& (Join-Path $PSScriptRoot 'display_try.ps1') -Flags $Flags -TransmissionType $TransmissionType -MaxMonitors $MaxMonitors -Wait $Wait -SkipConfigUpdate $SkipConfigUpdate -ModeCount $ModeCount
logman stop iddtrace -ets | Out-Null
& "$t\tracefmt.exe" $etl -p C:\Users\jaeca\tmf -o $txt -nosummary 2>&1 | Out-Null
"== IddCx says"
Get-Content $txt | ForEach-Object { $_ -replace '^\[\d+\][0-9A-F.]+::\S+\s+', '' } |
    Where-Object { $_ -match 'Throwing|error|Error|Msg|Exit, status=0xc|Monitor|SwapChain|Adapter' -and $_ -notmatch 'Feature_' } | Select-Object -First 30
