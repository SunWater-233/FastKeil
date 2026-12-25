param(
    [ValidateSet('Enable', 'Restore', 'Status')][string]$Mode = 'Enable',
    [ValidateSet('All', 'PackInstaller', 'Clangd')][string]$Component = 'All',
    [string]$KeilRoot = '',
    [switch]$All,
    [switch]$SkipBuild,
    [switch]$NonInteractive
)
$ErrorActionPreference = 'Stop'

$scriptRoot = $PSScriptRoot
$parentRoot = Split-Path -Path $scriptRoot -Parent
$localManifestPath = Join-Path $scriptRoot 'keil-manifest.json'
$repoRoot = if (Test-Path -LiteralPath (Join-Path $scriptRoot 'native\FastKeil.ClangdBridge\keil-manifest.json')) {
    $scriptRoot
} elseif ($parentRoot -and (Test-Path -LiteralPath (Join-Path $parentRoot 'native\FastKeil.ClangdBridge\keil-manifest.json'))) {
    $parentRoot
} else {
    $scriptRoot
}
$nativeSrcDir = Join-Path $repoRoot 'native\FastKeil.ClangdBridge'
$repoManifestPath = Join-Path $nativeSrcDir 'keil-manifest.json'
$repoFastKeilProj = Join-Path $repoRoot 'src\FastKeil\FastKeil.csproj'
$localFastKeilExe = Join-Path $scriptRoot 'FastKeil.exe'
$localClangdDll = Join-Path $scriptRoot 'FastKeil.ClangdBridge.dll'

$isReleaseLayout = (Test-Path -LiteralPath $localManifestPath) -and -not (Test-Path -LiteralPath $repoManifestPath)
$manifestPath = if ($isReleaseLayout) { $localManifestPath } else { $repoManifestPath }
if (-not (Test-Path -LiteralPath $manifestPath)) {
    throw "Manifest not found: $manifestPath"
}
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json

# Known verified original PackInstaller.exe SHA-256 hashes (other genuine Keil PackInstaller.exe
# versions with cpackget.exe are also accepted and their hashes are recorded in backups.json).
$knownPackInstallerHashes = @{
    'E71D17E9D9E6ECCFABB41845EB2A2735B62BF34D148F49A9C7D1600993506119' = '5.43.1.0 (PackInstaller 1.4.1.1)'
}

$fastKeilDataDir = Join-Path $env:LOCALAPPDATA 'FastKeil'
$backupStatePath = Join-Path $fastKeilDataDir 'backups.json'

function Normalize-FullPath([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path)) { return '' }
    try {
        return [IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
    } catch {
        return $Path.TrimEnd('\', '/')
    }
}

function Load-BackupState {
    $map = @{}
    if (-not (Test-Path -LiteralPath $backupStatePath)) { return $map }
    try {
        $obj = Get-Content -LiteralPath $backupStatePath -Raw | ConvertFrom-Json
        if ($obj) {
            foreach ($prop in $obj.PSObject.Properties) {
                $map[$prop.Name.ToLowerInvariant()] = $prop.Value
            }
        }
    } catch {
        # Ignore malformed state file and recreate on next write
    }
    return $map
}

function Save-BackupState([hashtable]$State) {
    New-Item -ItemType Directory -Force -Path $fastKeilDataDir | Out-Null
    $tmp = "$backupStatePath.tmp"
    $json = $State | ConvertTo-Json -Depth 5
    [IO.File]::WriteAllText($tmp, $json, [Text.UTF8Encoding]::new($false))
    if (Test-Path -LiteralPath $backupStatePath) {
        [IO.File]::Replace($tmp, $backupStatePath, [NullString]::Value)
    } else {
        [IO.File]::Move($tmp, $backupStatePath)
    }
}

function Record-BackupHash([string]$BackupPath, [string]$Sha256, [string]$FileVersion, [string]$Uv4Version) {
    $state = Load-BackupState
    $key = (Normalize-FullPath $BackupPath).ToLowerInvariant()
    $state[$key] = [ordered]@{
        sha256      = $Sha256.ToUpperInvariant()
        fileVersion = $FileVersion
        uv4Version  = $Uv4Version
        recordedAt  = (Get-Date).ToString('o')
    }
    Save-BackupState $state
}

function Get-RecordedBackupHash([string]$BackupPath) {
    $state = Load-BackupState
    $key = (Normalize-FullPath $BackupPath).ToLowerInvariant()
    if ($state.ContainsKey($key) -and $state[$key].sha256) {
        return ([string]$state[$key].sha256).ToUpperInvariant()
    }
    return $null
}

function Remove-BackupHashRecord([string]$BackupPath) {
    if (-not (Test-Path -LiteralPath $backupStatePath)) { return }
    $state = Load-BackupState
    $key = (Normalize-FullPath $BackupPath).ToLowerInvariant()
    if ($state.ContainsKey($key)) {
        $state.Remove($key)
        Save-BackupState $state
    }
}

function Test-GenuineKeilPackInstaller([string]$ExePath) {
    if (-not (Test-Path -LiteralPath $ExePath)) { return $false }
    $vi = (Get-Item -LiteralPath $ExePath).VersionInfo
    if ($vi.ProductName -eq 'FastKeil') { return $false }
    $isKeilProd = ($vi.ProductName -eq 'Pack Installer') -or ($vi.FileDescription -eq 'Pack Installer')
    $isKeilOrig = ($vi.OriginalFilename -ieq 'PackInstaller.exe') -or ($vi.OriginalFilename -ieq 'PackInstaller')
    return ($isKeilProd -and $isKeilOrig)
}

function Resolve-KeilRootInput([string]$RawInput) {
    if ([string]::IsNullOrWhiteSpace($RawInput)) { return $null }
    $cleaned = $RawInput.Trim().Trim('"', "'").Trim()
    if ([string]::IsNullOrWhiteSpace($cleaned)) { return $null }

    $norm = Normalize-FullPath $cleaned
    if (Test-Path -LiteralPath (Join-Path $norm 'UV4\UV4.exe')) {
        return $norm
    }
    if ((Split-Path -Path $norm -Leaf) -ieq 'UV4' -and (Test-Path -LiteralPath (Join-Path $norm 'UV4.exe'))) {
        return (Normalize-FullPath (Split-Path -Path $norm -Parent))
    }
    if ((Split-Path -Path $norm -Leaf) -ieq 'UV4.exe' -and (Test-Path -LiteralPath $norm)) {
        $uv4Dir = Split-Path -Path $norm -Parent
        return (Normalize-FullPath (Split-Path -Path $uv4Dir -Parent))
    }
    return $null
}

function Prompt-ManualKeilRoot {
    while ($true) {
        $raw = Read-Host "Enter Keil installation path (e.g. D:\Keil_v5 or drag folder here, Q to Quit)"
        if ($null -eq $raw) { return $null }
        $trimmed = $raw.Trim()
        if ($trimmed -ieq 'Q') { return $null }

        $resolved = Resolve-KeilRootInput $trimmed
        if ($resolved) {
            return $resolved
        }
        Write-Warning "Keil UV4\UV4.exe not found under '$trimmed'. Please enter the Keil root folder (e.g. D:\Keil_v5) or Q to quit."
    }
}

function Discover-KeilRoots([string]$ExplicitRoot) {
    if (-not [string]::IsNullOrWhiteSpace($ExplicitRoot)) {
        $resolved = Resolve-KeilRootInput $ExplicitRoot
        if (-not $resolved) {
            throw "Keil UV4.exe not found under specified KeilRoot '$ExplicitRoot'."
        }
        return @($resolved)
    }

    $rawCandidates = New-Object System.Collections.Generic.List[string]
    $rawCandidates.Add((Join-Path $env:LOCALAPPDATA 'Keil_v5'))
    $rawCandidates.Add('C:\Keil_v5')

    foreach ($regPath in @(
        'HKLM:\SOFTWARE\WOW6432Node\Keil\Products\MDK',
        'HKLM:\SOFTWARE\Keil\Products\MDK',
        'HKCU:\SOFTWARE\Keil\Products\MDK'
    )) {
        if (Test-Path -LiteralPath $regPath) {
            $mdkPath = (Get-ItemProperty -LiteralPath $regPath -Name Path -ErrorAction SilentlyContinue).Path
            if ($mdkPath) {
                $parent = Split-Path -Path $mdkPath -Parent
                if ($parent) { $rawCandidates.Add($parent) }
            }
        }
    }

    foreach ($baseDir in @($env:LOCALAPPDATA, 'C:\', 'D:\')) {
        if ($baseDir -and (Test-Path -LiteralPath $baseDir)) {
            $dirs = Get-ChildItem -LiteralPath $baseDir -Directory -Filter 'Keil*' -ErrorAction SilentlyContinue
            foreach ($d in $dirs) {
                $rawCandidates.Add($d.FullName)
            }
        }
    }

    $seen = @{}
    $found = New-Object System.Collections.Generic.List[string]
    foreach ($c in $rawCandidates) {
        if ([string]::IsNullOrWhiteSpace($c)) { continue }
        $norm = Normalize-FullPath $c
        $key = $norm.ToLowerInvariant()
        if ($seen.ContainsKey($key)) { continue }
        if (Test-Path -LiteralPath (Join-Path $norm 'UV4\UV4.exe')) {
            $seen[$key] = $true
            $found.Add($norm)
        }
    }

    return $found.ToArray()
}

# Build manifest hash index for Clangd Bridge targets
$knownClangdByRelPath = @{}
$verifiedClangdVersions = @($manifest.versions | ForEach-Object { $_.version })
foreach ($verEntry in $manifest.versions) {
    foreach ($t in $verEntry.targets) {
        $rel = $t.relativePath
        if (-not $knownClangdByRelPath.ContainsKey($rel)) {
            $knownClangdByRelPath[$rel] = @{
                Label              = $t.label
                RelativePath       = $rel
                BackupRelativePath = $t.backupRelativePath
                Matches            = @{}
            }
        }
        $knownClangdByRelPath[$rel].Matches[$t.sha256.ToUpperInvariant()] = @{
            Version    = $verEntry.version
            AbiProfile = $verEntry.abiProfile
        }
    }
}

function Inspect-KeilRoot([string]$Root) {
    $uv4Exe = Join-Path $Root 'UV4\UV4.exe'
    $uv4Version = (Get-Item -LiteralPath $uv4Exe).VersionInfo.FileVersion

    # --- Inspect Pack Installer ---
    $piTarget = Join-Path $Root 'UV4\PackInstaller.exe'
    $piBackup = Join-Path $Root 'UV4\PackInstaller.Original.exe'
    $cpackget = Join-Path $Root 'ARM\cmsis-toolbox\bin\cpackget.exe'
    $toolsIni = Join-Path $Root 'TOOLS.INI'

    $pi = [ordered]@{
        Target        = $piTarget
        Backup        = $piBackup
        Active        = $false
        Eligible      = $false
        CanRestore    = $false
        OriginalHash  = $null
        OriginalVer   = $null
        VerifiedKind  = $null
        SkipReason    = $null
        RestoreReason = $null
    }

    if (-not (Test-Path -LiteralPath $piTarget)) {
        $pi.SkipReason = "UV4\PackInstaller.exe not found."
        $pi.RestoreReason = $pi.SkipReason
    } else {
        $pi.Active = ((Get-Item -LiteralPath $piTarget).VersionInfo.ProductName -eq 'FastKeil')
        $hasCpackget = Test-Path -LiteralPath $cpackget
        $hasRtePath = $false
        if (Test-Path -LiteralPath $toolsIni) {
            $hasRtePath = [bool](Select-String -LiteralPath $toolsIni -Pattern '^RTEPATH=' -Quiet -ErrorAction SilentlyContinue)
        }

        if ($pi.Active) {
            if (-not (Test-Path -LiteralPath $piBackup)) {
                $pi.SkipReason = "Original backup missing at '$piBackup'."
                $pi.RestoreReason = $pi.SkipReason
            } else {
                $origHash = (Get-FileHash -LiteralPath $piBackup -Algorithm SHA256).Hash.ToUpperInvariant()
                $origVer = (Get-Item -LiteralPath $piBackup).VersionInfo.FileVersion
                $recorded = Get-RecordedBackupHash $piBackup
                $isKnown = $knownPackInstallerHashes.ContainsKey($origHash)
                $isGenuine = Test-GenuineKeilPackInstaller $piBackup

                if ($recorded -and $origHash -ne $recorded) {
                    $pi.SkipReason = "Backup hash mismatch against recorded hash ($origHash != $recorded)."
                    $pi.RestoreReason = $pi.SkipReason
                } elseif (-not ($recorded -or $isKnown -or $isGenuine)) {
                    $pi.SkipReason = "Original backup at '$piBackup' is not a recognized Keil PackInstaller.exe."
                    $pi.RestoreReason = $pi.SkipReason
                } else {
                    $pi.OriginalHash = $origHash
                    $pi.OriginalVer = $origVer
                    $pi.VerifiedKind = if ($isKnown) { 'Manifest' } elseif ($recorded) { 'RecordedBackup' } else { 'GenuineKeil' }
                    $pi.CanRestore = $true
                    if (-not $hasCpackget) {
                        $pi.SkipReason = "MDK $uv4Version does not include ARM\cmsis-toolbox\bin\cpackget.exe (required by FastKeil Pack Installer)."
                    } elseif (-not $hasRtePath) {
                        $pi.SkipReason = "TOOLS.INI missing or does not define RTEPATH=."
                    } else {
                        $pi.Eligible = $true
                    }
                }
            }
        } else {
            if (Test-Path -LiteralPath $piBackup) {
                $pi.SkipReason = "Unexpected backup already exists at '$piBackup'."
            } elseif (-not $hasCpackget) {
                $pi.SkipReason = "MDK $uv4Version does not include ARM\cmsis-toolbox\bin\cpackget.exe (Pack Installer replacement requires MDK 5.38+ with CMSIS-Toolbox)."
            } elseif (-not $hasRtePath) {
                $pi.SkipReason = "TOOLS.INI missing or does not define RTEPATH=."
            } else {
                $origHash = (Get-FileHash -LiteralPath $piTarget -Algorithm SHA256).Hash.ToUpperInvariant()
                $origVer = (Get-Item -LiteralPath $piTarget).VersionInfo.FileVersion
                $isKnown = $knownPackInstallerHashes.ContainsKey($origHash)
                $isGenuine = Test-GenuineKeilPackInstaller $piTarget
                if (-not ($isKnown -or $isGenuine)) {
                    $pi.SkipReason = "Unrecognized PackInstaller.exe (SHA256=$origHash)."
                } else {
                    $pi.OriginalHash = $origHash
                    $pi.OriginalVer = $origVer
                    $pi.VerifiedKind = if ($isKnown) { 'Manifest' } else { 'GenuineKeil' }
                    $pi.Eligible = $true
                }
            }
        }
    }

    # --- Inspect Clangd Bridge ---
    $clangd = [ordered]@{
        Active        = $false
        Eligible      = $false
        CanRestore    = $false
        Targets       = @()
        AbiProfile    = $null
        MatchedVer    = $null
        SkipReason    = $null
        RestoreReason = $null
    }

    $targets = @()
    $errors = New-Object System.Collections.Generic.List[string]
    foreach ($entry in $knownClangdByRelPath.Values) {
        $targetPath = Join-Path $Root $entry.RelativePath
        $backupPath = Join-Path $Root $entry.BackupRelativePath
        if (-not (Test-Path -LiteralPath $targetPath)) { continue }

        $active = ((Get-Item -LiteralPath $targetPath).VersionInfo.ProductName -eq 'FastKeil')
        if ($active) {
            if (-not (Test-Path -LiteralPath $backupPath)) {
                $errors.Add("$($entry.Label): Original backup missing at '$backupPath'.")
                continue
            }
            $origHash = (Get-FileHash -LiteralPath $backupPath -Algorithm SHA256).Hash.ToUpperInvariant()
            if (-not $entry.Matches.ContainsKey($origHash)) {
                $errors.Add("$($entry.Label): Original backup hash $origHash is not in keil-manifest.json (UV4 $uv4Version).")
                continue
            }
            $matched = $entry.Matches[$origHash]
        } else {
            if (Test-Path -LiteralPath $backupPath) {
                $errors.Add("$($entry.Label): Unexpected backup present at '$backupPath'.")
                continue
            }
            $origHash = (Get-FileHash -LiteralPath $targetPath -Algorithm SHA256).Hash.ToUpperInvariant()
            if (-not $entry.Matches.ContainsKey($origHash)) {
                $errors.Add("$($entry.Label): Unverified Keil binary for UV4 $uv4Version (SHA256=$origHash; supported MDK: $($verifiedClangdVersions -join ', ')).")
                continue
            }
            $matched = $entry.Matches[$origHash]
        }

        $targets += [ordered]@{
            Label      = $entry.Label
            Target     = $targetPath
            Backup     = $backupPath
            Hash       = $origHash
            Active     = $active
            Version    = $matched.Version
            AbiProfile = $matched.AbiProfile
        }
    }

    if ($errors.Count -gt 0) {
        $clangd.SkipReason = ($errors -join ' ')
        $clangd.RestoreReason = $clangd.SkipReason
    } elseif ($targets.Count -eq 0) {
        $clangd.SkipReason = "No UVAC.dll or UvClang.dll found under '$Root'."
        $clangd.RestoreReason = $clangd.SkipReason
    } else {
        $clangd.Targets = $targets
        $clangd.Eligible = $true
        $clangd.Active = (@($targets | Where-Object { $_.Active }).Count -gt 0)
        $clangd.CanRestore = $clangd.Active
        $clangd.AbiProfile = $targets[0].AbiProfile
        $clangd.MatchedVer = $targets[0].Version
    }

    return [ordered]@{
        Root          = $Root
        Uv4Version    = $uv4Version
        PackInstaller = $pi
        Clangd        = $clangd
    }
}

function Find-DotNet10DesktopRuntime {
    $sharedDir = Join-Path $env:ProgramFiles 'dotnet\shared\Microsoft.WindowsDesktop.App'
    if (Test-Path -LiteralPath $sharedDir) {
        $vers = Get-ChildItem -LiteralPath $sharedDir -Directory -Filter '10.*' -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending
        if ($vers -and $vers.Count -gt 0) {
            return $vers[0].Name
        }
    }
    $dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($dotnet) {
        $lines = & $dotnet.Source --list-runtimes 2>$null
        foreach ($line in $lines) {
            if ($line -match '^Microsoft\.WindowsDesktop\.App\s+(10\.\S+)') {
                return $Matches[1]
            }
        }
    }
    return $null
}

function Find-ClangdExecutable {
    $iniPath = Join-Path $fastKeilDataDir 'clangd-bridge.ini'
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
        (Join-Path $fastKeilDataDir 'clangd\clangd.exe'),
        (Join-Path $fastKeilDataDir 'clangd\bin\clangd.exe'),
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

function Format-ComponentSummary($Info) {
    $piState = if ($Info.PackInstaller.Active) {
        "ENABLED (orig $($Info.PackInstaller.OriginalVer))"
    } elseif ($Info.PackInstaller.Eligible) {
        "Supported (orig $($Info.PackInstaller.OriginalVer))"
    } else {
        "Skipped ($($Info.PackInstaller.SkipReason))"
    }

    $clState = if ($Info.Clangd.Active) {
        "ENABLED (abi=$($Info.Clangd.AbiProfile), $($Info.Clangd.Targets.Count) DLLs)"
    } elseif ($Info.Clangd.Eligible) {
        "Supported (abi=$($Info.Clangd.AbiProfile), $($Info.Clangd.Targets.Count) DLLs)"
    } else {
        "Skipped ($($Info.Clangd.SkipReason))"
    }

    return "  PackInstaller : $piState`r`n  ClangdBridge  : $clState"
}

function Build-PackInstallerArtifact {
    if ($isReleaseLayout) {
        if (-not (Test-Path -LiteralPath $localFastKeilExe)) {
            throw "Packaged FastKeil.exe not found next to script: $localFastKeilExe"
        }
        return $localFastKeilExe
    }

    $outDir = Join-Path $repoRoot 'artifacts'
    $exePath = Join-Path $outDir 'FastKeil.exe'
    if (-not $SkipBuild) {
        Write-Output "Building FastKeil.exe (win-x64 Release)..."
        & dotnet publish $repoFastKeilProj -c Release -r win-x64 --self-contained false -p:PublishSingleFile=true -p:EnableSingleFileAnalyzer=false -o $outDir
        if ($LASTEXITCODE -ne 0) { throw 'FastKeil.exe build failed.' }
    }
    if (-not (Test-Path -LiteralPath $exePath)) {
        throw "Built FastKeil.exe not found: $exePath"
    }
    if ((Get-Item -LiteralPath $exePath).VersionInfo.ProductName -ne 'FastKeil') {
        throw 'Built FastKeil.exe ProductName mismatch.'
    }
    return $exePath
}

function Build-ClangdArtifact {
    if ($isReleaseLayout) {
        if (-not (Test-Path -LiteralPath $localClangdDll)) {
            throw "Packaged FastKeil.ClangdBridge.dll not found next to script: $localClangdDll"
        }
        return $localClangdDll
    }

    $buildDir = Join-Path $nativeSrcDir 'build'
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

        Write-Output "Building FastKeil.ClangdBridge.dll (Win32 x86 Release)..."
        $cmdLine = "call `"$vcvars`" amd64_x86 >nul && `"$cmake`" -S `"$nativeSrcDir`" -B `"$buildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=Release && `"$cmake`" --build `"$buildDir`" --config Release"
        cmd /c $cmdLine
        if ($LASTEXITCODE -ne 0) { throw 'Native x86 build failed.' }
    }

    if (-not (Test-Path -LiteralPath $builtDll)) {
        $fallback = Join-Path $repoRoot 'artifacts\FastKeil.ClangdBridge.dll'
        if ($SkipBuild -and (Test-Path -LiteralPath $fallback)) {
            $builtDll = $fallback
        } else {
            throw "Built DLL not found: $builtDll"
        }
    }
    if ((Get-Item -LiteralPath $builtDll).VersionInfo.ProductName -ne 'FastKeil') {
        throw 'Built DLL ProductName mismatch.'
    }

    $artifactsDir = Join-Path $repoRoot 'artifacts'
    New-Item -ItemType Directory -Force -Path $artifactsDir | Out-Null
    Copy-Item -LiteralPath $builtDll -Destination (Join-Path $artifactsDir 'FastKeil.ClangdBridge.dll') -Force
    return $builtDll
}

# ---------------------------------------------------------------------------
# 1. Discover & inspect Keil installations
# ---------------------------------------------------------------------------
$canPrompt = (-not $NonInteractive) -and [Environment]::UserInteractive -and (-not [Console]::IsInputRedirected)
$roots = Discover-KeilRoots $KeilRoot

if ($Mode -eq 'Status') {
    if ($roots.Count -eq 0) {
        Write-Output "No Keil MDK installation auto-detected. Pass -KeilRoot 'D:\Keil_v5' to inspect a custom path."
    } else {
        $inspected = @($roots | ForEach-Object { Inspect-KeilRoot $_ })
        Write-Output "Detected Keil MDK installations ($($inspected.Count)):"
        for ($i = 0; $i -lt $inspected.Count; $i++) {
            $info = $inspected[$i]
            Write-Output ""
            Write-Output "[$($i + 1)] $($info.Root) (UV4 $($info.Uv4Version))"
            Write-Output (Format-ComponentSummary $info)
        }
    }
    Write-Output ""
    Write-Output "Runtime environment:"
    $rt10 = Find-DotNet10DesktopRuntime
    Write-Output ("  .NET 10 Desktop Runtime (x64) : " + $(if ($rt10) { "Found ($rt10)" } else { "NOT FOUND (required for Pack Installer)" }))
    $clExe = Find-ClangdExecutable
    Write-Output ("  clangd.exe                    : " + $(if ($clExe) { "Found ($clExe)" } else { "NOT FOUND (required for Clangd Bridge)" }))
    return
}

if ($roots.Count -eq 0) {
    if ($canPrompt) {
        Write-Warning "No Keil MDK installation was auto-detected."
        $manualRoot = Prompt-ManualKeilRoot
        if (-not $manualRoot) {
            Write-Output "Cancelled."
            return
        }
        $roots = @($manualRoot)
        $inspected = @($roots | ForEach-Object { Inspect-KeilRoot $_ })
        $selected = $inspected
    } else {
        throw "No Keil MDK installation found. Pass -KeilRoot (e.g. -KeilRoot 'C:\Keil_v5')."
    }
} else {
    $inspected = @($roots | ForEach-Object { Inspect-KeilRoot $_ })

    # Select target Keil installation(s)
    $selected = @()
    if ($All -or -not [string]::IsNullOrWhiteSpace($KeilRoot)) {
        $selected = $inspected
    } elseif ($canPrompt) {
        $header = if ($inspected.Count -eq 1) { "Detected Keil MDK installation:" } else { "Multiple Keil MDK installations detected:" }
        Write-Output $header
        for ($i = 0; $i -lt $inspected.Count; $i++) {
            $info = $inspected[$i]
            Write-Output ""
            Write-Output "[$($i + 1)] $($info.Root) (UV4 $($info.Uv4Version))"
            Write-Output (Format-ComponentSummary $info)
        }
        Write-Output ""
        if ($inspected.Count -gt 1) {
            Write-Output "[A] All detected installations"
        }
        Write-Output "[M] Enter a custom Keil installation path manually"
        Write-Output "[Q] Quit"
        Write-Output ""

        $promptLabel = if ($inspected.Count -gt 1) {
            "Select [1-$($inspected.Count), A=All, M=Manual path, Q=Quit] (default: 1)"
        } else {
            "Select [1, M=Manual path, Q=Quit] (default: 1)"
        }

        while ($selected.Count -eq 0) {
            $rawChoice = Read-Host $promptLabel
            if ($null -eq $rawChoice) {
                Write-Output "Cancelled."
                return
            }
            $choice = $rawChoice.Trim()
            if ($choice -ieq 'Q') {
                Write-Output "Cancelled."
                return
            } elseif ($inspected.Count -gt 1 -and $choice -ieq 'A') {
                $selected = $inspected
            } elseif ($choice -ieq 'M') {
                $manualRoot = Prompt-ManualKeilRoot
                if (-not $manualRoot) {
                    Write-Output "Cancelled."
                    return
                }
                $selected = @(Inspect-KeilRoot $manualRoot)
            } elseif ([string]::IsNullOrEmpty($choice)) {
                $selected = @($inspected[0])
            } elseif ($choice -match '^\d+$' -and [int]$choice -ge 1 -and [int]$choice -le $inspected.Count) {
                $selected = @($inspected[[int]$choice - 1])
            } elseif ($choice.Contains(':') -or $choice.Contains('\') -or $choice.Contains('/')) {
                $directRoot = Resolve-KeilRootInput $choice
                if ($directRoot) {
                    $selected = @(Inspect-KeilRoot $directRoot)
                } else {
                    Write-Warning "Keil UV4\UV4.exe not found under '$choice'. Try again or enter M / Q."
                }
            } else {
                Write-Warning "Invalid selection: '$choice'. Try again."
            }
        }
    } else {
        $selected = @($inspected[0])
        if ($inspected.Count -gt 1) {
            Write-Output "Multiple Keil installations detected; targeting primary: $($selected[0].Root) (use -KeilRoot or -All to target others)."
        }
    }
}

$wantPi = ($Component -eq 'All' -or $Component -eq 'PackInstaller')
$wantCl = ($Component -eq 'All' -or $Component -eq 'Clangd')

# ---------------------------------------------------------------------------
# 2. Restore mode
# ---------------------------------------------------------------------------
if ($Mode -eq 'Restore') {
    $needClosePi = $false
    $needCloseUv4 = $false
    foreach ($info in $selected) {
        if ($wantPi -and $info.PackInstaller.Active) { $needClosePi = $true }
        if ($wantCl -and $info.Clangd.Active) { $needCloseUv4 = $true }
    }
    if ($needClosePi -and (Get-Process -Name PackInstaller, PackInstaller.Original -ErrorAction SilentlyContinue)) {
        throw 'Close Pack Installer first.'
    }
    if ($needCloseUv4 -and (Get-Process -Name UV4 -ErrorAction SilentlyContinue)) {
        throw 'Close Keil uVision (UV4.exe) first.'
    }

    foreach ($info in $selected) {
        Write-Output ""
        Write-Output "=== $($info.Root) (UV4 $($info.Uv4Version)) ==="

        if ($wantPi) {
            $pi = $info.PackInstaller
            if (-not $pi.Active) {
                Write-Output "  [PackInstaller] Already original (no changes needed)."
            } elseif (-not $pi.CanRestore) {
                throw "PackInstaller restore blocked for '$($info.Root)': $($pi.RestoreReason)"
            } else {
                [IO.File]::Replace($pi.Backup, $pi.Target, [NullString]::Value)
                $restoredHash = (Get-FileHash -LiteralPath $pi.Target -Algorithm SHA256).Hash.ToUpperInvariant()
                if ($restoredHash -ne $pi.OriginalHash) {
                    throw "PackInstaller restore hash verification failed for '$($info.Root)'."
                }
                Remove-BackupHashRecord $pi.Backup
                Write-Output "  [PackInstaller] Original restored and verified (PackInstaller $($pi.OriginalVer))."
            }
        }

        if ($wantCl) {
            $cl = $info.Clangd
            if (-not $cl.Active) {
                if ($cl.RestoreReason) {
                    Write-Output "  [ClangdBridge]  Skipped ($($cl.RestoreReason))"
                } else {
                    Write-Output "  [ClangdBridge]  Already original (no changes needed)."
                }
            } else {
                foreach ($t in $cl.Targets) {
                    if ($t.Active) {
                        [IO.File]::Replace($t.Backup, $t.Target, [NullString]::Value)
                    }
                    $restoredHash = (Get-FileHash -LiteralPath $t.Target -Algorithm SHA256).Hash.ToUpperInvariant()
                    if ($restoredHash -ne $t.Hash) {
                        throw "$($t.Label): Restore hash verification failed."
                    }
                    Write-Output "  [ClangdBridge]  $($t.Label): Original restored and verified (MDK $($t.Version))."
                }
            }
        }
    }
    return
}

# ---------------------------------------------------------------------------
# 3. Enable mode: validate eligibility, check processes, build if needed
# ---------------------------------------------------------------------------
$anyPiEligible = $false
$anyClEligible = $false
foreach ($info in $selected) {
    if ($wantPi -and $info.PackInstaller.Eligible) { $anyPiEligible = $true }
    if ($wantCl -and $info.Clangd.Eligible) { $anyClEligible = $true }
}

if ($Component -eq 'PackInstaller' -and -not $anyPiEligible) {
    $reasons = ($selected | ForEach-Object { "$($_.Root): $($_.PackInstaller.SkipReason)" }) -join '; '
    throw "PackInstaller cannot be enabled: $reasons"
}
if ($Component -eq 'Clangd' -and -not $anyClEligible) {
    $reasons = ($selected | ForEach-Object { "$($_.Root): $($_.Clangd.SkipReason)" }) -join '; '
    throw "ClangdBridge cannot be enabled: $reasons"
}
if (-not $anyPiEligible -and -not $anyClEligible) {
    $reasons = ($selected | ForEach-Object {
        "$($_.Root) (UV4 $($_.Uv4Version)): PackInstaller=[$($_.PackInstaller.SkipReason)] Clangd=[$($_.Clangd.SkipReason)]"
    }) -join "`r`n"
    throw "No compatible FastKeil components can be enabled:`r`n$reasons"
}

if ($anyPiEligible -and (Get-Process -Name PackInstaller, PackInstaller.Original -ErrorAction SilentlyContinue)) {
    throw 'Close Pack Installer first.'
}
if ($anyClEligible -and (Get-Process -Name UV4 -ErrorAction SilentlyContinue)) {
    throw 'Close Keil uVision (UV4.exe) first.'
}

$fastKeilExe = if ($anyPiEligible) { Build-PackInstallerArtifact } else { $null }
$clangdDll = if ($anyClEligible) { Build-ClangdArtifact } else { $null }

$enabledPiCount = 0
$enabledClCount = 0

foreach ($info in $selected) {
    Write-Output ""
    Write-Output "=== $($info.Root) (UV4 $($info.Uv4Version)) ==="

    if ($wantPi) {
        $pi = $info.PackInstaller
        if (-not $pi.Eligible) {
            Write-Warning "  [PackInstaller] Skipped: $($pi.SkipReason)"
        } else {
            $stage = Join-Path (Split-Path $pi.Target) ("FastKeil-" + [guid]::NewGuid() + ".exe")
            try {
                Copy-Item -LiteralPath $fastKeilExe -Destination $stage
                if ((Get-Item -LiteralPath $stage).VersionInfo.ProductName -ne 'FastKeil') {
                    throw 'Staged FastKeil.exe ProductName mismatch.'
                }
                if ($pi.Active) {
                    [IO.File]::Replace($stage, $pi.Target, [NullString]::Value)
                } else {
                    [IO.File]::Replace($stage, $pi.Target, $pi.Backup)
                }
                Record-BackupHash -BackupPath $pi.Backup -Sha256 $pi.OriginalHash -FileVersion $pi.OriginalVer -Uv4Version $info.Uv4Version
                Write-Output "  [PackInstaller] FastKeil enabled (orig PackInstaller $($pi.OriginalVer), check=$($pi.VerifiedKind))."
                $enabledPiCount++
            } finally {
                if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Force }
            }
        }
    }

    if ($wantCl) {
        $cl = $info.Clangd
        if (-not $cl.Eligible) {
            Write-Warning "  [ClangdBridge]  Skipped: $($cl.SkipReason)"
        } else {
            foreach ($t in $cl.Targets) {
                $stage = Join-Path (Split-Path $t.Target) ("FastKeilBridge-" + [guid]::NewGuid() + ".dll")
                try {
                    Copy-Item -LiteralPath $clangdDll -Destination $stage
                    if ($t.Active) {
                        [IO.File]::Replace($stage, $t.Target, [NullString]::Value)
                    } else {
                        [IO.File]::Replace($stage, $t.Target, $t.Backup)
                    }
                    Write-Output "  [ClangdBridge]  $($t.Label): Enabled (MDK $($t.Version), abi=$($t.AbiProfile))."
                } finally {
                    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Force }
                }
            }
            $enabledClCount++
        }
    }
}

Write-Output ""
if ($enabledPiCount -gt 0) {
    $rt10 = Find-DotNet10DesktopRuntime
    if ($rt10) {
        Write-Output "Detected .NET 10 Desktop Runtime (x64): $rt10"
    } else {
        Write-Warning ".NET 10 Desktop Runtime (x64) was NOT detected. FastKeil Pack Installer requires it: https://dotnet.microsoft.com/download/dotnet/10.0"
    }
}

if ($enabledClCount -gt 0) {
    $detectedClangd = Find-ClangdExecutable
    if ($detectedClangd) {
        Write-Output "Detected clangd: $detectedClangd"
    } else {
        Write-Warning "clangd.exe not found yet. Download clangd (https://github.com/clangd/clangd/releases) and extract it to '$env:LOCALAPPDATA\FastKeil\clangd\' (so bin\clangd.exe exists), or install LLVM and add clangd.exe to PATH."
    }
}
