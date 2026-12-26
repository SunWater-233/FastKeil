param(
    [string]$Version = '',
    [string]$OutDir = '',
    [switch]$SkipBuild,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'

$scriptsDir = $PSScriptRoot
$repoRoot = Split-Path -Path $scriptsDir -Parent
$srcDir = Join-Path $repoRoot 'native\FastKeil.ClangdBridge'
$buildDir = Join-Path $srcDir 'build'
$manifestPath = Join-Path $srcDir 'keil-manifest.json'
$versionRcPath = Join-Path $srcDir 'src\version.rc'
$switchScript = Join-Path $scriptsDir 'SwitchClangd.ps1'
$installCmd = Join-Path $scriptsDir 'InstallClangd.cmd'
$restoreCmd = Join-Path $scriptsDir 'RestoreClangd.cmd'
$licensePath = Join-Path $repoRoot 'LICENSE'

foreach ($req in @($manifestPath, $versionRcPath, $switchScript, $installCmd, $restoreCmd, $licensePath)) {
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

    Write-Output "Building FastKeil.ClangdBridge (Win32 Release)..."
    $cmdLine = "call `"$vcvars`" amd64_x86 >nul && `"$cmake`" -S `"$srcDir`" -B `"$buildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=Release && `"$cmake`" --build `"$buildDir`" --config Release"
    cmd /c $cmdLine
    if ($LASTEXITCODE -ne 0) { throw 'Native x86 build failed.' }
}

if (-not $SkipTests) {
    $ctest = (Get-Command ctest -ErrorAction SilentlyContinue).Source
    if (-not $ctest) { throw 'ctest not found on PATH.' }
    Write-Output "Running native test suite..."
    & $ctest --test-dir $buildDir --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Native tests failed. Aborting release packaging.' }
}

$builtDll = Join-Path $buildDir 'FastKeil.ClangdBridge.dll'
if (-not (Test-Path -LiteralPath $builtDll)) {
    throw "Built DLL not found: $builtDll"
}

$dllInfo = (Get-Item -LiteralPath $builtDll).VersionInfo
if ($dllInfo.ProductName -ne 'FastKeil') {
    throw "Built DLL ProductName mismatch: '$($dllInfo.ProductName)'"
}

# Verify PE machine type is x86 (IMAGE_FILE_MACHINE_I386 = 0x014C)
$dllBytes = [IO.File]::ReadAllBytes($builtDll)
$peOffset = [BitConverter]::ToInt32($dllBytes, 0x3C)
$machine = [BitConverter]::ToUInt16($dllBytes, $peOffset + 4)
if ($machine -ne 0x014C) {
    throw ("Expected x86 (0x014C) DLL, got 0x{0:X4}." -f $machine)
}

# Sync latest DLL to artifacts/ for convenience
$artifactsDir = Join-Path $repoRoot 'artifacts'
New-Item -ItemType Directory -Force -Path $artifactsDir | Out-Null
Copy-Item -LiteralPath $builtDll -Destination (Join-Path $artifactsDir 'FastKeil.ClangdBridge.dll') -Force

# Read supported Keil versions from manifest for README
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$supportedVersions = ($manifest.versions | ForEach-Object { "- Keil MDK $($_.version) (abi: $($_.abiProfile))" }) -join "`r`n"

$packageName = "FastKeil-ClangdBridge-v$Version-win32"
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

Copy-Item -LiteralPath $builtDll -Destination (Join-Path $stageRoot 'FastKeil.ClangdBridge.dll') -Force
Copy-Item -LiteralPath $manifestPath -Destination (Join-Path $stageRoot 'keil-manifest.json') -Force
Copy-Item -LiteralPath (Join-Path $srcDir 'snippets.json') -Destination $stageRoot
Copy-Item -LiteralPath $switchScript -Destination (Join-Path $stageRoot 'SwitchClangd.ps1') -Force
Copy-Item -LiteralPath $installCmd -Destination (Join-Path $stageRoot 'InstallClangd.cmd') -Force
Copy-Item -LiteralPath $restoreCmd -Destination (Join-Path $stageRoot 'RestoreClangd.cmd') -Force
Copy-Item -LiteralPath $licensePath -Destination (Join-Path $stageRoot 'LICENSE') -Force

$readmeContent = @"
FastKeil Clangd Bridge v$Version (Win32)
========================================

本发布包不包含 clangd.exe，请先自行准备 clangd（任意一种方式即可）：
1. 推荐：从 https://github.com/clangd/clangd/releases 下载 Windows 版 clangd 压缩包，
   解压到 %LOCALAPPDATA%\FastKeil\clangd\（确保包含 bin\clangd.exe 及 lib\ 目录）。
2. 或安装 LLVM / MSYS2 / Visual Studio LLVM 组件，或将 clangd.exe 加入系统 PATH。
3. 或在 %LOCALAPPDATA%\FastKeil\clangd-bridge.ini 中手动指定：
   clangd_path=你的\clangd.exe\完整路径

当前已验证支持的 Keil MDK 版本
------------------------------
$supportedVersions

安装步骤
--------
1. 完全关闭所有 Keil uVision (UV4.exe) 窗口。
2. 双击 InstallClangd.cmd 完成自动校验、备份原版 DLL 并部署。
   - 若 Keil 安装在非默认路径，请在 PowerShell 中运行：
     .\SwitchClangd.ps1 -KeilRoot "D:\Keil_v5"
   - 若 Keil 安装在受保护目录（如 C:\Program Files），请以管理员身份运行。
3. 打开 Keil，确认 Edit -> Configuration -> Text Completion 已启用代码补全与动态语法检查。
4. 运行日志位于：%LOCALAPPDATA%\FastKeil\clangd-bridge.log

恢复原版 Keil（升级或修复 MDK 前请先恢复）
------------------------------------------
1. 关闭所有 Keil uVision (UV4.exe) 窗口。
2. 双击 RestoreClangd.cmd，或在 PowerShell 中运行：
   .\SwitchClangd.ps1 -Mode Restore

可选配置 (%LOCALAPPDATA%\FastKeil\clangd-bridge.ini)
----------------------------------------------------
clangd_path=
log_level=1
snippets_enabled=1
auto_retrigger_completion=1
auto_function_parens=1
extra_flags=

自定义代码片段 (%LOCALAPPDATA%\FastKeil\snippets.json)
----------------------------------------------------
首次启用时自动创建完整默认配置，已有配置会保留。请编辑上方路径中的文件。
安装包中的 snippets.json 是默认配置副本，可从中复制 if、for、while 等模板。
使用 UTF-8 编辑，每个字符串对应一行。删除模板即可停用，保存后下次补全或按 Tab 时生效。
下方是一条任务模板示例。添加时请保留需要的其他模板。
{
    "Task": {
        "prefix": "task",
        "body": [
            "void `$0(void *arg) {",
            "    run();",
            "}"
        ],
        "description": "任务函数"
    }
}
保存后在 C/C++ 代码行末输入 tas，选中 task 并按 Tab 展开，光标停在 `$0 处。
"@

[IO.File]::WriteAllText((Join-Path $stageRoot 'README.txt'), $readmeContent, [Text.UTF8Encoding]::new($false))

Compress-Archive -Path $stageRoot -DestinationPath $zipPath -CompressionLevel Optimal

$zipHash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
$dllHash = (Get-FileHash -LiteralPath $builtDll -Algorithm SHA256).Hash.ToLowerInvariant()
$checksumLines = @(
    "$zipHash  $packageName.zip"
    "$dllHash  FastKeil.ClangdBridge.dll"
)
[IO.File]::WriteAllLines($checksumPath, $checksumLines, [Text.UTF8Encoding]::new($false))

$zipSizeKB = [Math]::Round((Get-Item -LiteralPath $zipPath).Length / 1KB, 1)
Write-Output ""
Write-Output "Release packaged successfully:"
Write-Output "  Archive : $zipPath ($zipSizeKB KB)"
Write-Output "  SHA-256 : $zipHash"
Write-Output "  Checksums: $checksumPath"
Write-Output "  Staged  : $stageRoot"
