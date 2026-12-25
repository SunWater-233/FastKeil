@echo off
powershell.exe -NoProfile -Command "$ErrorActionPreference='Stop'; $p=Join-Path $env:LOCALAPPDATA 'Keil_v5\UV4\PackInstaller.exe'; $b=Join-Path (Split-Path $p) 'PackInstaller.Original.exe'; if((Get-Item $p).VersionInfo.ProductName -ne 'FastKeil' -or [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash([IO.File]::ReadAllBytes($b))).Replace('-','') -ne 'E71D17E9D9E6ECCFABB41845EB2A2735B62BF34D148F49A9C7D1600993506119'){throw 'Unexpected version. No changes made.'}; [IO.File]::Replace($b,$p,[NullString]::Value); Write-Output 'Original restored.'"
pause


