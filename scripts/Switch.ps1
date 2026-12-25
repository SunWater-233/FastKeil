param(
    [ValidateSet('Enable', 'Restore')][string]$Mode = 'Enable',
    [string]$UV4 = '',
    [string]$KeilRoot = '',
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'

if ([string]::IsNullOrWhiteSpace($KeilRoot) -and -not [string]::IsNullOrWhiteSpace($UV4)) {
    $KeilRoot = Split-Path -Path $UV4.TrimEnd('\', '/') -Parent
}

$argsMap = @{
    Mode      = $Mode
    Component = 'PackInstaller'
}
if (-not [string]::IsNullOrWhiteSpace($KeilRoot)) { $argsMap['KeilRoot'] = $KeilRoot }
if ($SkipBuild) { $argsMap['SkipBuild'] = $true }

& (Join-Path $PSScriptRoot 'InstallFastKeil.ps1') @argsMap
