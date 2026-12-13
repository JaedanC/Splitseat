# Move the spike's stored seat password (spike.ps1 setcred, DPAPI machine scope) into the service's
# LSA store (MultiseatService --set-password <seat>), without displaying it. VM helper, elevated.
param([Parameter(Mandatory)] [int]$Seat, [string]$Service = (Join-Path (Split-Path (Split-Path $PSScriptRoot)) 'build\debug\bin\MultiseatService.exe'))
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Security
$blob = [IO.File]::ReadAllBytes('C:\ProgramData\Multiseat\spike\seat.cred')
$bytes = [Security.Cryptography.ProtectedData]::Unprotect($blob, [Text.Encoding]::Unicode.GetBytes('MultiseatSpike'), 'LocalMachine')
$parts = [Text.Encoding]::Unicode.GetString($bytes).Split([char]0)
[Array]::Clear($bytes, 0, $bytes.Length)
"account in the spike store: $($parts[0])"
$psi = New-Object Diagnostics.ProcessStartInfo $Service, "--set-password $Seat"
$psi.UseShellExecute = $false; $psi.RedirectStandardInput = $true; $psi.RedirectStandardOutput = $true
$p = [Diagnostics.Process]::Start($psi)
$p.StandardInput.WriteLine($parts[1]); $p.StandardInput.Close()
$parts = $null
$p.StandardOutput.ReadToEnd().Trim()
$p.WaitForExit()
