# FastKeil

Windows x64 的 µVision Pack Installer 前端。打开 FastKeil.sln，将 src/FastKeil 设为启动项目，使用支持 .NET 10 的 Visual Studio 和 .NET 桌面开发工作负载。F5 运行不会替换 Keil 程序，但同步和安装操作使用真实仓库。

## 操作

- 左侧按厂商、系列、型号逐级展开。选中任意层级可筛选关联包，点击目录旁的“全部”解除定位。重复型号只显示一次，并保留所有关联包。输入型号、厂商、系列、内核或包名可搜索；按前缀或尾部 x 匹配时请核实具体封装。
- 点击包名前的箭头或双击包行展开版本，方向键左右可收起和展开。只有一个匹配包时自动展开。点击列标题可排序。选择版本行查看说明，用行尾按钮直接下载、安装、更新或卸载该版本。已有缓存会先校验包名和版本再复用。
- “版本说明”显示发布日期和变更内容。“软件包详情”显示描述、厂商、索引和本地版本。“依赖与来源”显示可用的下载地址、安装目录、仓库、许可和依赖。拖动横向分隔条可调整详情区域高度。历史版本未安装时，许可和依赖仅供参考。
- 右上角可选 2、4、6、8、12 路并发。Ctrl 或 Shift 多选后，底部提供“批量下载”“批量安装”和“批量更新”。批量按钮按包去重后操作索引版本，行尾按钮始终只操作所在行的版本。
- FastKeil 在安装前显示实际归档内的许可。选择“跳过此包”会保留下载文件。默认只装主包，如需一并安装声明的依赖，请在确认窗口中明确勾选依赖选项。cpackget 在后台运行，失败信息可在任务记录中查看。
- “同步索引”从 Keil 下载 index.pidx，并发同步新增、缺失、描述异常、来源变更或版本不同的 PDSC。同步不自动升级已装包。在“可更新”筛选中选择所需包再安装。
- 展开任务记录查看结果，悬停可读完整信息。失败的同步、下载、安装或卸载项支持在行尾单独点击“重试”，也可点击右上角“重试失败项”批量重试。取消会中断下载并跳过后续安装，正在写入仓库的 cpackget 会继续直至退出。请勿同时运行其他 Pack 写入工具。
- 支持直接将本地 `.pack` 文件拖放到窗口中，或点击顶部“导入本地包”批量安装。导入前会校验压缩包路径安全、根目录 PDSC 以及包内许可与依赖，支持不在在线索引中的本地自定义包。
- 点击顶部“设置”可配置网络代理（跟随系统代理、直连、自定义 HTTP/HTTPS/SOCKS5 代理）、自定义 `index.pidx` 主索引地址、URL 前缀镜像映射规则、单次下载超时，以及镜像失败时自动回退官方源站。设置保存在 `%LOCALAPPDATA%\FastKeil\settings.json`。
- “更新”安装新的索引版本并保留旧版本，不会切换现有工程指定的版本。“卸载”保留其他版本和下载缓存。卸载前请确认工程不再需要该版本。
- 支持直接接管 µVision 带参数启动（缺失包自动安装 `--install-packs` / `--install-dfps`、工程芯片定位 `--select-device` / `--query-dfps`、本地 `.pack` 传入及单实例复用，安装完成后自动通知 µVision 刷新）。如需临时使用原版，可点击“打开原版”或按住 Shift 启动。

## 开发板和示例工程

1. 选左侧“开发板”，展开厂商并选择目标板。右侧“示例工程”列出匹配的示例，也可切到“软件包”查看支持包。搜索框支持开发板名、芯片、示例和包名。
2. 选择“已安装”可直接浏览本机已有的示例。若显示“需安装”，先点“安装所属软件包”。厂商未指定开发板的示例列在“通用示例”，可在不限定开发板时查找。
3. 选中示例，点“复制到…”或“复制并用 Keil 打开…”，然后选择父目录。程序复制 PDSC 指定的整个示例文件夹，同名时自动加序号。副本可编辑，不会覆盖旧副本或修改 Pack。可用“打开目录”定位副本。

支持直接打开 .uvprojx、.uvproj 和 .uvmpw。仅有 CMSIS Solution 或其他格式的示例支持复制，不自动转换。软件包目录之外的外部依赖、编译器和目标硬件配置需按示例要求准备。

## 目录与实现

- src/FastKeil/App.xaml 管理通用外观，MainWindow.xaml 管理布局，MainWindow.xaml.cs 负责 UI 事件、搜索防抖、本地包拖放与任务重试。SettingsWindow.xaml 管理代理与镜像设置。FastKeil.Core/DeviceNode.cs 构建芯片树，FastKeil/PackRows.cs 管理包行、版本行和异步加载。
- src/FastKeil.Core/Catalog.cs 解析和搜索本地数据，History.cs 按需读取版本详情，Settings.cs 管理代理与镜像规则持久化，Transfers.cs 提供 IPackService 及下载、安装、本地包导入、重试和卸载实现。独立启动时默认查找 %LOCALAPPDATA%\Keil_v5\UV4，Pack 路径读取自 TOOLS.INI 的 RTEPATH。
- FastKeil.Core/BoardCatalog.cs 从在线索引缓存和已安装包的实际 PDSC 关联开发板和示例。FastKeil.Core/ExampleCopy.cs 负责复制与 µVision 启动参数，FastKeil/Examples.cs 处理对应界面。
- %LOCALAPPDATA%\FastKeil\catalog-v3.json 按 PDSC 路径、大小、修改时间缓存解析结果。关闭程序后可删除此文件以重建。
- %LOCALAPPDATA%\FastKeil\Downloads 缓存下载及导入的 .pack。默认仅使用 HTTPS，原 HTTP 地址会尝试升级到 HTTPS（用户主动配置的自定义索引或镜像规则除外）。下载完成后检查归档路径和 PDSC 身份、版本，不提供签名验证。
- 芯片库来自 .Web 下有效的 PDSC。安装状态按标准 Vendor/Name/Version 目录识别。历史版本可用性取决于厂商公开文件和本地缓存。启用前需有可用的本地 Pack 仓库。

## 构建和测试

```powershell
dotnet build FastKeil.sln -c Release
dotnet run --project tests/FastKeil.Tests -c Release
dotnet run --project tests/FastKeil.Tests -c Release -- --local --cli
```

默认测试使用模拟 HTTP 和临时仓库。--local 还会读取本机默认 Arm/Packs 目录进行型号测试。--cli 通过本机 cpackget 在临时仓库验证多版本安装、更新和卸载。额外传入 --online 会下载一个真实 Cortex_DFP 到临时目录并在测试后清理。

## 部署及恢复

关闭 FastKeil 和原版 Pack Installer，在 PowerShell 7 中运行 `./Switch.ps1` 发布并部署。目标机需安装 .NET 10 Desktop Runtime x64。脚本仅接受已验证的本机 Keil 版本，保留 PackInstaller.Original.exe。升级或修复 MDK 前先运行 `./Switch.ps1 Restore` 或双击 Restore.cmd。后者用于默认安装路径。
