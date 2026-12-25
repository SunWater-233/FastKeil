param(
    [ValidateSet('Enable', 'Restore')][string]$Mode = 'Enable',
    [string]$KeilRoot = '',
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'

if (Get-Process -Name UV4 -ErrorAction SilentlyContinue) {
    throw 'Close Keil uVision (UV4.exe) first.'
}

function Resolve-KeilRoot([string]$ExplicitRoot) {
    if (-not [string]::IsNullOrWhiteSpace($ExplicitRoot)) {
        if (-not (Test-Path -LiteralPath (Join-Path $ExplicitRoot 'UV4\UV4.exe'))) {
            throw "Keil UV4.exe not found under specified KeilRoot '$ExplicitRoot'."
        }
        return $ExplicitRoot
    }

    $candidates = @(
        "$env:LOCALAPPDATA\Keil_v5",
        'C:\Keil_v5'
    )

    foreach ($regPath in @(
        'HKLM:\SOFTWARE\WOW6432Node\Keil\Products\MDK',
        'HKLM:\SOFTWARE\Keil\Products\MDK',
        'HKCU:\SOFTWARE\Keil\Products\MDK'
    )) {
        if (Test-Path -LiteralPath $regPath) {
            $mdkPath = (Get-ItemProperty -LiteralPath $regPath -Name Path -ErrorAction SilentlyContinue).Path
            if ($mdkPath) {
                $parent = Split-Path -Path $mdkPath -Parent
                if ($parent -and ($candidates -notcontains $parent)) { $candidates += $parent }
            }
        }
    }

    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath (Join-Path $c 'UV4\UV4.exe'))) {
            return $c
        }
    }

    throw "Keil installation not found. Pass -KeilRoot (e.g. -KeilRoot 'C:\Keil_v5')."
}

$KeilRoot = Resolve-KeilRoot $KeilRoot
$uv4Exe = Join-Path $KeilRoot 'UV4\UV4.exe'
$uv4Version = (Get-Item -LiteralPath $uv4Exe).VersionInfo.FileVersion

$scriptRoot = $PSScriptRoot
$parentRoot = Split-Path -Path $scriptRoot -Parent
$localManifestPath = Join-Path $scriptRoot 'keil-manifest.json'
$localDllPath = Join-Path $scriptRoot 'FastKeil.ClangdBridge.dll'
$repoRoot = if (Test-Path -LiteralPath (Join-Path $scriptRoot 'native\FastKeil.ClangdBridge\keil-manifest.json')) {
    $scriptRoot
} elseif ($parentRoot -and (Test-Path -LiteralPath (Join-Path $parentRoot 'native\FastKeil.ClangdBridge\keil-manifest.json'))) {
    $parentRoot
} else {
    $scriptRoot
}
$srcDir = Join-Path $repoRoot 'native\FastKeil.ClangdBridge'
$repoManifestPath = Join-Path $srcDir 'keil-manifest.json'

$isReleaseLayout = (Test-Path -LiteralPath $localManifestPath) -and -not (Test-Path -LiteralPath $repoManifestPath)
$manifestPath = if ($isReleaseLayout) { $localManifestPath } else { $repoManifestPath }
if (-not (Test-Path -LiteralPath $manifestPath)) {
    throw "Manifest not found: $manifestPath"
}
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json

# Collect known valid SHA-256 hashes per target relative path across all verified Keil versions
$knownByRelPath = @{}
foreach ($verEntry in $manifest.versions) {
    foreach ($t in $verEntry.targets) {
        $rel = $t.relativePath
        if (-not $knownByRelPath.ContainsKey($rel)) {
            $knownByRelPath[$rel] = @{
                Label              = $t.label
                RelativePath       = $rel
                BackupRelativePath = $t.backupRelativePath
                Matches            = @{}
            }
        }
        $knownByRelPath[$rel].Matches[$t.sha256.ToUpperInvariant()] = @{
            Version    = $verEntry.version
            AbiProfile = $verEntry.abiProfile
        }
    }
}

# Pre-validate all existing targets before making any changes
$present = @()
foreach ($entry in $knownByRelPath.Values) {
    $targetPath = Join-Path $KeilRoot $entry.RelativePath
    $backupPath = Join-Path $KeilRoot $entry.BackupRelativePath
    if (-not (Test-Path -LiteralPath $targetPath)) { continue }

    $active = (Get-Item -LiteralPath $targetPath).VersionInfo.ProductName -eq 'FastKeil'
    if ($active) {
        if (-not (Test-Path -LiteralPath $backupPath)) {
            throw "$($entry.Label): Original backup missing at '$backupPath'. No changes made."
        }
        $origHash = (Get-FileHash -LiteralPath $backupPath -Algorithm SHA256).Hash.ToUpperInvariant()
        if (-not $entry.Matches.ContainsKey($origHash)) {
            throw "$($entry.Label): Original backup hash '$origHash' is not in keil-manifest.json (UV4 $uv4Version). No changes made."
        }
        $matched = $entry.Matches[$origHash]
    } else {
        if (Test-Path -LiteralPath $backupPath) {
            throw "$($entry.Label): Unexpected backup present at '$backupPath'. No changes made."
        }
        $origHash = (Get-FileHash -LiteralPath $targetPath -Algorithm SHA256).Hash.ToUpperInvariant()
        if (-not $entry.Matches.ContainsKey($origHash)) {
            throw "$($entry.Label): Unverified Keil binary (UV4 $uv4Version, SHA256=$origHash). Add it to keil-manifest.json only after ABI verification. No changes made."
        }
        $matched = $entry.Matches[$origHash]
    }

    $present += @{
        Label      = $entry.Label
        Target     = $targetPath
        Backup     = $backupPath
        Hash       = $origHash
        Active     = $active
        Version    = $matched.Version
        AbiProfile = $matched.AbiProfile
    }
}

if ($present.Count -eq 0) {
    throw "No Keil UVAC.dll or UvClang.dll found under '$KeilRoot'."
}

Write-Output "Detected Keil root: $KeilRoot (UV4 $uv4Version)"

if ($Mode -eq 'Restore') {
    foreach ($t in $present) {
        if ($t.Active) {
            [IO.File]::Replace($t.Backup, $t.Target, [NullString]::Value)
        }
        if ((Get-FileHash -LiteralPath $t.Target -Algorithm SHA256).Hash.ToUpperInvariant() -ne $t.Hash) {
            throw "$($t.Label): Restore hash verification failed."
        }
        Write-Output "$($t.Label): Original restored and verified (MDK $($t.Version))."
    }
    return
}

if ($isReleaseLayout) {
    $builtDll = $localDllPath
} else {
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
}

if (-not (Test-Path -LiteralPath $builtDll)) { throw "Built DLL not found: $builtDll" }
if ((Get-Item -LiteralPath $builtDll).VersionInfo.ProductName -ne 'FastKeil') {
    throw 'Built DLL ProductName mismatch.'
}

if (-not $isReleaseLayout) {
    $artifactsDir = Join-Path $repoRoot 'artifacts'
    New-Item -ItemType Directory -Force -Path $artifactsDir | Out-Null
    Copy-Item -LiteralPath $builtDll -Destination (Join-Path $artifactsDir 'FastKeil.ClangdBridge.dll') -Force
}

foreach ($t in $present) {
    $stage = Join-Path (Split-Path $t.Target) ("FastKeilBridge-" + [guid]::NewGuid() + ".dll")
    try {
        Copy-Item -LiteralPath $builtDll -Destination $stage
        if ($t.Active) {
            [IO.File]::Replace($stage, $t.Target, [NullString]::Value)
        } else {
            [IO.File]::Replace($stage, $t.Target, $t.Backup)
        }
        Write-Output "$($t.Label): FastKeil Clangd Bridge enabled (MDK $($t.Version), abi=$($t.AbiProfile))."
    } finally {
        if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Force }
    }
}

function Find-ClangdExecutable {
    $dataDir = Join-Path $env:LOCALAPPDATA 'FastKeil'
    $iniPath = Join-Path $dataDir 'clangd-bridge.ini'
    if (Test-Path -LiteralPath $iniPath) {
        foreach ($line in (Get-Content -LiteralPath $iniPath -ErrorAction SilentlyContinue)) {
            if ($line -match '^\s*clangd_path\s*=\s*(.+?)\s*$') {
                $p = $Matches[1].Trim('"')
                if ($p -and (Test-Path -LiteralPath $p)) { return $p }
            }
        }
    }
    if ($env:FASTKEIL_CLANGD_PATH -and (Test-Path -LiteralPath $env:FASTKEIL_CLANGD_PATH)) {
        return $env:FASTKEIL_CLANGD_PATH
    }
    $candidates = @(
        (Join-Path $dataDir 'clangd\clangd.exe'),
        (Join-Path $dataDir 'clangd\bin\clangd.exe'),
        'C:\msys64\ucrt64\bin\clangd.exe',
        'C:\msys64\mingw64\bin\clangd.exe',
        'C:\Program Files\LLVM\bin\clangd.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clangd.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\Llvm\x64\bin\clangd.exe'
    )
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c) { return $c }
    }
    $inPath = Get-Command clangd.exe -ErrorAction SilentlyContinue
    if ($inPath) { return $inPath.Source }
    return $null
}

$detectedClangd = Find-ClangdExecutable
if ($detectedClangd) {
    Write-Output "Detected clangd: $detectedClangd"
} else {
    Write-Warning "clangd.exe not found yet. Download clangd (https://github.com/clangd/clangd/releases) and extract it to '$env:LOCALAPPDATA\FastKeil\clangd\' (so bin\clangd.exe exists), or install LLVM and add clangd.exe to PATH."
}
