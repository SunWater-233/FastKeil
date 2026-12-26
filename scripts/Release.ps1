param(
    [string]$Version = '',
    [string]$OutDir = '',
    [switch]$SkipBuild,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'

$scriptsDir = $PSScriptRoot
$repoRoot = Split-Path -Path $scriptsDir -Parent
$fastKeilProj = Join-Path $repoRoot 'src\FastKeil\FastKeil.csproj'
$fastKeilTestsProj = Join-Path $repoRoot 'tests\FastKeil.Tests'
$nativeSrcDir = Join-Path $repoRoot 'native\FastKeil.ClangdBridge'
$nativeBuildDir = Join-Path $nativeSrcDir 'build'
$manifestPath = Join-Path $nativeSrcDir 'keil-manifest.json'
$versionRcPath = Join-Path $nativeSrcDir 'src\version.rc'
$installScript = Join-Path $scriptsDir 'InstallFastKeil.ps1'
$installCmd = Join-Path $scriptsDir 'Install.cmd'
$restoreCmd = Join-Path $scriptsDir 'Restore.cmd'
$licensePath = Join-Path $repoRoot 'LICENSE'

foreach ($req in @($fastKeilProj, $manifestPath, $versionRcPath, $installScript, $installCmd, $restoreCmd, $licensePath)) {
    if (-not (Test-Path -LiteralPath $req)) {
        throw "Required file not found: $req"
    }
}

if ([string]::IsNullOrWhiteSpace($Version)) {
    $rcText = Get-Content -LiteralPath $versionRcPath -Raw
    if ($rcText -match 'VALUE\s+"ProductVersion"\s*,\s*"([0-9]+\.[0-9]+\.[0-9]+)(?:\.[0-9]+)?"') {
        $Version = $Matches[1]
    } else {
        $Version = '0.1.0'
    }
}
$Version = $Version.TrimStart('v', 'V')

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $repoRoot 'artifacts\release'
}

$artifactsDir = Join-Path $repoRoot 'artifacts'
New-Item -ItemType Directory -Force -Path $artifactsDir | Out-Null

# ---------------------------------------------------------------------------
# 1. Build & test FastKeil Pack Installer (win-x64)
# ---------------------------------------------------------------------------
$builtExe = Join-Path $artifactsDir 'FastKeil.exe'
if (-not $SkipBuild) {
    $dotnet = (Get-Command dotnet -ErrorAction SilentlyContinue).Source
    if (-not $dotnet) { throw 'dotnet SDK not found on PATH.' }

    Write-Output "Building FastKeil.exe (win-x64 Release)..."
    & $dotnet publish $fastKeilProj -c Release -r win-x64 --self-contained false `
        -p:PublishSingleFile=true -p:EnableSingleFileAnalyzer=false -o $artifactsDir
    if ($LASTEXITCODE -ne 0) { throw 'FastKeil.exe publish failed.' }
}

if (-not $SkipTests) {
    $dotnet = (Get-Command dotnet -ErrorAction SilentlyContinue).Source
    if (-not $dotnet) { throw 'dotnet SDK not found on PATH.' }

    Write-Output "Running FastKeil.Tests..."
    & $dotnet run --project $fastKeilTestsProj -c Release
    if ($LASTEXITCODE -ne 0) { throw 'FastKeil.Tests failed. Aborting release packaging.' }
}

# ---------------------------------------------------------------------------
# 2. Build & test FastKeil.ClangdBridge (Win32 x86)
# ---------------------------------------------------------------------------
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
    $cmdLine = "call `"$vcvars`" amd64_x86 >nul && `"$cmake`" -S `"$nativeSrcDir`" -B `"$nativeBuildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=Release && `"$cmake`" --build `"$nativeBuildDir`" --config Release"
    cmd /c $cmdLine
    if ($LASTEXITCODE -ne 0) { throw 'Native x86 build failed.' }
}

if (-not $SkipTests) {
    $ctest = (Get-Command ctest -ErrorAction SilentlyContinue).Source
    if (-not $ctest) { throw 'ctest not found on PATH.' }
    Write-Output "Running native CTest suite..."
    & $ctest --test-dir $nativeBuildDir --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Native tests failed. Aborting release packaging.' }
}

$builtDll = Join-Path $nativeBuildDir 'FastKeil.ClangdBridge.dll'
if (-not (Test-Path -LiteralPath $builtDll)) {
    throw "Built DLL not found: $builtDll"
}
if (-not (Test-Path -LiteralPath $builtExe)) {
    throw "Built EXE not found: $builtExe"
}

function Assert-PeArtifact([string]$Path, [uint16]$ExpectedMachine, [string]$ExpectedProduct) {
    $vi = (Get-Item -LiteralPath $Path).VersionInfo
    if ($vi.ProductName -ne $ExpectedProduct) {
        throw "ProductName mismatch for '$Path': got '$($vi.ProductName)', expected '$ExpectedProduct'."
    }
    $bytes = [IO.File]::ReadAllBytes($Path)
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
    $machine = [BitConverter]::ToUInt16($bytes, $peOffset + 4)
    if ($machine -ne $ExpectedMachine) {
        throw ("PE machine mismatch for '{0}': got 0x{1:X4}, expected 0x{2:X4}." -f $Path, $machine, $ExpectedMachine)
    }
}

Assert-PeArtifact -Path $builtExe -ExpectedMachine 0x8664 -ExpectedProduct 'FastKeil'
Assert-PeArtifact -Path $builtDll -ExpectedMachine 0x014C -ExpectedProduct 'FastKeil'

Copy-Item -LiteralPath $builtDll -Destination (Join-Path $artifactsDir 'FastKeil.ClangdBridge.dll') -Force

# ---------------------------------------------------------------------------
# 3. Stage unified release archive (without clangd.exe)
# ---------------------------------------------------------------------------
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$supportedClangdVersions = ($manifest.versions | ForEach-Object { "- Keil MDK $($_.version) (abi: $($_.abiProfile))" }) -join "`r`n"

$packageName = "FastKeil-v$Version-win"
$stageRoot = Join-Path $OutDir $packageName
$zipPath = Join-Path $OutDir "$packageName.zip"
$checksumPath = Join-Path $OutDir "$packageName.sha256.txt"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
if (Test-Path -LiteralPath $stageRoot) {
    Remove-Item -LiteralPath $stageRoot -Recurse -Force
}
if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -LiteralPath $zipPath -Force
}
New-Item -ItemType Directory -Force -Path $stageRoot | Out-Null

Copy-Item -LiteralPath $builtExe -Destination (Join-Path $stageRoot 'FastKeil.exe') -Force
Copy-Item -LiteralPath $builtDll -Destination (Join-Path $stageRoot 'FastKeil.ClangdBridge.dll') -Force
Copy-Item -LiteralPath $manifestPath -Destination (Join-Path $stageRoot 'keil-manifest.json') -Force
Copy-Item -LiteralPath (Join-Path $nativeSrcDir 'snippets.json') -Destination $stageRoot
Copy-Item -LiteralPath $installScript -Destination (Join-Path $stageRoot 'InstallFastKeil.ps1') -Force
Copy-Item -LiteralPath $installCmd -Destination (Join-Path $stageRoot 'Install.cmd') -Force
Copy-Item -LiteralPath $restoreCmd -Destination (Join-Path $stageRoot 'Restore.cmd') -Force
Copy-Item -LiteralPath $licensePath -Destination (Join-Path $stageRoot 'LICENSE') -Force

$readmeContent = @"
FastKeil v$Version (Pack Installer + Clangd Bridge)
===================================================

本发布包集成两个组件（不含 clangd.exe）：
1. FastKeil.exe             - 替代 Keil UV4\PackInstaller.exe（更快的 Pack 管理器）
2. FastKeil.ClangdBridge.dll - 替代 Keil UVAC.dll / UvClang.dll（Clangd 补全与动态语法检查）

环境要求
--------
- 使用 Pack Installer 替换：目标机需安装 .NET 10 Desktop Runtime (x64)
  https://dotnet.microsoft.com/download/dotnet/10.0
- 使用 Clangd Bridge 替换：需自行准备 clangd.exe（任选其一）
  1. 推荐：从 https://github.com/clangd/clangd/releases 下载 Windows 压缩包，
     解压到 %LOCALAPPDATA%\FastKeil\clangd\（保留 bin\clangd.exe 与 lib\ 目录）。
  2. 或安装 LLVM / MSYS2 / Visual Studio LLVM 组件，或将 clangd.exe 加入系统 PATH。
  3. 或在 %LOCALAPPDATA%\FastKeil\clangd-bridge.ini 中配置 clangd_path=...

Keil MDK 版本兼容说明（安装脚本自动识别并按组件处理）
-----------------------------------------------------
1. Pack Installer (FastKeil.exe)：
   - 适用于包含 ARM\cmsis-toolbox\bin\cpackget.exe 的 Keil MDK（如 MDK 5.38+ / 5.43.x）。
   - 若本机 Keil 为较旧版本（如 MDK 5.33，无 cpackget.exe），安装脚本会自动跳过
     Pack Installer，只安装兼容组件，不会覆盖破坏原版。
2. Clangd Bridge (UVAC.dll / UvClang.dll)：
   - 因涉及 UV4.exe 内部 ABI，仅对已验证版本启用替换；其他版本会自动跳过并提示：
$supportedClangdVersions

快速安装
--------
1. 完全关闭所有 Keil uVision (UV4.exe) 与 Pack Installer 窗口。
2. 双击 Install.cmd：
   - 自动扫描本机所有 Keil MDK 安装，并支持按 [M] 手动输入（或直接拖入）自定义 Keil 安装目录。
   - 若检测到多个 Keil 版本，可选择指定版本、按 [A] 全部安装或按 [M] 手动指定其他路径。
   - 自动校验并备份原版文件（PackInstaller.Original.exe / UVAC.Original.dll / UvClang.Original.dll）。
   - 自动按当前 Keil 版本只安装兼容组件。
   - 若 Keil 安装在受保护目录（如 C:\Program Files），请右键以管理员身份运行。

高级命令行用法（PowerShell）
----------------------------
- 查看本机所有 Keil 版本、支持情况与安装状态（只读，不修改任何文件）：
  .\InstallFastKeil.ps1 -Mode Status
- 仅安装 Pack Installer 或仅安装 Clangd Bridge：
  .\InstallFastKeil.ps1 -Component PackInstaller
  .\InstallFastKeil.ps1 -Component Clangd
- 指定自定义 Keil 目录，或对全部检测到的 Keil 安装生效：
  .\InstallFastKeil.ps1 -KeilRoot "D:\Keil_v5"
  .\InstallFastKeil.ps1 -All

恢复原版 Keil（升级或修复 MDK 前请先恢复）
------------------------------------------
1. 关闭所有 Keil uVision (UV4.exe) 与 Pack Installer 窗口。
2. 双击 Restore.cmd，或在 PowerShell 中运行：
   .\InstallFastKeil.ps1 -Mode Restore
   （也可加 -Component PackInstaller / -Component Clangd / -KeilRoot / -All）

提示与排障
----------
- 临时启动原版 Pack Installer：在 FastKeil 界面点“打开原版”或按住 Shift 启动。
- 打开 Keil 后请确认 Edit -> Configuration -> Text Completion 已启用代码补全与动态语法检查。
- Clangd 日志：%LOCALAPPDATA%\FastKeil\clangd-bridge.log
- Clangd 配置：%LOCALAPPDATA%\FastKeil\clangd-bridge.ini
- 代码片段：首次启用时自动创建 %LOCALAPPDATA%\FastKeil\snippets.json，已有配置会保留。所有模板都可以在该文件中修改或删除。安装包附带完整默认配置，方便按需复制。保存后在 C/C++ 代码行末输入前缀，从补全列表选中后按 Tab 展开。
"@

[IO.File]::WriteAllText((Join-Path $stageRoot 'README.txt'), $readmeContent, [Text.UTF8Encoding]::new($false))

Compress-Archive -Path $stageRoot -DestinationPath $zipPath -CompressionLevel Optimal

$zipHash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
$exeHash = (Get-FileHash -LiteralPath $builtExe -Algorithm SHA256).Hash.ToLowerInvariant()
$dllHash = (Get-FileHash -LiteralPath $builtDll -Algorithm SHA256).Hash.ToLowerInvariant()
$checksumLines = @(
    "$zipHash  $packageName.zip"
    "$exeHash  FastKeil.exe"
    "$dllHash  FastKeil.ClangdBridge.dll"
)
[IO.File]::WriteAllLines($checksumPath, $checksumLines, [Text.UTF8Encoding]::new($false))

$zipSizeKB = [Math]::Round((Get-Item -LiteralPath $zipPath).Length / 1KB, 1)
Write-Output ""
Write-Output "Unified release packaged successfully:"
Write-Output "  Archive   : $zipPath ($zipSizeKB KB)"
Write-Output "  SHA-256   : $zipHash"
Write-Output "  Checksums : $checksumPath"
Write-Output "  Staged    : $stageRoot"
