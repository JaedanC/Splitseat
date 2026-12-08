# Spike stand-in for the service's job (run as SYSTEM via a scheduled task, before 'connect'):
# open a seat's virtual keyboard/mouse from kernel mode (MultiseatAccessCtl open-for), put the
# handles into termsrv's svchost, and tell the provider their values (it returns them from
# GetInputHandles). Result: C:\ProgramData\Multiseat\spike\broker.txt
param([string]$Keyboard = 'KBD92', [string]$Mouse = 'MOU92', [string]$Repo = (Split-Path (Split-Path $PSScriptRoot)))
$out = 'C:\ProgramData\Multiseat\spike\broker.txt'
$ws = 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat'
$ctl = Join-Path $Repo 'build\debug\bin\MultiseatAccessCtl.exe'
$termPid = (Get-CimInstance Win32_Service -Filter "Name='TermService'").ProcessId
"termsrv pid $termPid" | Set-Content $out
foreach ($d in @(@($Keyboard, 'SpikeKeyboardDeviceHandle'), @($Mouse, 'SpikeMouseDeviceHandle'))) {
    $r = & $ctl open-for $termPid $d[0] 2>&1
    if ($LASTEXITCODE -eq 0 -and "$r" -match '^\d+$') {
        New-ItemProperty $ws $d[1] -Value ([long]"$r") -PropertyType QWord -Force | Out-Null
        "$($d[0]): handle $r in termsrv" | Add-Content $out
    } else {
        Remove-ItemProperty $ws $d[1] -ErrorAction SilentlyContinue
        "$($d[0]): failed: $r" | Add-Content $out
    }
}
