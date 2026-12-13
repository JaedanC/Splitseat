@echo off
rem Removes Multiseat and puts back every setting it changed (also turns test signing off if
rem setup turned it on). Restart Windows afterwards.
setlocal
set EXTRA=
echo Seat accounts made with Multiseat's "New account..." can be kept or deleted.
echo Deleting them also deletes their files and game logins.
choice /c NY /m "Delete those seat accounts too"
if errorlevel 2 set EXTRA=--remove-seat-accounts
call "%~dp0_run.cmd" uninstall %EXTRA%
