# Builds Multiseat from a plain PowerShell prompt: finds Visual Studio via
# vswhere, loads the x64 developer environment, then runs the CMake preset
# using the CMake + Ninja bundled with VS.
#   .\build.ps1                    # Ninja debug   -> build\debug\bin
#   .\build.ps1 -Preset release    # Ninja release -> build\release\bin
#   .\build.ps1 -Run               # build then launch the frontend
#   .\build.ps1 -Sln               # generate build\vs\Multiseat.slnx (Debug + Release) and open it
#   .\build.ps1 -Sln -Build        # ...and build both configurations first
param(
    [ValidateSet('debug', 'release')] [string]$Preset = 'debug',
    [switch]$Run,
    [switch]$Sln,
    [switch]$Build,
    [switch]$NoOpen
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

if (-not (Test-Path "$root/third_party/imgui/imgui.h")) {
    git -C $root submodule update --init --recursive
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ x64 toolset was not found.' }

# Import the x64 dev environment into this process (VsDevCmd itself calls vswhere).
$env:PATH = "$(Split-Path $vswhere);$env:PATH"
$envDump = & cmd /c "`"$vs\Common7\Tools\VsDevCmd.bat`" -arch=x64 -host_arch=x64 -no_logo && set"
foreach ($line in $envDump) {
    if ($line -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

Push-Location $root
try {
    if ($Sln) {
        cmake --preset vs2026
        if ($LASTEXITCODE) { throw 'CMake configure failed' }
        if ($Build) {
            foreach ($p in 'vs-debug', 'vs-release') {
                cmake --build --preset $p
                if ($LASTEXITCODE) { throw "Build failed ($p)" }
            }
        }
        $slnx = "$root\build\vs\Multiseat.slnx"
        Write-Host "Solution: $slnx"
        if (-not $NoOpen) { Start-Process "$vs\Common7\IDE\devenv.exe" -ArgumentList "`"$slnx`"" }
        return
    }

    cmake --preset $Preset -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    if ($LASTEXITCODE) { throw 'CMake configure failed' }
    cmake --build --preset $Preset
    if ($LASTEXITCODE) { throw 'Build failed' }
    # compile_commands.json at the root lets clangd / VS Code find includes.
    Copy-Item "build/$Preset/compile_commands.json" "$root/compile_commands.json" -Force
} finally { Pop-Location }

$exe = "$root/build/$Preset/bin/MultiseatFrontend.exe"
Write-Host "Built $exe"
if ($Run) { Start-Process $exe -WorkingDirectory (Split-Path $exe) }
