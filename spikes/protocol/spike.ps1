# Research spike driver (VM only, elevated). See README.md.
#
#   spike.ps1 install <dll>   register the COM class + a "Multiseat" WinStation (copy of RDP-Tcp
#                             with our LoadableProtocol_Object), restart termsrv
#   spike.ps1 setcred <user>  at the VM console: store a seat account's password (DPAPI, machine)
#                             so connections sign in automatically; clearcred removes it
#   spike.ps1 connect         signal Global\MultiseatProtocolConnect (raise a connection)
#   spike.ps1 disconnect      signal Global\MultiseatProtocolDisconnect (break the last one)
#   spike.ps1 state           sessions, the WinStation, the last lines of the log
#   spike.ps1 uninstall       remove the WinStation and the COM class, restart termsrv
param(
    [Parameter(Position = 0, Mandatory)] [ValidateSet('install', 'setcred', 'clearcred', 'connect', 'disconnect', 'state', 'uninstall')] [string]$Command,
    [Parameter(Position = 1)] [string]$Dll
)
$ErrorActionPreference = 'Stop'
$clsid = '{2D3F3AB7-54D6-4DE8-AD1B-A10A5D0753BA}'
$ts = 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server'
$ws = "$ts\WinStations\Multiseat"
$logDir = 'C:\ProgramData\Multiseat\logs'
$log = "$logDir\protocol.log"
$credDir = 'C:\ProgramData\Multiseat\spike'

function Restart-TermService {
    # UmRdpService depends on TermService; restart both. The console session survives.
    Restart-Service TermService -Force
    Start-Sleep 3
    "TermService: $((Get-Service TermService).Status)"
}

function Signal([string]$name) {
    try { $e = [Threading.EventWaitHandle]::OpenExisting($name) }
    catch { throw "$name does not exist: is the listener started? (spike.ps1 state)" }
    [void]$e.Set(); $e.Dispose()
    "Signalled $name"
}

switch ($Command) {
    'install' {
        if (-not $Dll) { throw 'usage: spike.ps1 install <path to MultiseatProtocol.dll>' }
        # termsrv's svchost loads the DLL: copy it somewhere stable it can read.
        $target = 'C:\Program Files\Multiseat\MultiseatProtocol.dll'
        New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
        $source = (Resolve-Path $Dll).Path
        # termsrv reloads a registered provider as soon as it restarts: stop, copy, start.
        Stop-Service TermService -Force
        Copy-Item $source $target -Force
        New-Item -ItemType Directory -Force $logDir | Out-Null
        icacls $logDir /grant '*S-1-5-20:(OI)(CI)M' | Out-Null   # NETWORK SERVICE (termsrv) may log
        $k = "Registry::HKEY_CLASSES_ROOT\CLSID\$clsid"
        New-Item -Force "$k\InprocServer32" | Out-Null
        Set-ItemProperty $k '(default)' 'Multiseat protocol manager (spike)'
        Set-ItemProperty "$k\InprocServer32" '(default)' $target
        Set-ItemProperty "$k\InprocServer32" 'ThreadingModel' 'Both'
        if (-not (Test-Path $ws)) { Copy-Item "$ts\WinStations\RDP-Tcp" $ws -Recurse }
        Set-ItemProperty $ws LoadableProtocol_Object $clsid
        Set-ItemProperty $ws WdName 'Multiseat'
        Set-ItemProperty $ws fEnableWinStation 1 -Type DWord
        # It must not open a TCP port: the copied PortNumber is irrelevant to a loadable
        # protocol (the provider listens itself), but give it a distinct one anyway.
        Set-ItemProperty $ws PortNumber 3399 -Type DWord
        "Installed $target as $clsid, WinStation 'Multiseat'"
        Start-Service TermService
        Start-Sleep 3
        "TermService: $((Get-Service TermService).Status)"
    }
    'setcred' {
        # Run at the VM console: the password is typed here, encrypted with DPAPI (machine
        # scope) and readable only by SYSTEM, Administrators and NETWORK SERVICE (termsrv).
        if (-not $Dll) { throw 'usage: spike.ps1 setcred <local account name>' }
        $secure = Read-Host "Password for $Dll" -AsSecureString
        $ptr = [Runtime.InteropServices.Marshal]::SecureStringToGlobalAllocUnicode($secure)
        $plain = [Runtime.InteropServices.Marshal]::PtrToStringUni($ptr)
        [Runtime.InteropServices.Marshal]::ZeroFreeGlobalAllocUnicode($ptr)
        Add-Type -AssemblyName System.Security
        $bytes = [Text.Encoding]::Unicode.GetBytes("$Dll`0$plain`0")
        $blob = [Security.Cryptography.ProtectedData]::Protect($bytes, [Text.Encoding]::Unicode.GetBytes('MultiseatSpike'), 'LocalMachine')
        [Array]::Clear($bytes, 0, $bytes.Length); $plain = $null
        New-Item -ItemType Directory -Force $credDir | Out-Null
        icacls $credDir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-20:(OI)(CI)R' | Out-Null
        [IO.File]::WriteAllBytes("$credDir\seat.cred", $blob)
        "Stored credentials for '$Dll' (the next connection signs in automatically)."
    }
    'clearcred' { Remove-Item "$credDir\seat.cred" -ErrorAction SilentlyContinue; 'Credentials removed.' }
    'connect' { Signal 'Global\MultiseatProtocolConnect' }
    'disconnect' { Signal 'Global\MultiseatProtocolDisconnect' }
    'state' {
        '== sessions'; qwinsta
        '== WinStation'; if (Test-Path $ws) { Get-ItemProperty $ws | Select-Object LoadableProtocol_Object, fEnableWinStation, WdName | Format-List | Out-String } else { 'not installed' }
        "fDenyTSConnections = $((Get-ItemProperty $ts).fDenyTSConnections)"
        '== log (last 40)'; if (Test-Path $log) { Get-Content $log -Tail 40 } else { 'no log yet' }
    }
    'uninstall' {
        if (Test-Path $ws) { Remove-Item $ws -Recurse -Force }
        Remove-Item "Registry::HKEY_CLASSES_ROOT\CLSID\$clsid" -Recurse -Force -ErrorAction SilentlyContinue
        Restart-TermService
        Remove-Item 'C:\Program Files\Multiseat\MultiseatProtocol.dll' -Force -ErrorAction SilentlyContinue
        'Uninstalled'
    }
}
