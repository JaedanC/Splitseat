# Try opening a seat virtual keyboard/mouse collection for reading as the current account
# (run as SYSTEM via a scheduled task to compare with an administrator). VM research helper.
param([string]$Tag = 'KBD92', [string]$Out = 'C:\ProgramData\Multiseat\spike\open_test.txt')
Add-Type -Namespace T -Name F -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)] public static extern IntPtr CreateFileW(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
[DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
'@
$vhf = (Get-PnpDevice -PresentOnly | Where-Object InstanceId -match "VHF\\HID_DEVICE_SYSTEM_VHF.*&$Tag$").InstanceId
$coll = (Get-PnpDeviceProperty -InstanceId $vhf -KeyName DEVPKEY_Device_Children).Data | Select-Object -First 1
$pdo = (Get-PnpDeviceProperty -InstanceId $coll -KeyName DEVPKEY_Device_PDOName).Data
$h = [T.F]::CreateFileW("\\?\GLOBALROOT$pdo", [uint32]2147483648, 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
$e = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
$r = if ($h -ne [IntPtr]-1) { [void][T.F]::CloseHandle($h); 'ok' } else { "error $e" }
"$([Security.Principal.WindowsIdentity]::GetCurrent().Name): GENERIC_READ on $Tag ($pdo): $r" | Set-Content $Out
