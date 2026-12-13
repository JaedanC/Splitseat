# Spike stand-in for the service's part of seat input (run as SYSTEM via a scheduled task).
# Waits for the provider's request (session ID + termsrv pid, written at NotifySessionId), then:
#   1. tags the seat's virtual keyboard/mouse collections with DEVPKEY_Device_SessionId = session
#      (access filter, applied when the stack is added) and recreates them (vinput destroy; the
#      service's policy engine recreates them within a few seconds)
#   2. opens them from kernel mode into termsrv (MultiseatAccessCtl open-for)
#   3. answers with the two handle values; the provider returns them from GetInputHandles.
# Log: C:\ProgramData\Multiseat\spike\input_helper.txt
param([string]$Keyboard = 'KBD92', [string]$Mouse = 'MOU92', [int]$Minutes = 10,
      [string]$Repo = (Split-Path (Split-Path $PSScriptRoot)))
$req = 'C:\ProgramData\Multiseat\logs\input_request.txt'
$resp = 'C:\ProgramData\Multiseat\logs\input_response.txt'
$log = 'C:\ProgramData\Multiseat\spike\input_helper.txt'
$acc = Join-Path $Repo 'build\debug\bin\MultiseatAccessCtl.exe'
$vin = Join-Path $Repo 'build\debug\bin\MultiseatVInputCtl.exe'
function Note($m) { "$(Get-Date -Format HH:mm:ss.fff) $m" | Add-Content $log }
function Collection($tag) {
    $vhf = (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -match "VHF\\HID_DEVICE_SYSTEM_VHF.*&$tag$").InstanceId
    if (-not $vhf) { return $null }
    $c = (Get-PnpDeviceProperty -InstanceId $vhf -KeyName DEVPKEY_Device_Children -ErrorAction SilentlyContinue).Data | Select-Object -First 1
    if ($c -and (Get-PnpDevice -InstanceId $c -ErrorAction SilentlyContinue).Status -eq 'OK') { $c } else { $null }
}
"helper started" | Set-Content $log
$until = (Get-Date).AddMinutes($Minutes)
while ((Get-Date) -lt $until) {
    if (-not (Test-Path $req)) { Start-Sleep -Milliseconds 100; continue }
    $parts = (Get-Content $req -Raw).Trim().Split(' '); Remove-Item $req -Force
    $session = [int]$parts[0]; $termPid = [int]$parts[1]
    Note "request: session $session, termsrv pid $termPid"
    foreach ($t in $Keyboard, $Mouse) { Note ("  " + (& $acc session $t $session)) }
    foreach ($l in (& $vin list | Select-String "id (\d+)\s+\w+\s+index $($Keyboard.Substring(3))")) { & $vin destroy $l.Matches[0].Groups[1].Value | Out-Null }
    Note "  destroyed; waiting for the service to recreate them"
    $deadline = (Get-Date).AddSeconds(15)
    do { Start-Sleep -Milliseconds 300 } while ((-not (Collection $Keyboard) -or -not (Collection $Mouse)) -and (Get-Date) -lt $deadline)
    foreach ($t in $Keyboard, $Mouse) { $c = Collection $t; Note "  $t $c SessionId=$((Get-PnpDeviceProperty -InstanceId $c -KeyName DEVPKEY_Device_SessionId -ErrorAction SilentlyContinue).Data)" }
    $k = & $acc open-for $termPid $Keyboard 2>&1
    $m = & $acc open-for $termPid $Mouse 2>&1
    Note "  handles: keyboard $k, mouse $m"
    if ("$k" -match '^\d+$' -and "$m" -match '^\d+$') { Set-Content $resp "$k $m" -Encoding ascii; Note '  answered' }
}
Note 'helper finished'
