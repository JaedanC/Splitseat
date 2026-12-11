@echo off
rem Runs setup.py (next to this file) with the given arguments. Finds Python 3, or offers to
rem install it with winget, and installs the Visual C++ runtime the programs need if it is missing.
rem Used by Install.cmd, Uninstall.cmd and Check.cmd.
setlocal EnableExtensions
cd /d "%~dp0"

call :find_python
if not defined PY (
    echo Multiseat's installer needs Python 3, which is not installed on this PC.
    where winget >nul 2>nul || (
        echo Install it from https://www.python.org/downloads/ ^(tick "Add python.exe to PATH"^), then run this again.
        goto :fail
    )
    choice /c YN /m "Install Python 3.12 now with winget"
    if errorlevel 2 goto :fail
    winget install -e --id Python.Python.3.12 --accept-package-agreements --accept-source-agreements
    call :find_python
    if not defined PY (
        echo Python was installed but this window cannot see it yet. Close it and run this again.
        goto :fail
    )
)

if /i "%~1"=="install" if not exist "%SystemRoot%\System32\vcruntime140_1.dll" (
    echo The Microsoft Visual C++ runtime is missing ^(Multiseat's programs need it^).
    where winget >nul 2>nul && (
        winget install -e --id Microsoft.VCRedist.2015+.x64 --accept-package-agreements --accept-source-agreements
    ) || (
        echo Install it from https://aka.ms/vs/17/release/vc_redist.x64.exe, then run this again.
        goto :fail
    )
)

%PY% "%~dp0setup.py" %*
set CODE=%ERRORLEVEL%
echo.
pause
exit /b %CODE%

:fail
echo.
pause
exit /b 1

:find_python
set PY=
rem The py launcher first; "python" may be the Microsoft Store stub, so make sure it really runs.
py -3 -c "import sys" >nul 2>nul && (set PY=py -3& exit /b 0)
python -c "import sys; sys.exit(0 if sys.version_info[0] == 3 else 1)" >nul 2>nul && (set PY=python& exit /b 0)
for %%P in ("%LOCALAPPDATA%\Programs\Python\Python312\python.exe" "%ProgramFiles%\Python312\python.exe" "%LOCALAPPDATA%\Programs\Python\Launcher\py.exe") do (
    if exist %%P (set PY=%%P& exit /b 0)
)
exit /b 0
