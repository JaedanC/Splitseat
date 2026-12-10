# Multiseat setup: install and uninstall real seats on a PC, safely.
#
#   tools\setup.ps1 check                       what this PC needs; changes nothing (any prompt)
#   tools\setup.ps1 package [-Bin d] [-Drivers d] [-Out d]
#                                               collect a build into an installable folder
#   tools\setup.ps1 install [-Package d] [-Yes] elevated: install everything (journalled)
#   tools\setup.ps1 add-seat -Seat 1 -Account seat1
#                                               elevated: Seat 1-3's local account + its password
#                                               (the Desktop, this PC's own desktop, needs none)
#   tools\setup.ps1 status                      what is installed
#   tools\setup.ps1 uninstall [-Yes] [-RemoveSeatAccounts] [-KeepTestSigning] [-KeepData]
#                                               elevated: remove everything, back to normal
#
# Safety design (see tools/SETUP.md):
#  - Every change is written to a journal before the next one is made, with the value it
#    replaced; uninstall undoes the journal in reverse and then sweeps for anything Multiseat
#    left behind (also cleans up development installs that have no journal).
#  - A system restore point is made before installing.
#  - The keyboard/mouse filter drivers are NOT registered for any device at boot: the service
#    lists them only while Multiseat is on, and only devices assigned to a seat get them. A
#    normal boot never loads them, so even a broken filter cannot take your keyboard away.
#  - Multiseat starts Off after every boot; Off signs seats out and puts devices back.
#  - Emergency: %ProgramData%\Multiseat\install\recovery.cmd removes the filters offline from
#    the Windows Recovery Environment's command prompt.
[CmdletBinding()]
param(
    [Parameter(Position = 0)] [ValidateSet('check', 'package', 'install', 'add-seat', 'status', 'uninstall')] [string]$Command = 'check',
    [string]$Package,
    [string]$Bin,
    [string]$Drivers,
    [string]$Out,
    [int]$Seat,
    [string]$Account,
    [switch]$Yes,
    [switch]$RemoveSeatAccounts,
    [switch]$KeepTestSigning,
    [switch]$KeepData
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

$InstallDir  = Join-Path $env:ProgramFiles 'Multiseat'
$DataDir     = Join-Path $env:ProgramData 'Multiseat'
$StateDir    = Join-Path $DataDir 'install'
$JournalPath = Join-Path $StateDir 'journal.json'
$Recovery    = Join-Path $StateDir 'recovery.cmd'
$Repo        = Split-Path $PSScriptRoot -Parent

$TS          = 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server'
$WinStation  = "$TS\WinStations\Multiseat"
$RdpTcp      = "$TS\WinStations\RDP-Tcp"
$ProviderClsid = '{2D3F3AB7-54D6-4DE8-AD1B-A10A5D0753BA}'
$ClassKeys = @{
    Keyboard = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E96B-E325-11CE-BFC1-08002BE10318}'
    Mouse    = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E96F-E325-11CE-BFC1-08002BE10318}'
    HIDClass = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{745A17A0-74D3-11D0-B6FE-00A0C90F57DA}'
}
$FilterServices = 'MultiseatInput', 'MultiseatAccess'
$BinFiles = 'MultiseatService.exe', 'MultiseatFrontend.exe', 'MultiseatCompositor.exe', 'MultiseatTestSource.exe',
            'MultiseatAgent.exe', 'MultiseatProtocol.dll', 'MultiseatVInputCtl.exe', 'MultiseatInputCtl.exe', 'MultiseatAccessCtl.exe'
$DriverFiles = 'MultiseatVInput\MultiseatVInput.inf', 'MultiseatVInput\MultiseatVInput.sys', 'MultiseatVInput\multiseatvinput.cat',
               'MultiseatSeatDisplay\MultiseatSeatDisplay.inf', 'MultiseatSeatDisplay\MultiseatSeatDisplay.dll', 'MultiseatSeatDisplay\multiseatseatdisplay.cat',
               'MultiseatInput.sys', 'MultiseatAccess.sys', 'MultiseatVInput.cer'

# ------------------------------------------------------------------ output helpers

function Say([string]$text) { Write-Host $text }
function Good([string]$text) { Write-Host "  [ok]   $text" -ForegroundColor Green }
function Need([string]$text) { Write-Host "  [need] $text" -ForegroundColor Yellow }
function Bad([string]$text)  { Write-Host "  [stop] $text" -ForegroundColor Red }
function Info([string]$text) { Write-Host "  [info] $text" -ForegroundColor Cyan }
function Step([string]$text) { Write-Host "-> $text" }

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal $id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Get-RegValue([string]$path, [string]$name) {
    if (-not (Test-Path $path)) { return $null }
    return (Get-Item $path).GetValue($name, $null)
}
function Assert-Admin { if (-not (Test-Admin)) { throw 'Run this from an elevated PowerShell (Run as administrator).' } }

function Confirm-Or-Exit([string]$question) {
    if ($Yes) { return }
    $a = Read-Host "$question [y/N]"
    if ($a -notmatch '^(y|yes)$') { Say 'Nothing changed.'; exit 1 }
}

# ------------------------------------------------------------------ journal

function Get-Journal {
    # (Windows PowerShell's ConvertFrom-Json returns a JSON array as one object when piped: pass it
    # as an argument and emit the entries one by one; callers collect them with @())
    if (-not (Test-Path $JournalPath)) { return }
    $data = ConvertFrom-Json (Get-Content $JournalPath -Raw)
    foreach ($e in $data) { $e }
    return @()
}
function Add-Journal([hashtable]$entry) {
    New-Item -ItemType Directory -Force $StateDir | Out-Null
    $list = [Collections.ArrayList]@(Get-Journal)
    $entry.time = (Get-Date).ToString('s')
    [void]$list.Add([pscustomobject]$entry)
    ConvertTo-Json -InputObject @($list) -Depth 6 | Set-Content $JournalPath -Encoding UTF8
}

# A registry value about to be changed: remember what it was (once per value).
function Save-RegValue([string]$path, [string]$name) {
    foreach ($e in Get-Journal) { if ($e.kind -eq 'reg-value' -and $e.path -eq $path -and $e.name -eq $name) { return } }
    $existed = $false; $type = $null; $value = $null
    if (Test-Path $path) {
        $key = Get-Item $path
        if ($key.GetValueNames() -contains $name) {
            $existed = $true
            $type = $key.GetValueKind($name).ToString()
            $value = $key.GetValue($name, $null, 'DoNotExpandEnvironmentNames')
        }
    }
    Add-Journal @{ kind = 'reg-value'; path = $path; name = $name; existed = $existed; type = $type; value = $value }
}
function Set-RegValue([string]$path, [string]$name, $value, [string]$type = 'DWord') {
    Save-RegValue $path $name
    if (-not (Test-Path $path)) { New-Item -Force $path | Out-Null }
    New-ItemProperty -Path $path -Name $name -Value $value -PropertyType $type -Force | Out-Null
}

# ------------------------------------------------------------------ system facts

function Get-SecureBoot {
    # Readable without elevation (Confirm-SecureBootUEFI needs it)
    $v = Get-RegValue 'HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State' 'UEFISecureBootEnabled'
    if ($v -eq 1) { return 'on' }
    if ($v -eq 0) { return 'off' }
    try { if (Confirm-SecureBootUEFI) { return 'on' } else { return 'off' } } catch { return 'unsupported' }   # legacy BIOS: off
}
function Get-TestSigning {
    $out = (bcdedit /enum '{current}') 2>$null | Out-String
    return [bool]($out -match '(?im)^testsigning\s+Yes')
}
function Get-BitLocker {
    try {
        $v = Get-BitLockerVolume -MountPoint $env:SystemDrive -ErrorAction Stop
        return [string]$v.ProtectionStatus   # On / Off
    } catch { }
    # Without elevation: the shell's view of the drive (1 = protected, 2 = off, 3 = encrypted but suspended)
    try {
        $s = (New-Object -ComObject Shell.Application).NameSpace("$env:SystemDrive\").Self.ExtendedProperty('System.Volume.BitLockerProtection')
        if ($s -eq 1) { return 'On' }
        if ($s -eq 2 -or $s -eq 3 -or $s -eq 0) { return 'Off' }
    } catch { }
    return 'unknown'
}
function Get-Hvci {
    $k = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity'
    return (Get-RegValue $k 'Enabled') -eq 1
}
function Test-PendingReboot {
    return (Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Component Based Servicing\RebootPending') -or
           (Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\WindowsUpdate\Auto Update\RebootRequired')
}
function Get-MultiseatDriverPackages {
    # pnputil /enum-drivers, English or not: blocks of "Name: value" lines; ours have Multiseat as provider
    $packages = @()
    $block = @{}
    foreach ($line in (pnputil /enum-drivers) + '') {
        if ($line -match '^\s*$') {
            if ($block.Count -and ($block.Values -match 'Multiseat')) {
                $oem = @($block.Values | Where-Object { $_ -match '^oem\d+\.inf$' })
                $orig = @($block.Values | Where-Object { $_ -match '(?i)^multiseat.*\.inf$' })
                if ($oem) { $packages += [pscustomobject]@{ Oem = $oem[0]; Original = ($orig + '?')[0] } }
            }
            $block = @{}
        } elseif ($line -match '^\s*([^:]+):\s*(.*)$') { $block[$matches[1].Trim()] = $matches[2].Trim() }
    }
    return $packages
}
function Get-ServiceExe {
    # The installed service's program (setup installs it in Program Files; development installs elsewhere)
    $path = Get-CimInstance Win32_Service -Filter "Name='MultiseatService'" -ErrorAction SilentlyContinue | ForEach-Object { $_.PathName.Trim('"') }
    foreach ($p in @($path, (Join-Path $InstallDir 'MultiseatService.exe'))) { if ($p -and (Test-Path $p)) { return $p } }
    return $null
}
function Find-Package {
    if ($Package) { return (Resolve-Path $Package).Path }
    foreach ($p in (Join-Path $Repo 'build\package'), $PSScriptRoot) {
        if (Test-Path (Join-Path $p 'bin\MultiseatService.exe')) { return $p }
    }
    return $null
}

# ------------------------------------------------------------------ check

function Invoke-Check {
    Say 'Multiseat: what this PC needs for real seats (nothing is changed)'
    Say ''
    $ok = $true
    $os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $edition = $os.EditionID
    if ($edition -match 'Professional|Enterprise|Education|ServerRdsh|Workstation') { $name = if ([int]$os.CurrentBuild -ge 22000) { $os.ProductName -replace 'Windows 10', 'Windows 11' } else { $os.ProductName }
        Good "Windows edition: $name ($edition), build $($os.CurrentBuild)" }
    else { Bad "Windows edition ${edition}: seats need Pro, Enterprise or Education"; $ok = $false }

    if (Test-Admin) { Good 'Running as administrator' } else { Info 'Not elevated: install/uninstall need "Run as administrator"' }

    $sb = Get-SecureBoot
    $tsOn = Get-TestSigning
    if ($tsOn) { Good 'Test signing is on (Multiseat''s drivers are test-signed for now)' }
    elseif ($sb -eq 'on') {
        Need 'Secure Boot is on. Multiseat''s drivers are test-signed for now, which Windows only allows with Secure Boot off and test signing on.'
        Need '  1. Suspend BitLocker first if it is on (see below), 2. turn Secure Boot off in the UEFI/BIOS setup,'
        Need '  3. run "setup.ps1 install" again: it offers to turn test signing on (one restart).'
        $ok = $false
    } else { Need 'Test signing is off: "setup.ps1 install" turns it on (one restart). Secure Boot is already off.' }

    $bl = Get-BitLocker
    if ($bl -eq 'On') {
        Need 'BitLocker protects the system drive. Changing Secure Boot makes it ask for the recovery key at the next start.'
        Need '  Before changing Secure Boot: have your recovery key (account.microsoft.com/devices/recoverykey) and run'
        Need '  "Suspend-BitLocker -MountPoint C: -RebootCount 2" (elevated).'
    } elseif ($bl -eq 'Off') { Good 'BitLocker is not protecting the system drive' }
    else { Info 'BitLocker state unknown' }

    if (Get-Hvci) { Info 'Memory integrity (HVCI) is on: fine, Multiseat''s drivers are built for it' }
    Info 'Games with kernel anti-cheat (Vanguard, FACEIT, some EA/Ubisoft titles) refuse to run in test-signing mode.'
    Info '  "setup.ps1 uninstall" turns test signing back off (one restart) if setup turned it on.'
    if (Test-PendingReboot) { Need 'Windows has a restart pending (updates): restart first'; $ok = $false }
    $crt = 'vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll' | Where-Object { -not (Test-Path (Join-Path $env:SystemRoot "System32\$_")) }
    if ($crt) { Need "Microsoft Visual C++ runtime missing ($($crt -join ', ')): install it from https://aka.ms/vs/17/release/vc_redist.x64.exe"; $ok = $false }
    else { Good 'Visual C++ runtime present' }

    $pkg = Find-Package
    if ($pkg) {
        $missing = @($BinFiles | ForEach-Object { "bin\$_" }) + @($DriverFiles | ForEach-Object { "drivers\$_" }) | Where-Object { -not (Test-Path (Join-Path $pkg $_)) }
        if ($missing) { Bad "Package $pkg is incomplete: $($missing -join ', ')"; $ok = $false }
        else { Good "Package: $pkg" }
    } else { Need 'No package found: build one with "setup.ps1 package" (or pass -Package)'; $ok = $false }

    $j = @(Get-Journal)
    if ($j.Count) { Info "Multiseat is installed (journal: $($j.Count) changes, $JournalPath)" }
    Say ''
    if ($j.Count) { Say 'Installed. (To reinstall: setup.ps1 uninstall, restart, setup.ps1 install.)' }
    elseif ($ok) { Say 'Ready to install.' } else { Say 'Not ready yet: see the [need]/[stop] lines above.' }
}

# ------------------------------------------------------------------ package

function Invoke-Package {
    $binDir = if ($Bin) { $Bin } elseif (Test-Path (Join-Path $Repo 'build\release\bin\MultiseatService.exe')) { Join-Path $Repo 'build\release\bin' } else { Join-Path $Repo 'build\debug\bin' }
    $drvDir = if ($Drivers) { $Drivers } else { @('build\drivers\Release', 'build\drivers\Debug', 'build\drivers-vm') | ForEach-Object { Join-Path $Repo $_ } | Where-Object { Test-Path (Join-Path $_ 'MultiseatInput.sys') } | Select-Object -First 1 }
    if (-not $drvDir) { throw 'No driver build found (build\drivers\...). Drivers need the WDK: build them in the VM ("tools\vm.ps1 build -Drivers") and pass -Drivers.' }
    $dest = if ($Out) { $Out } else { Join-Path $Repo 'build\package' }
    if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
    New-Item -ItemType Directory -Force "$dest\bin", "$dest\drivers\MultiseatVInput", "$dest\drivers\MultiseatSeatDisplay" | Out-Null
    foreach ($f in $BinFiles) { Copy-Item (Join-Path $binDir $f) "$dest\bin\$f" }
    foreach ($f in $DriverFiles) {
        $src = Join-Path $drvDir $f
        if (-not (Test-Path $src)) { $src = Join-Path $drvDir (Split-Path $f -Leaf) }   # flat layout
        Copy-Item $src "$dest\drivers\$f"
    }
    Copy-Item $PSCommandPath "$dest\setup.ps1"
    $md = Join-Path $PSScriptRoot 'SETUP.md'
    if (Test-Path $md) { Copy-Item $md "$dest\SETUP.md" }
    $hashes = Get-ChildItem $dest -Recurse -File | ForEach-Object { '{0}  {1}' -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash, $_.FullName.Substring($dest.Length + 1) }
    $hashes | Set-Content "$dest\SHA256SUMS.txt" -Encoding ASCII
    Say "Package: $dest (user-mode from $binDir, drivers from $drvDir)"
}

# ------------------------------------------------------------------ install

function Get-ClassFiltersWithoutOurs([string]$class) {
    $v = Get-RegValue $ClassKeys[$class] 'UpperFilters'
    return @($v | Where-Object { $_ -and $FilterServices -notcontains $_ })
}

function Write-RecoveryScript {
    # Offline removal for the Windows Recovery Environment (Troubleshoot > Advanced > Command Prompt):
    # puts the keyboard/mouse class filter lists back without Multiseat's entries and deletes the
    # filter services, in every control set.
    $lines = @(
        '@echo off',
        'rem Multiseat emergency removal for the Windows Recovery Environment command prompt.',
        'rem Run:  <drive>:\ProgramData\Multiseat\install\recovery.cmd     (the drive letter there is often D: or E:)',
        'set WIN=',
        'for %%d in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist %%d:\Windows\System32\config\SYSTEM if exist %%d:\ProgramData\Multiseat set WIN=%%d:',
        'if "%WIN%"=="" ( echo Windows drive with Multiseat not found. & exit /b 1 )',
        'echo Windows found on %WIN%',
        'reg load HKLM\MSOFFLINE %WIN%\Windows\System32\config\SYSTEM || exit /b 1',
        'for %%s in (ControlSet001 ControlSet002 ControlSet003) do call :fix %%s',
        'reg unload HKLM\MSOFFLINE',
        'echo Done. Close this window and choose Continue to start Windows.',
        'exit /b 0',
        ':fix',
        'reg query HKLM\MSOFFLINE\%1 >nul 2>&1 || exit /b 0'
    )
    foreach ($class in 'Keyboard', 'Mouse', 'HIDClass') {
        $guid = Split-Path $ClassKeys[$class] -Leaf
        $keep = @(Get-ClassFiltersWithoutOurs $class)
        $key = "HKLM\MSOFFLINE\%1\Control\Class\$guid"
        if ($keep.Count) { $lines += "reg add `"$key`" /v UpperFilters /t REG_MULTI_SZ /d `"$($keep -join '\0')`" /f >nul" }
        else { $lines += "reg delete `"$key`" /v UpperFilters /f >nul 2>&1" }
    }
    foreach ($s in $FilterServices) { $lines += "reg delete `"HKLM\MSOFFLINE\%1\Services\$s`" /f >nul 2>&1" }
    $lines += 'exit /b 0'
    New-Item -ItemType Directory -Force $StateDir | Out-Null
    $lines | Set-Content $Recovery -Encoding ASCII
}

function Install-KernelService([string]$name, [string]$display, [string]$sys) {
    $target = Join-Path $env:SystemRoot "System32\drivers\$name.sys"
    if (Get-Service $name -ErrorAction SilentlyContinue) { throw "Service $name already exists: run 'setup.ps1 uninstall' first (and restart)." }
    Add-Journal @{ kind = 'kernel-service'; name = $name; file = $target }
    Copy-Item $sys $target -Force
    # Demand start, and NOT in any class filter list: the service lists it only while
    # Multiseat is on (see the header).
    sc.exe create $name type= kernel start= demand error= normal binPath= "System32\drivers\$name.sys" DisplayName= $display | Out-Null
    if ($LASTEXITCODE) { throw "sc create $name failed ($LASTEXITCODE)" }
}

function Invoke-Install {
    Assert-Admin
    $pkg = Find-Package
    if (-not $pkg) { throw 'No package: pass -Package <folder> (made by "setup.ps1 package").' }
    foreach ($f in @($BinFiles | ForEach-Object { "bin\$_" }) + @($DriverFiles | ForEach-Object { "drivers\$_" })) {
        if (-not (Test-Path (Join-Path $pkg $f))) { throw "Package is missing $f" }
    }
    if (Test-PendingReboot) { throw 'Windows has a restart pending: restart first.' }

    # 1. Test signing (needs Secure Boot off and a restart)
    if (-not (Get-TestSigning)) {
        if ((Get-SecureBoot) -eq 'on') { throw 'Secure Boot is on: run "setup.ps1 check" for what to do first.' }
        Say 'Multiseat''s drivers are test-signed: Windows needs test-signing mode ("Test Mode" shows on the desktop).'
        Say 'Games with kernel anti-cheat will not run while it is on; "setup.ps1 uninstall" turns it off again.'
        Confirm-Or-Exit 'Turn test signing on now? (then restart and run install again)'
        Add-Journal @{ kind = 'testsigning'; previous = 'off' }
        bcdedit /set testsigning on | Out-Null
        if ($LASTEXITCODE) { throw 'bcdedit /set testsigning on failed' }
        Say 'Test signing is on after a restart. Restart, then run "setup.ps1 install" again.'
        # the journal now has one entry; the next install continues from it
        return
    }

    $journal = @(Get-Journal)
    $resuming = $journal.Count -eq 1 -and $journal[0].kind -eq 'testsigning'
    if ($journal.Count -and -not $resuming) { throw "Multiseat is already installed (journal $JournalPath)." }

    Say "Installing Multiseat from $pkg :"
    Say "  - programs to $InstallDir, service 'MultiseatService' (starts Off after every boot)"
    Say '  - drivers: virtual keyboards/mice, seat display, input + access filters (filters only active while On)'
    Say '  - trusts the drivers'' test certificate; registers the seat session provider with Remote Desktop Services'
    Say '  - Remote Desktop connections stay off (the RDP listener is disabled)'
    Say '  - a restore point first; every change journalled; "setup.ps1 uninstall" undoes all of it'
    Confirm-Or-Exit 'Install?'

    # 2. Restore point
    Step 'Restore point'
    try {
        Enable-ComputerRestore -Drive "$env:SystemDrive\" -ErrorAction SilentlyContinue
        $freq = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\SystemRestore'
        Set-RegValue $freq 'SystemRestorePointCreationFrequency' 0
        Checkpoint-Computer -Description 'Before Multiseat install' -RestorePointType APPLICATION_INSTALL -ErrorAction Stop
        Good 'restore point "Before Multiseat install" created'
    } catch { Need "no restore point ($($_.Exception.Message)); continuing, the journal still undoes everything" }

    # 3. Files
    Step "Programs to $InstallDir"
    if (-not (Test-Path $InstallDir)) { Add-Journal @{ kind = 'dir'; path = $InstallDir } }
    New-Item -ItemType Directory -Force $InstallDir | Out-Null
    Copy-Item "$pkg\bin\*" $InstallDir -Force
    Copy-Item "$pkg\drivers" $InstallDir -Recurse -Force
    Copy-Item $PSCommandPath (Join-Path $InstallDir 'setup.ps1') -Force
    if (-not (Test-Path $DataDir)) { Add-Journal @{ kind = 'dir'; path = $DataDir; data = $true } }
    New-Item -ItemType Directory -Force "$DataDir\logs" | Out-Null
    icacls "$DataDir\logs" /grant '*S-1-5-20:(OI)(CI)M' | Out-Null   # NETWORK SERVICE (termsrv loads the provider)

    # 4. Certificate
    Step 'Trusting the drivers'' test certificate'
    $cer = Join-Path $InstallDir 'drivers\MultiseatVInput.cer'
    $cert = New-Object Security.Cryptography.X509Certificates.X509Certificate2 $cer
    foreach ($store in 'Root', 'TrustedPublisher') {
        if (-not (Test-Path "Cert:\LocalMachine\$store\$($cert.Thumbprint)")) {
            Add-Journal @{ kind = 'cert'; store = $store; thumbprint = $cert.Thumbprint; subject = $cert.Subject }
            certutil -f -addstore $store $cer | Out-Null
            if ($LASTEXITCODE) { throw "certutil -addstore $store failed" }
        }
    }

    # 5. Drivers
    Step 'Driver: seat display'
    $before = @(Get-MultiseatDriverPackages | ForEach-Object Oem)
    pnputil /add-driver (Join-Path $InstallDir 'drivers\MultiseatSeatDisplay\MultiseatSeatDisplay.inf') /install | Out-Null
    if ($LASTEXITCODE -and $LASTEXITCODE -ne 259 -and $LASTEXITCODE -ne 3010) { throw "pnputil seat display failed ($LASTEXITCODE)" }
    foreach ($oem in @(Get-MultiseatDriverPackages | ForEach-Object Oem) | Where-Object { $before -notcontains $_ }) { Add-Journal @{ kind = 'driver-package'; oem = $oem } }

    Step 'Driver: virtual keyboards and mice'
    $before = @(Get-MultiseatDriverPackages | ForEach-Object Oem)
    Add-Journal @{ kind = 'vinput' }
    & (Join-Path $InstallDir 'MultiseatVInputCtl.exe') install (Join-Path $InstallDir 'drivers\MultiseatVInput\MultiseatVInput.inf')
    if ($LASTEXITCODE) { throw 'MultiseatVInputCtl install failed' }
    foreach ($oem in @(Get-MultiseatDriverPackages | ForEach-Object Oem) | Where-Object { $before -notcontains $_ }) { Add-Journal @{ kind = 'driver-package'; oem = $oem } }

    Step 'Drivers: input and access filters (registered, not attached to anything)'
    Install-KernelService 'MultiseatInput' 'Multiseat Input Filter' (Join-Path $InstallDir 'drivers\MultiseatInput.sys')
    Install-KernelService 'MultiseatAccess' 'Multiseat Access Filter' (Join-Path $InstallDir 'drivers\MultiseatAccess.sys')
    Write-RecoveryScript

    # 6. Seat session provider (Remote Desktop Services protocol provider)
    Step 'Seat session provider'
    Stop-Service TermService -Force
    $clsidKey = "Registry::HKEY_CLASSES_ROOT\CLSID\$ProviderClsid"
    if (-not (Test-Path $clsidKey)) { Add-Journal @{ kind = 'reg-key'; path = $clsidKey } }
    New-Item -Force "$clsidKey\InprocServer32" | Out-Null
    Set-ItemProperty $clsidKey '(default)' 'Multiseat seat session provider'
    Set-ItemProperty "$clsidKey\InprocServer32" '(default)' (Join-Path $InstallDir 'MultiseatProtocol.dll')
    Set-ItemProperty "$clsidKey\InprocServer32" 'ThreadingModel' 'Both'
    if (-not (Test-Path $WinStation)) {
        Add-Journal @{ kind = 'reg-key'; path = $WinStation }
        Copy-Item $RdpTcp $WinStation -Recurse
    }
    Set-ItemProperty $WinStation LoadableProtocol_Object $ProviderClsid
    Set-ItemProperty $WinStation WdName 'Multiseat'
    Set-ItemProperty $WinStation fEnableWinStation 1 -Type DWord
    Set-ItemProperty $WinStation PortNumber 3399 -Type DWord
    Set-ItemProperty $WinStation SpikeIddHardwareId 'MultiseatSeatDisplay'
    # Remote Desktop Services only starts listeners when connections are allowed; keep RDP itself off.
    Set-RegValue $TS 'fDenyTSConnections' 0
    Set-RegValue $RdpTcp 'fEnableWinStation' 0
    Start-Service TermService
    Add-Journal @{ kind = 'restart-termservice' }

    # 7. Service
    Step 'Multiseat service'
    Add-Journal @{ kind = 'service' }
    & (Join-Path $InstallDir 'MultiseatService.exe') --install
    if ($LASTEXITCODE) { throw 'MultiseatService --install failed' }

    # 8. Start menu shortcut for the frontend
    $lnk = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Multiseat.lnk'
    Add-Journal @{ kind = 'file'; path = $lnk }
    $sh = (New-Object -ComObject WScript.Shell).CreateShortcut($lnk)
    $sh.TargetPath = Join-Path $InstallDir 'MultiseatFrontend.exe'
    $sh.WorkingDirectory = $InstallDir
    $sh.Save()

    Say ''
    Good 'Multiseat is installed. It is Off: nothing changes until you switch it On in the Multiseat app.'
    Say 'Next: open Multiseat (Start menu) and pick each seat''s account and password on its card (or "setup.ps1 add-seat -Seat 1 -Account seat1").'
    Say "Emergency removal without a keyboard: $Recovery (from the Windows Recovery Environment)."
}

# ------------------------------------------------------------------ add-seat

function Invoke-AddSeat {
    Assert-Admin
    if ($Seat -eq 0) { throw 'The Desktop is this PC''s own desktop (whoever is signed in here): it needs no account. Add Seat 1 to 3.' }
    if ($Seat -lt 1 -or $Seat -gt 3 -or -not $Account) { throw 'usage: setup.ps1 add-seat -Seat <1..3> -Account <local account name>' }
    if (-not @(Get-Journal).Count) { throw 'Multiseat is not installed.' }
    $user = Get-LocalUser -Name $Account -ErrorAction SilentlyContinue
    if (-not $user) {
        Say "Creating local account '$Account' for Seat $Seat (type its password; it is passed straight to Windows)."
        $pw = Read-Host "Password for $Account" -AsSecureString
        $pw2 = Read-Host 'Again' -AsSecureString
        $a = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw))
        $b = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw2))
        $same = $a -ceq $b; $a = $null; $b = $null
        if (-not $same) { throw 'The passwords differ.' }
        Add-Journal @{ kind = 'account'; name = $Account }
        New-LocalUser -Name $Account -Password $pw -FullName "Multiseat seat $Seat" -Description 'Multiseat seat account' -PasswordNeverExpires | Out-Null
        Add-LocalGroupMember -SID 'S-1-5-32-545' -Member $Account -ErrorAction SilentlyContinue   # Users
    }
    # Seat sessions are Remote Desktop logons: the account needs that right.
    $rdu = Get-LocalGroup -SID 'S-1-5-32-555'
    if (-not (Get-LocalGroupMember $rdu -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "\\$Account$" })) {
        Add-Journal @{ kind = 'group-member'; group = 'S-1-5-32-555'; name = $Account }
        Add-LocalGroupMember $rdu -Member $Account
    }
    Say "Now the password once more, for Multiseat to sign Seat $Seat in automatically (kept as a SYSTEM-only secret):"
    & (Join-Path $InstallDir 'MultiseatService.exe') --set-password $Seat
    Say "In the Multiseat app, set Seat $Seat's account to '$Account' and place its screen in Displays."
}

# ------------------------------------------------------------------ status

function Invoke-Status {
    $j = @(Get-Journal)
    Say "Journal: $(if ($j.Count) { "$($j.Count) changes ($JournalPath)" } else { 'none (not installed by setup.ps1)' })"
    $svc = Get-Service MultiseatService -ErrorAction SilentlyContinue
    Say "Service: $(if ($svc) { "$($svc.Status), $($svc.StartType)" } else { 'not installed' })"
    foreach ($s in $FilterServices) { Say "$s : $(if (Get-Service $s -ErrorAction SilentlyContinue) { 'registered' } else { 'not installed' })" }
    foreach ($c in 'Keyboard', 'Mouse', 'HIDClass') { Say "$c UpperFilters: $((Get-RegValue $ClassKeys[$c] 'UpperFilters') -join ', ')" }
    $pk = @(Get-MultiseatDriverPackages)
    Say "Driver packages: $(if ($pk.Count) { ($pk | ForEach-Object { "$($_.Oem) ($($_.Original))" }) -join ', ' } else { 'none' })"
    Say "Seat provider: $(if (Test-Path $WinStation) { 'registered' } else { 'not registered' }); test signing $(if (Get-TestSigning) { 'on' } else { 'off' }); Secure Boot $(Get-SecureBoot)"
    $exe = Get-ServiceExe
    if ($svc -and $svc.Status -eq 'Running' -and $exe) { & $exe --status }
}

# ------------------------------------------------------------------ uninstall

function Remove-KernelFilter([string]$name) {
    foreach ($c in $ClassKeys.Keys) {
        $k = $ClassKeys[$c]
        $v = @(Get-RegValue $k 'UpperFilters' | Where-Object { $_ })
        if ($v -contains $name) {
            $rest = @($v | Where-Object { $_ -ne $name })
            if ($rest.Count) { Set-ItemProperty $k UpperFilters ([string[]]$rest) -Type MultiString } else { Remove-ItemProperty $k UpperFilters }
            Good "removed $name from the $c filter list"
        }
    }
    if (Get-Service $name -ErrorAction SilentlyContinue) {
        sc.exe delete $name | Out-Null
        Good "service $name deleted (its file goes once nothing uses it, at the latest after a restart)"
    }
    $file = Join-Path $env:SystemRoot "System32\drivers\$name.sys"
    if (Test-Path $file) {
        try { Remove-Item $file -Force -ErrorAction Stop } catch { Info "$file is in use; it is removed after a restart"; cmd /c "move /y `"$file`" `"$file.delete`"" | Out-Null }
    }
}

function Restore-RegValue($e) {
    if ($e.existed) {
        if (-not (Test-Path $e.path)) { New-Item -Force $e.path | Out-Null }
        New-ItemProperty -Path $e.path -Name $e.name -Value $e.value -PropertyType $e.type -Force | Out-Null
    } elseif (Test-Path $e.path) {
        Remove-ItemProperty -Path $e.path -Name $e.name -ErrorAction SilentlyContinue
    }
}

function Invoke-Uninstall {
    Assert-Admin
    $ErrorActionPreference = 'Continue'   # report a failed step and go on: never stop halfway
    $journal = @(Get-Journal)
    Say 'Removing Multiseat: seats signed out, drivers, provider, service and files removed, settings put back.'
    if ($RemoveSeatAccounts) { Say 'Seat accounts created by setup are deleted too, WITH their profiles (files, game logins).' }
    else { Say 'Seat accounts and their profiles are kept (use -RemoveSeatAccounts to delete the ones setup created).' }
    Confirm-Or-Exit 'Uninstall?'

    $exe = Get-ServiceExe

    $svc = Get-Service MultiseatService -ErrorAction SilentlyContinue
    if ($svc -and $svc.Status -eq 'Running' -and $exe) {
        Step 'Turning Multiseat off (signs seats out)'
        & $exe --deactivate
    }
    Get-Process MultiseatFrontend, MultiseatCompositor, MultiseatTestSource, MultiseatAgent, MultiseatSeatView -ErrorAction SilentlyContinue | Stop-Process -Force
    if ($exe) { Step 'Forgetting seat passwords'; & $exe --forget-passwords }

    Step 'Service'
    if ($svc) {
        if ($exe) { & $exe --uninstall | Out-Null } else { sc.exe stop MultiseatService | Out-Null; sc.exe delete MultiseatService | Out-Null }
        Good 'MultiseatService removed'
    }

    Step 'Filters'
    foreach ($s in $FilterServices) { Remove-KernelFilter $s }

    Step 'Virtual keyboards/mice and seat display'
    $vctl = @((Join-Path $InstallDir 'MultiseatVInputCtl.exe'), $(if ($exe) { Join-Path (Split-Path $exe) 'MultiseatVInputCtl.exe' })) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
    if ($vctl) { & $vctl destroy all 2>$null | Out-Null; & $vctl uninstall 2>$null | Out-Null }
    foreach ($p in Get-MultiseatDriverPackages) {
        pnputil /delete-driver $p.Oem /uninstall /force | Out-Null
        Good "driver package $($p.Oem) ($($p.Original)) removed"
    }

    Step 'Seat session provider'
    $needTs = (Test-Path $WinStation) -or (Test-Path "Registry::HKEY_CLASSES_ROOT\CLSID\$ProviderClsid")
    if ($needTs) { Stop-Service TermService -Force }
    if (Test-Path $WinStation) { Remove-Item $WinStation -Recurse -Force; Good 'Multiseat listener removed' }
    Remove-Item "Registry::HKEY_CLASSES_ROOT\CLSID\$ProviderClsid" -Recurse -Force -ErrorAction SilentlyContinue

    # Journal in reverse: registry values, certificates, accounts, files, test signing
    # Each entry on its own: one damaged entry must not stop the rest of the uninstall.
    $testsigning = $null
    for ($i = $journal.Count - 1; $i -ge 0; --$i) {
        $e = $journal[$i]
        if (-not ($e.PSObject.Properties.Name -contains 'kind')) { Info "journal entry $i is unreadable; skipped (the sweep covers it)"; continue }
        try {
        switch ($e.kind) {
            'reg-value' { Restore-RegValue $e; Good "restored $($e.path)\$($e.name)" }
            'reg-key' { if (Test-Path $e.path) { Remove-Item $e.path -Recurse -Force } }
            'cert' {
                if (Test-Path "Cert:\LocalMachine\$($e.store)\$($e.thumbprint)") {
                    certutil -delstore $e.store $e.thumbprint | Out-Null
                    Good "certificate removed from $($e.store)"
                }
            }
            'file' { Remove-Item $e.path -Force -ErrorAction SilentlyContinue }
            'group-member' { Remove-LocalGroupMember -SID $e.group -Member $e.name -ErrorAction SilentlyContinue }
            'account' {
                if ($RemoveSeatAccounts) {
                    $u = Get-LocalUser -Name $e.name -ErrorAction SilentlyContinue
                    if ($u) {
                        Get-CimInstance Win32_UserProfile | Where-Object { $_.SID -eq $u.SID.Value } | Remove-CimInstance -ErrorAction SilentlyContinue
                        Remove-LocalUser -Name $e.name
                        Good "account $($e.name) and its profile deleted"
                    }
                } else { Info "account $($e.name) kept" }
            }
            'testsigning' { $testsigning = $e }
        }
        } catch { Need "could not undo journal entry $i ($($e.kind)): $($_.Exception.Message)" }
    }
    if ($needTs -or (Get-Service TermService).Status -ne 'Running') { Start-Service TermService; Good 'Remote Desktop Services restarted' }

    Step 'Files'
    Remove-Item (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Multiseat.lnk') -Force -ErrorAction SilentlyContinue
    if (Test-Path $InstallDir) {
        try { Remove-Item $InstallDir -Recurse -Force -ErrorAction Stop; Good "$InstallDir removed" }
        catch { Info "$InstallDir is partly in use; delete it after a restart" }
    }
    if ($testsigning -and -not $KeepTestSigning) {
        bcdedit /set testsigning off | Out-Null
        Good 'test signing turned off (after the next restart; you may turn Secure Boot back on then)'
    } elseif (Get-TestSigning) { Info 'test signing stays on (setup did not turn it on, or -KeepTestSigning)' }
    if ($KeepData) {
        Remove-Item $StateDir -Recurse -Force -ErrorAction SilentlyContinue
        Info "$DataDir kept (config, logs)"
    } elseif (Test-Path $DataDir) {
        Remove-Item $DataDir -Recurse -Force -ErrorAction SilentlyContinue
        Good "$DataDir removed"
    }
    Say ''
    Say 'Multiseat is removed. Restart to finish (drivers that were loaded unload then).'
}

switch ($Command) {
    'check' { Invoke-Check }
    'package' { Invoke-Package }
    'install' { Invoke-Install }
    'add-seat' { Invoke-AddSeat }
    'status' { Invoke-Status }
    'uninstall' { Invoke-Uninstall }
}
