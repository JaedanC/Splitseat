# Try one seat display adapter configuration (VM research helper, elevated): set the driver's
# knobs, start seat 2 fresh, and report what the driver logged.
#   display_try.ps1 -Flags 4 -TransmissionType 10 -MaxMonitors 1
param([int]$Flags = 5, [int]$TransmissionType = 3, [int]$MaxMonitors = 1, [int]$Wait = 15, [int]$SkipConfigUpdate = 0, [int]$ModeCount = 4, [int]$ConfigWidth = 1920, [int]$ConfigHeight = 1080, [int]$ConfigDelayMs = 0,
      [string]$Repo = (Split-Path (Split-Path $PSScriptRoot)))
$k = 'HKLM:\SOFTWARE\Multiseat\SeatDisplay'
New-Item $k -Force | Out-Null
Set-ItemProperty $k Flags $Flags -Type DWord
Set-ItemProperty $k TransmissionType $TransmissionType -Type DWord
Set-ItemProperty $k MaxMonitors $MaxMonitors -Type DWord
Set-ItemProperty $k SkipConfigUpdate $SkipConfigUpdate -Type DWord
Set-ItemProperty $k ModeCount $ModeCount -Type DWord
Set-ItemProperty $k ConfigWidth $ConfigWidth -Type DWord
Set-ItemProperty $k ConfigHeight $ConfigHeight -Type DWord
Set-ItemProperty $k ConfigDelayMs $ConfigDelayMs -Type DWord
Remove-Item C:\Users\Public\MultiseatSeatDisplay.log -ErrorAction SilentlyContinue
foreach ($s in (qwinsta | Select-String 'seat2\s+(\d+)' | ForEach-Object { $_.Matches[0].Groups[1].Value })) { logoff $s }
Start-Sleep 2
& (Join-Path $Repo 'build\debug\bin\MultiseatService.exe') --start-seat 2 | Out-Null
Start-Sleep $Wait
"== flags $Flags, transmission $TransmissionType, monitors $MaxMonitors, skip update $SkipConfigUpdate, modes $ModeCount, config ${ConfigWidth}x$ConfigHeight after $ConfigDelayMs ms"
Get-Content C:\Users\Public\MultiseatSeatDisplay.log -ErrorAction SilentlyContinue | Where-Object { $_ -notmatch 'DLL loaded|DriverEntry|loaded: 0x0' } | Select-Object -Last 16
qwinsta | Select-String 'seat2'
