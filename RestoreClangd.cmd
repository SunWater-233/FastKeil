@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0SwitchClangd.ps1" -Mode Restore %*
pause
