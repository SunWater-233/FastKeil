@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0InstallFastKeil.ps1" -Mode Restore %*
pause
