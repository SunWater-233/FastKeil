# FastKeil

面向 Windows 下 **Keil MDK / µVision** 的轻量级加速与开发体验增强套件，包含两个可单独或联合部署的无侵入替换组件（均自动备份原版文件，随时可一键还原）：

1. **Pack Installer 替换（`FastKeil.exe`）**：替代 `UV4\PackInstaller.exe`，提供高并发索引同步与下载、网络代理与镜像回退、本地 `.pack` 拖放导入、开发板示例浏览与复制，以及与 µVision 的无缝联动。
2. **Clangd Bridge（`FastKeil.ClangdBridge.dll`）**：替代 `UV4\UVAC.dll`（AC5）与 `ARM\ARMCLANG\bin\UvClang.dll`（AC6），接入 `clangd` 提供更准确快速的 C/C++ 代码补全与动态语法检查，同时通过安全转发原版索引模块保留跳转定义与 Source Browser。编辑器支持函数自动补 `()` 和[自定义 Snippet](#自定义-snippet)，可在补全列表中选中模板并按 Tab 展开。

---

## 环境要求与 Keil 版本兼容

| Keil MDK 版本 | Pack Installer (`FastKeil.exe`) | Clangd Bridge (`UVAC.dll` / `UvClang.dll`) |
| --- | --- | --- |
| **MDK 5.43.1.0** | ✅ 支持 | ✅ 支持（已验证 ABI：`v543`） |
| **MDK 5.33.0.0** | ⚠️ 自动跳过（缺少 `cpackget.exe`） | ✅ 支持（已验证 ABI：`v533`） |
| **其他 MDK 5.38+ / 5.4x** | ✅ 支持（需含 `cpackget.exe` 与正版 `PackInstaller.exe`） | ⚠️ 自动跳过（未登记 ABI，避免崩溃） |
| **更早版本（非 5.33）** | ⚠️ 自动跳过 | ⚠️ 自动跳过 |

运行时依赖（按实际启用组件准备）：
- **Pack Installer**：目标机需安装 [.NET 10 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/10.0)。
- **Clangd Bridge**：DLL 采用静态 CRT（`/MT`）编译，无需额外 VC++ 运行库，但本机需准备 **`clangd.exe`**（发布包不包含 `clangd`）：
  1. **推荐**：从 [clangd Releases](https://github.com/clangd/clangd/releases) 下载 Windows 压缩包，解压到 `%LOCALAPPDATA%\FastKeil\clangd\`（保留 `bin\clangd.exe` 与 `lib\` 目录，无需配置环境变量）。
  2. 或安装官方 LLVM、MSYS2、Visual Studio LLVM 组件，或将 `clangd.exe` 加入系统 `PATH`。
  3. 或在 `%LOCALAPPDATA%\FastKeil\clangd-bridge.ini` 中手动设置 `clangd_path=...`。

---

## 快速安装与恢复

### 1. 使用 Release 发布包安装（推荐）

1. 解压 `FastKeil-vX.Y.Z-win.zip`。
2. **完全关闭所有 Keil µVision（`UV4.exe`）与 Pack Installer 窗口**。
3. 双击 **`Install.cmd`**（若 Keil 安装在 `C:\Program Files` 等受保护目录，请右键「以管理员身份运行」）：
   - 自动扫描本机所有 Keil MDK 安装并展示各组件兼容状态；
   - 若检测到多个 Keil 版本，可选择指定编号、输入 `A` 全部安装，或输入 **`M`** 手动填写（或直接拖入）自定义 Keil 路径；
   - 自动按当前 Keil 版本只部署兼容组件，不兼容的组件会安全跳过并说明原因；
   - 首次替换会自动备份原版为 `PackInstaller.Original.exe` / `UVAC.Original.dll` / `UvClang.Original.dll`。
4. 打开 Keil µVision，确认菜单 **`Edit -> Configuration -> Text Completion`** 已勾选代码补全与动态语法检查。

### 2. 命令行用法（PowerShell）

在仓库根目录（使用 `scripts\`）或解压后的 Release 目录（直接使用当前目录）均可执行：

```powershell
# 只读查看本机所有 Keil 安装、版本兼容情况与运行时环境检测（不修改任何文件）
.\scripts\InstallFastKeil.ps1 -Mode Status

# 交互式安装全部兼容组件（支持按 [M] 手动填写 Keil 路径）
.\scripts\InstallFastKeil.ps1

# 仅安装指定组件
.\scripts\InstallFastKeil.ps1 -Component PackInstaller
.\scripts\InstallFastKeil.ps1 -Component Clangd

# 指定自定义 Keil 目录（支持传入根目录、UV4 目录或 UV4.exe 路径）
.\scripts\InstallFastKeil.ps1 -KeilRoot "D:\Keil_v5"

# 对本机检测到的全部 Keil 安装批量生效
.\scripts\InstallFastKeil.ps1 -All
```

### 3. 恢复原版 Keil

> 升级或修复 Keil MDK 前，请务必先恢复原版文件。

关闭 `UV4.exe` 与 Pack Installer 后，双击 **`Restore.cmd`**（仓库内为 `scripts\Restore.cmd`），或运行：

```powershell
.\scripts\InstallFastKeil.ps1 -Mode Restore
```

恢复脚本会自动将 `.Original.*` 还原并重新校验 SHA-256。

---

## 组件一：Pack Installer 替换（`FastKeil.exe`）

### 主要功能

- **芯片库与多维检索**：左侧按厂商、系列、型号逐级展开；重复型号自动合并并保留所有关联包；支持按型号、厂商、系列、内核或包名搜索，按前缀或尾部 `x` 匹配时请核实具体封装。
- **版本管理与并发操作**：
  - 点击箭头或双击包行展开历史版本（左右方向键可展开/收起，仅有一个匹配包时自动展开）。
  - 「下载目录」直接打开 Keil 的 `.Download`。FastKeil、原版 Pack Installer 和 cpackget 共用同一个包仓库。下载时校验归档并生成同版本的 `.pdsc`，原版已下载的包可直接复用。下载完成后还需安装才能在工程中使用。
  - 「删除缓存」仅删除所选版本的共享 `.pack`，两边都将失去该离线安装包。已安装内容、描述文件和其他版本均保留。
  - 右上角支持 2 / 4 / 6 / 8 / 12 路并发；`Ctrl`/`Shift` 多选后支持「批量下载」「批量安装」「批量更新」。
  - 「同步索引」并发拉取 `index.pidx` 与变更/缺失的 PDSC，不自动升级已安装包。
  - 安装前展示归档内实际许可协议；默认仅装主包，如需一并安装声明的依赖可在确认窗口勾选。
  - 任务记录支持单条失败项重试及右上角「重试失败项」批量重试。
- **本地包导入**：支持直接将 `.pack` 文件拖放到窗口或点击顶部「导入本地包」，自动校验路径安全、根目录 PDSC 与许可，支持不在在线索引中的自定义包。
- **网络代理与镜像源**：点击顶部「设置」可配置跟随系统代理、直连或自定义 HTTP/HTTPS/SOCKS5 代理、自定义 `index.pidx` 索引地址、URL 前缀镜像映射规则、单次下载超时以及镜像失败自动回退官方源。
- **开发板与示例工程**：切换左侧「开发板」浏览开发板及通用示例，支持「复制到…」或「复制并用 Keil 打开…」（支持 `.uvprojx` / `.uvproj` / `.uvmpw`，副本独立可编辑且不污染原 Pack）。
- **µVision 深度集成**：完整接管 µVision 启动参数与共享内存 FIFO 协议（`--install-packs`、`--install-dfps`、`--select-device`、`--query-dfps`、`--caller-hwnd`、本地 `.pack` 及单实例复用），安装完成后自动通知 µVision 刷新。如需临时启动原版，可点击「打开原版」或按住 `Shift` 启动。

### 数据与缓存路径

- 设置文件：`%LOCALAPPDATA%\FastKeil\settings.json`
- 解析缓存：`%LOCALAPPDATA%\FastKeil\catalog-v3.json`（关闭程序后可删除以强制重建）
- 共享包根目录由 Keil 的 `TOOLS.INI` 中的 `RTEPATH` 指定，通常为 `%LOCALAPPDATA%\Arm\Packs`。下载包和带版本号的描述文件存放在 `.Download`，在线索引存放在 `.Web`，已安装包位于 `厂商\包名\版本`。
- 旧版 `%LOCALAPPDATA%\FastKeil\Downloads` 不再读写。旧目录独有的包可通过「导入本地包」导入。若共享目录已有同名同版本但内容不同的文件，导入会提示冲突，避免覆盖。
- 备份记录：`%LOCALAPPDATA%\FastKeil\backups.json`

> 默认下载优先使用 HTTPS（原 HTTP 链接会尝试升级，用户主动配置的自定义索引或镜像规则除外）；下载完成后会校验归档路径安全及 PDSC 身份与版本。

---

## 组件二：Clangd Bridge（`FastKeil.ClangdBridge.dll`）

### 主要功能

- **AC5 / AC6 双编译器支持**：同一份 Win32 DLL 同时适配 `UV4\UVAC.dll`（AC5）和 `ARM\ARMCLANG\bin\UvClang.dll`（AC6），自动解析 Keil 传入的宏定义、头文件路径、预包含文件与编译参数，在 `%LOCALAPPDATA%\FastKeil\cdb\` 下按工程自动维护 `compile_commands.json`。
- **ARMCC 兼容处理**：自动生成 `%LOCALAPPDATA%\FastKeil\fastkeil_armcc_compat.h` 屏蔽/映射常见 ARMCC 关键字扩展（如 `__packed`、`__weak`、`__irq`、`__at` 等），并兼容 Keil 目录下的 `armcc_intr.h` 与 `UVCC.ini` 诊断忽略规则。
- **原版索引转发**：启动时校验并加载同目录已验证的 `UVAC.Original.dll` / `UvClang.Original.dll`，保留 Keil 原生的 Go To Definition 与 Source Browser 索引能力。
- **编辑器增强**：
  - 函数补全自动追加 `()` 并将光标移入括号内；
  - 退格或连续编辑时自动重触发补全列表；
  - C/C++ 代码片段由 JSON 配置，输入前缀后可在补全列表中选中模板并按 Tab 展开。

### 自定义 Snippet

在 Keil 的 C/C++ 编辑器中，把光标放在代码行末，输入 `for`，从补全列表中选中 `fori`，按 **Tab** 展开循环。也可以直接输入完整触发词 `fori` 再按 **Tab**。光标会停在 `i < ` 后，填入循环上限即可。

#### 默认模板

首次启用 Clangd Bridge 时，如果 **`%LOCALAPPDATA%\FastKeil\snippets.json`** 不存在，FastKeil 会创建包含以下 13 个模板的文件。所有模板都能在这个文件里修改、重命名或删除。**保存后，下次补全或按 Tab 时生效，无需重启 Keil 或重新编译。**

| 触发词 | 展开内容 |
| --- | --- |
| `if`、`ife` | `if` 条件分支、带 `else` 的完整分支 |
| `else`、`elif` | `else`、`else if` 分支 |
| `for`、`fori` | 普通 `for` 循环、使用索引 `i` 的循环 |
| `while`、`do` | `while` 循环、`do … while` 循环 |
| `switch` | 带 `case` 和 `default` 的分支 |
| `struct`、`enum` | `typedef struct`、`typedef enum` 类型定义 |
| `doxyd` | 自动填写文件名、作者和日期的文件头注释 |
| `cmix` | 带头文件保护宏和 `extern "C"` 的 C/C++ 混合编译头文件 |

#### 修改或添加模板

按 **Win + R**，输入 `%LOCALAPPDATA%\FastKeil`，打开其中的 `snippets.json`。用 UTF-8 保存。每个模板的 `body` 数组按代码逐行书写，直接用空格缩进，用 `""` 留空行。

例如，把默认 `if` 的左花括号移到下一行，再添加一个 FreeRTOS 任务模板。下面只展示这两项，编辑时请保留其他需要的模板，并用逗号分隔各项。

```json
{
    "if": {
        "prefix": "if",
        "indentSize": 4,
        "body": [
            "if ($0)",
            "{",
            "    ",
            "}"
        ],
        "description": "左花括号另起一行"
    },
    "FreeRTOS Task": {
        "prefix": ["task", "rtask"],
        "body": [
            "void $0(void *arg) {",
            "    while (1) {",
            "        vTaskDelay(1);",
            "    }",
            "}"
        ],
        "description": "创建 FreeRTOS 任务"
    }
}
```

保存后输入 `tas`，选中 `task` 并按 **Tab**，光标会停在 `void ` 后的函数名位置。输入 `rtask` 也能展开同一模板。

| 字段或标记 | 用法 |
| --- | --- |
| `prefix` | 必填。一个触发词或一组别名，可用英文字母、数字和下划线，区分大小写。重复定义时最后一项生效。 |
| `body` | 必填。多行用字符串数组，单行也可直接写一个字符串。新行沿用当前行的缩进和文件的换行格式。 |
| `indentSize` | 可选。设为 `4` 时，行首每 4 个空格对应 Keil 中的一级缩进。省略时保留原有空格。 |
| `description` | 可选。用于在配置文件里说明模板用途。补全列表显示触发词。 |
| `$0` | 指定展开后的光标位置。省略时，光标停在片段末尾。 |

#### 文件头变量

变量在展开时替换。例如，在 `my_hal.h` 中输入 `cmix` 并按 **Tab**，模板里的 `${TM_FILENAME_BASE:/upcase}_H` 会变成 `MY_HAL_H`。

| 变量 | 取值 |
| --- | --- |
| `${TM_FILENAME}` | 当前编辑器标题中的文件名，如 `my_hal.h` |
| `${TM_FILENAME_BASE}` | 去掉扩展名的文件名，如 `my_hal` |
| `${TM_FILENAME_BASE:/upcase}` | 转为大写的文件名主体，如 `MY_HAL` |
| `${CURRENT_YEAR}`、`${CURRENT_MONTH}`、`${CURRENT_DATE}` | 本地年、月、日，月和日补齐两位 |
| `${USER}` | 当前 Windows 登录名 |

#### 停用、恢复与排查

- **停用单个模板**可删除对应的 JSON 条目。删除 `if` 后，clangd 仍可提示语言关键字 `if`，按 Tab 不再展开该代码块。保存 `{}` 可清空所有模板。
- **恢复默认模板**可从安装包中的 `snippets.json` 或[仓库默认配置](native/FastKeil.ClangdBridge/snippets.json)复制需要的条目。升级时已有配置会保留。要全部重置，请关闭 Keil，将用户目录中的文件改名备份，再打开 Keil。
- **修改没有生效时**，检查 JSON 语法和文件大小（上限 1 MiB）。双引号和反斜杠需要按 JSON 规则转义。加载失败时，FastKeil 会保留上次有效的模板，并将错误记入下方日志。
- **关闭片段功能**可在 `clangd-bridge.ini` 中设置 `snippets_enabled=0`，然后重启 Keil。此开关同时关闭片段候选和 Tab 展开。

### 配置文件与日志

- **日志路径**：`%LOCALAPPDATA%\FastKeil\clangd-bridge.log`（确认启动生效、查看当前 ABI 与 `clangd` 路径）
- **可选配置**：`%LOCALAPPDATA%\FastKeil\clangd-bridge.ini`（均为可选项，缺省使用默认值）

```ini
clangd_path=
log_level=1
snippets_enabled=1
auto_retrigger_completion=1
auto_function_parens=1
extra_flags=
```

- 环境变量覆盖：`FASTKEIL_CLANGD_PATH`（指定 `clangd.exe`）、`FASTKEIL_KEIL_ABI`（覆盖 ABI 配置，默认 `auto`）。

---

## 从源码构建、测试与打包

### 构建环境要求

- **Pack Installer（C# / WPF）**：.NET 10 SDK（支持 .NET 10 的 Visual Studio 与「.NET 桌面开发」工作负载）
- **Clangd Bridge（Native C++20 Win32）**：Visual Studio（含「使用 C++ 的桌面开发」与 **x86 32 位 MSVC 工具链**）、CMake（≥ 3.20）、Ninja

### 构建与测试

```powershell
# 1. 构建并测试 Pack Installer (.NET)
dotnet build FastKeil.sln -c Release
dotnet run --project tests/FastKeil.Tests -c Release

# 可选扩展测试：
#   --local  使用本机默认 Arm/Packs 目录验证芯片解析
#   --cli    通过本机 cpackget 在临时仓库验证安装/更新/卸载
#   --online 下载真实 Cortex_DFP 到临时目录验证后清理
dotnet run --project tests/FastKeil.Tests -c Release -- --local --cli

# 2. 构建并测试 Clangd Bridge (Win32 x86) & 一键打包统一 Release
.\scripts\Release.ps1
```

- 在 Visual Studio 中打开 `FastKeil.sln`，将 `src/FastKeil` 设为启动项目后按 `F5` 可直接调试 Pack Installer（不会替换 Keil 原程序，但同步和安装会操作真实 Pack 仓库）。
- 发布脚本说明：
  - `.\scripts\Release.ps1 [-Version 0.1.0] [-SkipBuild] [-SkipTests]`：编译、运行 .NET 与 Native 全部测试，并在 `artifacts\release\` 生成统一发布包 `FastKeil-v<version>-win.zip` 与 `.sha256.txt`（不含 `clangd.exe`）。
  - `.\scripts\ReleaseClangd.ps1`：仅打包 Clangd Bridge 独立发布包。

---

## 目录结构

```text
FastKeil/
├── FastKeil.sln                      # .NET 解决方案
├── src/
│   ├── FastKeil/                     # WPF 桌面端界面、托盘/IPC 桥接与本地包交互
│   └── FastKeil.Core/                # 索引与 PDSC 解析、开发板示例、下载/代理/镜像、Keil 共享内存协议
├── native/
│   └── FastKeil.ClangdBridge/        # Win32 x86 Clangd Bridge DLL
│       ├── keil-manifest.json        # 已验证 Keil 二进制 SHA-256 与 ABI 清单
│       ├── snippets.json             # 首次启用时写入用户目录的默认代码片段
│       ├── src/core/                 # clangd LSP 客户端、补全与语法检查引擎、配置与 CDB 生成
│       ├── src/ui/                   # Scintilla 辅助、Tab 代码片段、函数括号补全与重触发
│       ├── src/abi/                  # Keil 版本检测、ABI 适配层与原版索引模块转发
│       └── tests/                    # Native 单元测试、回归测试与索引转发测试 (CTest)
├── tests/
│   └── FastKeil.Tests/               # .NET 单元测试与集成测试
├── scripts/                          # 统一安装、恢复、单组件切换与发布打包脚本
│   ├── InstallFastKeil.ps1           # 统一安装 / 恢复 / 状态体检主脚本
│   ├── Install.cmd / Restore.cmd     # 一键双击安装与恢复入口
│   ├── Release.ps1                   # 统一发布打包脚本 (Pack Installer + Clangd Bridge)
│   ├── ReleaseClangd.ps1             # Clangd Bridge 单独发布打包脚本
│   └── Switch.ps1 / SwitchClangd.ps1 # 单组件切换兼容脚本
└── docs/                             # 设计文档
```

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
