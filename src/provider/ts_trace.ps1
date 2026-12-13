# Start seat 2 once with the seat display under termsrv/session/display event traces and print
# the decoded events (manifest providers; no symbols needed). VM research helper, elevated.
param([int]$Wait = 12, [string]$Hwid = 'MultiseatSeatDisplay')
$etl = 'C:\Users\jaeca\ts.etl'; $xml = 'C:\Users\jaeca\ts.xml'
Remove-Item $etl, $xml -ErrorAction SilentlyContinue
$ws = 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat'
$prev = (Get-ItemProperty $ws).SpikeIddHardwareId
Set-ItemProperty $ws SpikeIddHardwareId $Hwid
$providers = '{5283d5f6-65b5-425f-a30b-f16c057d6b57}', '{C76BAA63-AE81-421C-B425-340B4B24157F}', '{5D896912-022D-40AA-A3A8-4FA5515C76D7}', '{F1394DE0-32C7-4A76-A6DE-B245E48F4615}',
             '{966CD1C0-3F69-42AD-9877-517DCE8462B4}', '{9E9BBA3C-2E38-40CB-99F4-9E8281425164}', '{DBE9B383-7CF3-4331-91CC-A3CB16A3B538}'
logman stop tstrace -ets 2>$null | Out-Null
logman create trace tstrace -ets -o $etl -bs 512 -nb 32 64 -p $providers[0] 0xffffffffffffffff 0x5 | Out-Null
foreach ($p in $providers | Select-Object -Skip 1) { logman update trace tstrace -ets -p $p 0xffffffffffffffff 0x5 | Out-Null }
foreach ($s in (qwinsta | Select-String 'seat2\s+(\d+)' | ForEach-Object { $_.Matches[0].Groups[1].Value })) { logoff $s }
Start-Sleep 3
$repo = Split-Path (Split-Path $PSScriptRoot)
& (Join-Path $repo 'build\debug\bin\MultiseatService.exe') --start-seat 2 | Out-Null
Start-Sleep $Wait
logman stop tstrace -ets | Out-Null
Set-ItemProperty $ws SpikeIddHardwareId $prev
tracerpt $etl -o $xml -of XML -y 2>&1 | Out-Null
$x = [xml](Get-Content $xml -Raw)
$x.Events.Event | Where-Object { $_.System.Provider.Name } | ForEach-Object {
    $d = ($_.EventData.Data | ForEach-Object { "$($_.Name)=$($_.InnerText)" }) -join ' '
    $m = if ($_.RenderingInfo.Message) { $_.RenderingInfo.Message -replace '\s+', ' ' } else { $d }
    '{0} {1,-42} {2,5} {3}' -f $_.System.TimeCreated.SystemTime.Substring(11, 12), ($_.System.Provider.Name -replace 'Microsoft-Windows-', ''), $_.System.EventID, $m.Substring(0, [Math]::Min(200, $m.Length))
}
