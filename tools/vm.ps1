# Dev helpers for the Hyper-V test VM (see drivers/README.md).
#
#   .\tools\vm.ps1 ip                      find the VM's current IPv4 via Hyper-V and point the
#                                          'multiseatvm' SSH alias at it (the Default Switch
#                                          changes subnet when the host restarts)
#   .\tools\vm.ps1 sync                    make the VM's clone = HEAD + this tree's uncommitted changes
#   .\tools\vm.ps1 build [-Drivers]        sync, then build in the VM
#   .\tools\vm.ps1 run '<powershell>'      run a command in the VM over SSH (in the repo folder)
#   .\tools\vm.ps1 session <exe> [args]    start a program on the VM's logged-in desktop (elevated)
#   .\tools\vm.ps1 shot [-Out file.png] [-Activate 'Window title']
#                                          capture the VM desktop (from inside the user's session),
#                                          optionally bringing a window to the front first
#   .\tools\vm.ps1 checkpoint <name>       Hyper-V checkpoint
#   .\tools\vm.ps1 restore <name>          revert to a checkpoint (the VM restarts from it)
#
# Requirements: the VM's OpenSSH server with the key ~/.ssh/multiseatvm.key, the host user
# in "Hyper-V Administrators" (for ip/checkpoint/restore), and -DesktopUser signed in on the VM
# console for 'session' and 'shot' (elevated tasks: they can use the SSH user's files).
param(
    [Parameter(Position = 0, Mandatory)] [ValidateSet('ip', 'sync', 'build', 'run', 'session', 'shot', 'checkpoint', 'restore')] [string]$Command,
    [Parameter(Position = 1, ValueFromRemainingArguments)] [string[]]$Rest,
    [string]$VMName = 'MultiseatVM',
    [string]$SshAlias = 'multiseatvm',
    [string]$VMUser = 'jaeca',              # SSH account (owns the repo clone and scratch files)
    [string]$DesktopUser = 'MultiseatAdmin', # account signed in on the VM console (auto-logon)
    [string]$VMRepo = 'C:\Users\jaeca\Projects\Multiseat-Claude',
    [string]$Out = "$env:TEMP\multiseat_vm_desktop.png",
    [string]$Activate,   # shot: bring the window whose title starts with this to the front first
    [switch]$Drivers
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

function Invoke-VM([string]$script) {
    # Base64 (-EncodedCommand) so no layer of Windows argument parsing can eat quotes.
    # Progress records would come back as CLIXML noise.
    # Exit with the last native program's exit code, not PowerShell's $? (which a
    # harmless -ErrorAction SilentlyContinue would turn into a failure).
    # All streams (errors, Write-Host) are folded into plain text: otherwise they come back as CLIXML.
    # A thrown error escapes the redirection, so it is caught and printed too.
    $wrapped = "`$ProgressPreference = 'SilentlyContinue'`ntry { & {`n$script`n} *>&1 | ForEach-Object { `"`$_`" } } catch { `"ERROR: `$_`"; exit 1 }`nif (`$LASTEXITCODE) { exit `$LASTEXITCODE } else { exit 0 }"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($wrapped))
    ssh -o ConnectTimeout=10 $SshAlias "powershell -NoProfile -NonInteractive -OutputFormat Text -EncodedCommand $encoded"
    if ($LASTEXITCODE) { throw "VM command failed (exit $LASTEXITCODE)" }
}

# Runs a program in the logged-in user's desktop session via a one-off scheduled task
# (SSH sessions have no desktop). Programs started this way cannot take the foreground.
function Start-InSession([string]$exe, [string]$arguments, [string]$taskName) {
    # Task Scheduler needs an absolute path; repo-relative paths are resolved in the VM clone,
    # and the program starts in its own folder (where e.g. the frontend keeps its ini).
    if ($exe -match '[\\/]' -and -not [IO.Path]::IsPathRooted($exe)) { $exe = Join-Path $VMRepo $exe }
    $workDir = if ([IO.Path]::IsPathRooted($exe)) { Split-Path $exe -Parent } else { $VMRepo }
    $argPart = if ($arguments) { "-Argument '$($arguments -replace "'", "''")'" } else { '' }
    Invoke-VM @"
`$p = New-ScheduledTaskPrincipal -UserId '$DesktopUser' -LogonType Interactive -RunLevel Highest
`$a = New-ScheduledTaskAction -Execute '$exe' $argPart -WorkingDirectory '$workDir'
Register-ScheduledTask -TaskName '$taskName' -Action `$a -Principal `$p -Force | Out-Null
Start-ScheduledTask -TaskName '$taskName'
"@
}

switch ($Command) {
    'ip' {
        $ip = (Get-VMNetworkAdapter -VMName $VMName).IPAddresses | Where-Object { $_ -match '^\d+\.\d+\.\d+\.\d+$' } | Select-Object -First 1
        if (-not $ip) { throw "$VMName reports no IPv4 address (is it running?)" }
        $cfg = "$env:USERPROFILE\.ssh\config"
        $text = Get-Content $cfg -Raw
        $new = [regex]::Replace($text, "(Host $SshAlias\s+(?:\S+[ \t]+\S+\s+)*?Hostname[ \t]+)\S+", "`${1}$ip")
        if ($new -ne $text) { Set-Content $cfg $new -NoNewline -Encoding ascii }
        $hostSide = (Get-NetIPAddress -AddressFamily IPv4 -InterfaceAlias 'vEthernet (Default Switch)' -ErrorAction SilentlyContinue).IPAddress
        "VM $VMName at $ip (host side of Default Switch: $hostSide). If they are on different subnets, run 'ipconfig /renew' in the VM."
    }
    { $_ -in 'sync', 'build' } {
        # The VM clone keeps whatever commit it has checked out (it may lag behind, e.g. when
        # local commits are not pushed). Files that differ between that commit and this
        # working tree travel, deletions are replayed, and the VM's uncommitted changes are
        # reset first, so afterwards its working tree equals this one. bsdtar (Windows tar)
        # keeps UTF-8 names and treats C:\ as a local path.
        $vmHead = (ssh -o ConnectTimeout=10 $SshAlias "git -C '$VMRepo' rev-parse HEAD").Trim()
        Push-Location $root
        # Windows PowerShell 5.1 turns any native stderr (e.g. git's CRLF warnings) into a
        # terminating error under 'Stop'.
        $ErrorActionPreference = 'Continue'
        # git prints UTF-8; decode it as such (non-ASCII names, e.g. the design notes' dash).
        $prevEncoding = [Console]::OutputEncoding
        [Console]::OutputEncoding = [Text.Encoding]::UTF8
        try {
            git cat-file -e "$vmHead^{commit}" 2>$null
            $base = if ($LASTEXITCODE -eq 0) { $vmHead } else { $null }
            $tracked = if ($base) { git -c core.quotepath=off -c core.safecrlf=false diff --name-only --diff-filter=d $base 2>$null }
                       else { git -c core.quotepath=off ls-files } # unknown VM commit: send everything
            $deleted = if ($base) { @(git -c core.quotepath=off diff --name-only --diff-filter=D $base 2>$null) } else { @() }
            $files = @($tracked) + @(git -c core.quotepath=off ls-files -o --exclude-standard) |
                Where-Object { $_ -and $_ -notmatch '\.mscfg$' -and $_ -notmatch '^third_party/' } | Sort-Object -Unique
            $list = New-TemporaryFile
            $tgz = "$env:TEMP\multiseat_vm_sync.tgz"
            [Console]::OutputEncoding = $prevEncoding
            # Windows tar reads -T names in the ANSI code page.
            [IO.File]::WriteAllLines($list, [string[]]$files, [Text.Encoding]::Default)
            & "$env:SystemRoot\System32\tar.exe" -czf $tgz -T $list
            if ($LASTEXITCODE) { throw 'tar failed' }
            scp -q $tgz "${SshAlias}:C:/Users/$VMUser/multiseat_vm_sync.tgz"
            if ($LASTEXITCODE) { throw 'scp failed' }
            Remove-Item $list, $tgz
        } finally { Pop-Location; $ErrorActionPreference = 'Stop'; [Console]::OutputEncoding = $prevEncoding }
        Invoke-VM @"
Set-Location '$VMRepo'
git fetch -q origin 2>`$null
git checkout -q -- .
git clean -fdq -e build -e '*.mscfg'
tar -xzf C:\Users\$VMUser\multiseat_vm_sync.tgz
Remove-Item C:\Users\$VMUser\multiseat_vm_sync.tgz
$(($deleted | ForEach-Object { "Remove-Item -LiteralPath '$($_ -replace "'", "''")' -ErrorAction SilentlyContinue" }) -join "`n")
"VM clone: `$(git rev-parse --short HEAD) + `$((git status --porcelain).Count) changed path(s)"
"@
        if ($Command -eq 'build') {
            $flag = if ($Drivers) { '-Drivers' } else { '' }
            # An installed MultiseatService locks its exe (and the frontend its own): stop them around
            # the build. Stopping the service also returns the drivers to pass-through.
            Invoke-VM @"
Set-Location '$VMRepo'
`$svc = Get-Service MultiseatService -ErrorAction SilentlyContinue
`$wasRunning = `$svc -and `$svc.Status -eq 'Running'
if (`$wasRunning) { Stop-Service MultiseatService; 'MultiseatService stopped for the build' }
Get-Process MultiseatFrontend, MultiseatAgent, MultiseatCompositor, MultiseatTestSource -ErrorAction SilentlyContinue | Stop-Process -Force
try { .\build.ps1 $flag 2>&1 | Select-String -Pattern 'error|warning|Built|Driver packages|failed' }
finally { if (`$wasRunning) { Start-Service MultiseatService; 'MultiseatService restarted' } }
"@
        }
    }
    'run' { Invoke-VM "Set-Location '$VMRepo'; $($Rest -join ' ')" }
    'session' {
        if (-not $Rest) { throw 'usage: vm.ps1 session <exe> [args]' }
        Start-InSession $Rest[0] (($Rest | Select-Object -Skip 1) -join ' ') 'MultiseatSession'
        "Started $($Rest[0]) on the VM desktop."
    }
    'shot' {
        $remote = "C:\Users\$VMUser\multiseat_vm_desktop.png"
        Invoke-VM @"
Set-Content C:\Users\$VMUser\multiseat_vm_shot.ps1 @'
Add-Type -AssemblyName System.Drawing, System.Windows.Forms
if ('$Activate') { `$null = (New-Object -ComObject WScript.Shell).AppActivate('$Activate'); Start-Sleep -Milliseconds 800 }
`$b = [System.Windows.Forms.SystemInformation]::VirtualScreen
`$bmp = New-Object System.Drawing.Bitmap `$b.Width, `$b.Height
[System.Drawing.Graphics]::FromImage(`$bmp).CopyFromScreen(`$b.X, `$b.Y, 0, 0, `$bmp.Size)
`$bmp.Save('$remote')
'@
Remove-Item '$remote' -ErrorAction SilentlyContinue
"@
        Start-InSession 'powershell.exe' "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\Users\$VMUser\multiseat_vm_shot.ps1" 'MultiseatShot'
        Start-Sleep -Seconds 4
        scp -q "${SshAlias}:$($remote -replace '\\', '/')" $Out
        if ($LASTEXITCODE) { throw 'No screenshot (is a user signed in on the VM console?)' }
        $Out
    }
    'checkpoint' {
        $name = if ($Rest) { $Rest -join ' ' } else { "dev $(Get-Date -Format 'yyyy-MM-dd HH:mm')" }
        Checkpoint-VM -Name $VMName -SnapshotName $name
        "Checkpoint '$name' created."
    }
    'restore' {
        if (-not $Rest) { Get-VMCheckpoint -VMName $VMName | Format-Table Name, CreationTime; return }
        Restore-VMCheckpoint -VMName $VMName -Name ($Rest -join ' ') -Confirm:$false
        if ((Get-VM $VMName).State -ne 'Running') { Start-VM $VMName }
        "Restored '$($Rest -join ' ')'."
    }
}
