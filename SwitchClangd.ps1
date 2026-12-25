param(
    [ValidateSet('Enable', 'Restore')][string]$Mode = 'Enable',
    [string]$KeilRoot = "$env:LOCALAPPDATA\Keil_v5",
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'

if (Get-Process -Name UV4 -ErrorAction SilentlyContinue) {
    throw 'Close Keil uVision (UV4.exe) first.'
}

$targets = @(
    @{
        Label  = 'AC5 (UVAC.dll)'
        Target = Join-Path $KeilRoot 'UV4\UVAC.dll'
        Backup = Join-Path $KeilRoot 'UV4\UVAC.Original.dll'
        Hash   = 'EADB9D57E59C3564D19312B1DA18C7D601EF17C2DD7DEE43A0325E714ED7C1E7'
    },
    @{
        Label  = 'AC6 (UvClang.dll)'
        Target = Join-Path $KeilRoot 'ARM\ARMCLANG\bin\UvClang.dll'
        Backup = Join-Path $KeilRoot 'ARM\ARMCLANG\bin\UvClang.Original.dll'
        Hash   = '80B91CD7CEDEF1BB2963586078CCBE29FDADDFE783EAD131A1509B3C80BD376B'
    }
)

# Pre-validate all existing targets before making any changes
$present = @()
foreach ($t in $targets) {
    if (-not (Test-Path -LiteralPath $t.Target)) { continue }
    $active = (Get-Item -LiteralPath $t.Target).VersionInfo.ProductName -eq 'FastKeil'
    if ($active) {
        if (-not (Test-Path -LiteralPath $t.Backup) -or (Get-FileHash -LiteralPath $t.Backup).Hash -ne $t.Hash) {
            throw "$($t.Label): Original backup missing or hash mismatch. No changes made."
        }
    } else {
        if ((Get-FileHash -LiteralPath $t.Target).Hash -ne $t.Hash -or (Test-Path -LiteralPath $t.Backup)) {
            throw "$($t.Label): Unknown Keil version or unexpected backup present. No changes made."
        }
    }
    $t.Active = $active
    $present += $t
}

if ($present.Count -eq 0) {
    throw "No Keil UVAC.dll or UvClang.dll found under '$KeilRoot'."
}

if ($Mode -eq 'Restore') {
    foreach ($t in $present) {
        if ($t.Active) {
            [IO.File]::Replace($t.Backup, $t.Target, [NullString]::Value)
        }
        if ((Get-FileHash -LiteralPath $t.Target).Hash -ne $t.Hash) {
            throw "$($t.Label): Restore hash verification failed."
        }
        Write-Output "$($t.Label): Original restored and verified."
    }
    return
}

$srcDir = Join-Path $PSScriptRoot 'native\FastKeil.ClangdBridge'
$buildDir = Join-Path $srcDir 'build'
$builtDll = Join-Path $buildDir 'FastKeil.ClangdBridge.dll'

if (-not $SkipBuild) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere)) { throw 'vswhere.exe not found.' }
    $vsPath = & $vswhere -latest -products * -property installationPath
    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvarsall.bat'
    if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvarsall.bat not found at $vcvars" }

    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) { throw 'cmake not found on PATH.' }
    $ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
    if (-not $ninja) { throw 'ninja not found on PATH.' }

    $cmdLine = "call `"$vcvars`" amd64_x86 >nul && `"$cmake`" -S `"$srcDir`" -B `"$buildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=Release && `"$cmake`" --build `"$buildDir`" --config Release"
    cmd /c $cmdLine
    if ($LASTEXITCODE -ne 0) { throw 'Native x86 build failed.' }
}

if (-not (Test-Path -LiteralPath $builtDll)) { throw "Built DLL not found: $builtDll" }
if ((Get-Item -LiteralPath $builtDll).VersionInfo.ProductName -ne 'FastKeil') {
    throw 'Built DLL ProductName mismatch.'
}

$artifactsDir = Join-Path $PSScriptRoot 'artifacts'
New-Item -ItemType Directory -Force -Path $artifactsDir | Out-Null
Copy-Item -LiteralPath $builtDll -Destination (Join-Path $artifactsDir 'FastKeil.ClangdBridge.dll') -Force

foreach ($t in $present) {
    $stage = Join-Path (Split-Path $t.Target) ("FastKeilBridge-" + [guid]::NewGuid() + ".dll")
    try {
        Copy-Item -LiteralPath $builtDll -Destination $stage
        if ($t.Active) {
            [IO.File]::Replace($stage, $t.Target, [NullString]::Value)
        } else {
            [IO.File]::Replace($stage, $t.Target, $t.Backup)
        }
        Write-Output "$($t.Label): FastKeil Clangd Bridge enabled."
    } finally {
        if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Force }
    }
}
