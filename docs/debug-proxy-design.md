# FastKeil Debug 拔线卡死问题分析与改造设计文档

> 状态：草案（Draft）  
> 目标范围：解决 Keil µVision 在 Debug 过程中热拔出调试器、点击 `Stop Debugging` 后长时间卡死/未响应的问题，并规划 FastKeil 调试模块的演进路线。

---

## 1. 背景与问题根因

### 1.1 Keil µVision Debug 分层架构

Keil µVision（`UV4.exe`，32 位 x86）本身只负责 UI、符号解析（`.axf`/DWARF）、断点管理与外设视图（`.svd`/`.sfr`），并不直接操作硬件调试器，而是通过 **AGDI（Advanced Generic Debug Interface）** 同步调用各厂商的 Target Driver DLL：

```text
µVision IDE (UV4.exe 主线程：UI / 源码 / 寄存器 / Watch / Memory / Peripherals)
      │  ← 同步调用 AGDI 导出函数
      ▼
Target Driver DLL (如 CMSIS_AGDI.dll / ST-LINKIII-KEIL_SWO.dll / JL2CM3.dll)
      │  ← 调用子驱动或 Win32 USB/HID/WinUSB I/O
      ▼
物理调试器固件 (CMSIS-DAP / ST-Link / J-Link / ULINK)
      │  ← SWD / JTAG 时序
      ▼
目标 MCU CoreSight DAP (DP / MEM-AP / DHCSR / FPB / DWT / ITM)
```

在本机 Keil 安装目录的 `TOOLS.INI` 中，各调试器通过 `TDRV*` 注册到 `[ARM]` / `[ARMADS]` 段，例如：

- `TDRV3=BIN\CMSIS_AGDI.dll("CMSIS-DAP Debugger")`（底层调用 `CMSIS_DAP.dll`）
- `TDRV4=Segger\JL2CM3.dll("J-LINK / J-TRACE Cortex")`（底层调用 `JLinkARM.dll`）
- `TDRV6=STLink\ST-LINKIII-KEIL_SWO.dll("ST-Link Debugger")`（底层调用 `STLinkUSBDriver.dll`）

### 1.2 拔掉调试器点击 `Stop Debugging` 后长时间卡死的原因

拔掉调试器后，下一次状态轮询或内存/寄存器读写失败，原版驱动弹出模态框提供 `Restart Target` 与 `Stop Debugging`。选择 `Stop Debugging` 后长时间无响应，主要由以下 4 个原因叠加造成：

1. **退出清理流程未做快速失败（Fail-Fast）**  
   µVision 仍按“正常退出调试”的优雅收尾流程逐项清理：撤销所有硬件断点（FPB）与观察点（DWT）、恢复 RAM 软断点、关闭 SWO/ITM/Trace、写 `DHCSR`/`DEMCR` 解除调试态、最后执行驱动反初始化。许多驱动 DLL 在拔线后未设置全局短路状态，仍将每个清理命令真正下发到底层 USB。
2. **同步 USB 超时 × 内部重试 × 多个清理命令累加**  
   底层驱动为抗 SWD 干扰，单次失败 I/O 通常带有 1~5 秒超时和数次重试。清理阶段的十余个请求串行触发超时，累加即表现为卡死十几秒甚至一两分钟。
3. **µVision UI 主线程同步阻塞**  
   µVision 为传统 Win32/MFC 架构，AGDI 调用和调试会话销毁在 GUI 主线程同步执行。底层 DLL 不返回，消息循环就停摆，表现为整个窗口“未响应”。
4. **后台轮询 / SWO 线程阻塞等待退出**  
   部分驱动（如 `ST-LINKIII-KEIL_SWO.dll`、`CMSIS_AGDI.dll`）内部开启后台线程阻塞读 USB。主线程在反初始化时等待该线程安全退出（`Join`），而后台线程又卡在同步 USB 读超时上，进一步拉长退出耗时。

---

## 2. 本机 Keil 调试驱动 ABI 表面

检查本机 Keil 调试驱动 DLL 导出表可见，各主流驱动共享同一套极其精简的 **13~15 个 C 风格导出函数**：

| 驱动 DLL | 导出数量 | 导出符号 |
| --- | :---: | --- |
| `ARM\BIN\CMSIS_AGDI.dll` | 15 | `AG_AllReg`, `AG_BpInfo`, `AG_BreakFunc`, `AG_BreakResAlloc`, `AG_DapAcc`, `AG_GoStep`, `AG_HistFunc`, `AG_Init`, `AG_MemAcc`, `AG_MemAccX`, `AG_MemAtt`, `AG_RegAcc`, `AG_Serial`, `DllUv3Cap`, `EnumUvARM7` |
| `ARM\STLink\ST-LINKIII-KEIL_SWO.dll` | 15 | 同上（15 个完全一致） |
| `ARM\Segger\JL2CM3.dll` | 13 | 除 `AG_BreakResAlloc`、`AG_DapAcc` 外其余 13 个完全一致 |

与 `FastKeil.ClangdBridge` 需要严格对齐 MSVC 14.29 `std::string` / `std::map` / `std::vector` 内存布局不同，**AGDI 接口是纯 C 结构体 + 函数指针回调**，跨模块代理的 ABI 风险低得多。

---

## 3. 改造路线对比

| 维度 | 方案一：`FastKeil.DebugProxy`（透明 AGDI 代理） | 方案二：`FastKeil.DebugBridge`（现代自研 AGDI 后端） | 方案三：FastKeil 前端外围辅助 |
| --- | --- | --- | --- |
| **核心思路** | 拦截并透传 15 个 AGDI 导出给 `*.Original.dll`，在断连退出时短路清理并取消阻塞 USB I/O | 完整实现 AGDI 接口，后端对接 `probe-rs` 或自研 CMSIS-DAP v2 WinUSB 驱动 | 在现有 C# 前端检查 `.uvoptx` 配置（关闭未用 Trace/Periodic Update）并提示更新原厂驱动 |
| **解决拔线卡死** | **根治**（目标 < 1s 退回编辑器） | **根治**（全异步，< 100ms 退回编辑器） | **仅轻微缓解**，无法改变原厂 DLL 超时逻辑 |
| **兼容原版功能** | **100% 兼容**（Flash `.FLM`、全部芯片、外设视图、Trace 均复用原驱动） | 需自行兼容 `.FLM` 烧录、ARMv6/7/8-M 核差异、复位策略等 | 100% 兼容 |
| **研发成本** | **低~中**（与现有 `ClangdBridge` 工程体系完全一致） | **高**（中型底层系统项目） | **极低** |
| **建议定位** | **一期主推方案** | **远期演进方向**（连同解决 CMSIS-DAP 龟速、RTT 支持等） | 可随时顺手补充 |

---

## 4. 一期推荐方案详细设计：`FastKeil.DebugProxy`

### 4.1 目录与构建规范（与 `FastKeil.ClangdBridge` 保持一致）

拟新增独立原生模块 `native/FastKeil.DebugProxy`：

```text
native/FastKeil.DebugProxy/
├── CMakeLists.txt              # 32 位 x86 MSVC (/MT, C++20, /W4, /utf-8)
├── FastKeil.DebugProxy.def     # AGDI 导出表
└── src/
    ├── version.rc              # ProductName = "FastKeil"（供部署脚本识别）
    ├── agdi_abi.h              # AGDI 函数签名、控制码与回调结构定义
    ├── proxy_state.h/.cpp      # 会话状态机（Active / LinkLost / StoppingFast）
    ├── trace_logger.h/.cpp     # 环形缓冲/异步文件日志与调用耗时打点
    ├── usb_monitor.h/.cpp      # 隐藏窗口监听 WM_DEVICECHANGE 热拔出事件
    ├── iat_hook.h/.cpp         # 模块内 IAT Hook 与句柄追踪（CancelIoEx）
    └── proxy_main.cpp          # AGDI 导出转发、短路逻辑与原版 DLL 加载
```

同步新增部署脚本（复用 [SwitchClangd.ps1](../SwitchClangd.ps1) 的安全机制）：

- `SwitchDebug.ps1`：关闭 `UV4.exe` 检查 → 原版 DLL SHA-256 校验 → 备份为 `*.Original.dll` → 校验编译产物的 `ProductName == 'FastKeil'` → `[IO.File]::Replace` 原子替换。
- `RestoreDebug.cmd`：一键还原原版驱动并校验哈希。
- **开发期免替换调试模式**：支持仅在 `TOOLS.INI` 追加一条 `TDRV` 项指向 `FastKeil.DebugProxy.dll`（通过配置文件指定要代理的原始 DLL 路径），无需改动原厂文件即可实测。

---

### 4.2 状态机设计

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Active : AG_Init 进入调试会话成功
    Active --> LinkLost : 检测到 USB 移除事件 / 通信断连错误
    LinkLost --> Active : 用户选 Restart Target 且重连成功
    LinkLost --> StoppingFast : 用户选 Stop Debugging 或触发退出序列
    Active --> StoppingNormal : 正常点击 Stop Debug (Ctrl+F5)
    StoppingNormal --> Idle : 原版 AG_Init(UNINIT) 正常完成
    StoppingFast --> Idle : 清理短路 + CancelIoEx + 快速反初始化完成
```

各状态核心行为：

- **`Active`**：全量透传给 `*.Original.dll`，零额外阻塞；仅做轻量耗时统计（微秒级 `QueryPerformanceCounter`）。
- **`LinkLost`**：
  - 由 `usb_monitor`（捕获目标调试器 VID/PID 或设备接口类 `DBT_DEVICEREMOVECOMPLETE`）和/或原版 DLL 断连返回码触发；
  - 此时**尚不主动短路**，保留用户选择 `Restart Target` 重插恢复的可能。
- **`StoppingFast`**：
  - 一旦确认用户选择 `Stop Debugging`（或驱动进入退出反初始化阶段且仍处于 `LinkLost`），切入 `StoppingFast`；
  - 开启 **AGDI 清理短路** + **底层阻塞 I/O 取消与快速失败**；
  - 退出完成后复位所有状态标志与追踪句柄，回到 `Idle`，确保下一次插回调试器可直接重新进入 Debug。

---

### 4.3 核心机制设计

#### 机制 A：AGDI 清理短路（Fail-Fast）

当处于 `StoppingFast` 状态时，代理层对 µVision 发出的退出清理调用不再穿透到 `*.Original.dll`，而是按安全语义立即返回：

- **直接短路的接口**：
  - `AG_BreakFunc` / `AG_BreakResAlloc` / `AG_BpInfo`（撤销断点/观察点）
  - `AG_MemAcc` / `AG_MemAccX` / `AG_MemAtt`（退出前内存恢复或刷新）
  - `AG_RegAcc` / `AG_AllReg` / `AG_DapAcc`（解除调试态寄存器写入）
  - `AG_GoStep` / `AG_HistFunc` / `AG_Serial`（恢复运行、关闭跟踪与串口）
- **谨慎透传的接口**：
  - `AG_Init` 的退出/卸载控制码（`UNINIT`）：必须让原版 DLL 走完内部对象析构、关闭内部线程和窗口资源，否则容易导致下次进入 Debug 崩溃；但其内部发出的 USB 同步读写将由机制 B 保证毫秒级返回。

#### 机制 B：模块内 IAT Hook + `CancelIoEx` 唤醒阻塞 I/O

为避免原版 DLL（及其直接依赖的底层传输 DLL，如 `STLinkUSBDriver.dll`、`CMSIS_DAP.dll`）在退出阶段或后台线程里卡死在内核 I/O 中，采用**局部 IAT Hook**（仅修改被代理原版模块及其子驱动模块的导入表，不影响 `UV4.exe` 自身）：

1. **句柄追踪**
   - Hook `CreateFileA` / `CreateFileW`：仅记录路径前缀为 `\\?\`（HID / WinUSB / USB 设备接口路径）的设备句柄，存入线程安全的句柄集合。
   - Hook `CloseHandle`：句柄关闭时同步从集合移除。
   - 如目标驱动使用 `WinUsb_Initialize` / `WinUsb_Free`，同步追踪 `WINUSB_INTERFACE_HANDLE` 与其对应的设备文件句柄。
2. **瞬时打断阻塞**
   - 切入 `StoppingFast` 的瞬间，遍历句柄集合并调用 `CancelIoEx(hDevice, nullptr)`，立刻取消正在内核等待的同步/重叠 USB 请求，唤醒后台 SWO/心跳线程。
3. **退出期 I/O 快速失败**
   - Hook `ReadFile`、`WriteFile`、`DeviceIoControl`（以及按需 Hook `WinUsb_ReadPipe` / `WinUsb_WritePipe` / `WinUsb_ControlTransfer`）：
   - 仅当目标句柄属于已追踪的调试器设备 **且** 当前状态为 `StoppingFast` 时，直接 `SetLastError(ERROR_DEVICE_NOT_CONNECTED)` 并返回 `FALSE`。
   - 这样原版 DLL 会认为设备已彻底断开，立即放弃重试并干净退出线程、释放临界区与堆内存。
4. **安全红线**
   - **严禁使用 `TerminateThread`**：强杀线程会导致原版 DLL 内部 `CRITICAL_SECTION` / CRT 堆锁永不释放，下次点 Debug 直接死锁或崩溃 `UV4.exe`。

#### 机制 C：弹窗识别与体验优化（Phase 2/3 可选）

原版驱动在断连时通常调用 `MessageBoxA/W` 或 `DialogBoxParamA/W` 弹出包含 `Stop Debugging` / `Restart Target` 的对话框。  
通过对原版 DLL 的 UI 导入函数做轻量观察（或在 Phase 1 日志中确认调用路径），可以：

- 精准在用户点击 `Stop Debugging` 返回的同一毫秒立刻切换 `StoppingFast`，避免任何一次多余的断连清理请求漏进原驱动；
- 后续甚至可在配置中提供“拔线自动秒退 Debug”或“等待重插自动恢复”等增强选项。

---

## 5. 关键技术风险与规避策略

1. **AGDI 调用约定与栈平衡风险（高优先级）**
   - 32 位 x86 下 `__stdcall` 与 `__cdecl` 混用会直接导致栈破坏崩溃。
   - **规避**：Phase 1 启动前先对目标原版 DLL（优先选一个，如 `ST-LINKIII-KEIL_SWO.dll` 或 `CMSIS_AGDI.dll`）确认全部 15 个导出函数的精确调用约定与参数个数（必要时先做带完整原参数透传的验证），绝不凭猜测手写签名。
2. **USB I/O 实际发生在子 DLL 中**
   - `ST-LINKIII-KEIL_SWO.dll` 依赖 `STLinkUSBDriver.dll`，`CMSIS_AGDI.dll` 依赖 `CMSIS_DAP.dll`，`JL2CM3.dll` 依赖 `JLinkARM.dll`。
   - **规避**：IAT Hook 需要同时检查原版 DLL 及其加载的同目录子传输 DLL；并在 `LoadLibraryA/W` 返回后按需补挂 Hook。
3. **误判正常退出或 `Restart Target`**
   - 如果用户拔线后想重新插上并点 `Restart Target`，过早短路会导致无法重连。
   - **规避**：`LinkLost` 与 `StoppingFast` 严格分离；只有在确认进入退出流程后才启用短路与 `CancelIoEx`。
4. **Flash 下载模式（Utilities / Download）兼容**
   - Keil 在点击“下载（F8）”时也会加载同一个 Target Driver DLL 执行擦写校验，但生命周期与 Debug 会话不同。
   - **规避**：在 `AG_Init` 区分调试会话与 Flash 烧录会话；烧录阶段默认纯透传，避免误伤烧录流程。

---

## 6. 分阶段实施计划与验收标准

### Phase 1：纯透传 + 全链路耗时日志代理（零行为改动）
- **目标**：先摸清真相，不盲改。
- **交付**：
  - 搭建 `native/FastKeil.DebugProxy` CMake 工程；
  - 实现 15 个 AGDI 导出函数的 100% 透传；
  - 将每次调用的函数名、控制码、返回值、耗时（ms）、线程 ID 输出到 `%LOCALAPPDATA%\FastKeil\debug-proxy.log`。
- **关键输出**：实测录下一份“进入 Debug → 拔掉调试器 → 点击 `Stop Debugging` → 回到编辑器”的完整时间线，精确锁定具体卡在哪几个调用、分别耗时多少秒。

### Phase 2：断连检测 + AGDI 清理短路 + `CancelIoEx`
- **目标**：彻底解决拔线后点击 `Stop Debugging` 卡死的问题。
- **交付**：
  - 实现 `proxy_state` 状态机与 `usb_monitor`；
  - 实现 `StoppingFast` 下的 AGDI 清理短路；
  - 实现目标驱动/子驱动的局部 IAT Hook（设备句柄追踪、`CancelIoEx`、`ERROR_DEVICE_NOT_CONNECTED` 快速返回）。

### Phase 3：工程化部署与 FastKeil 集成
- **目标**：达到与 `FastKeil.ClangdBridge` 同等的安全性和易用性。
- **交付**：
  - 提供 `SwitchDebug.ps1` 与 `RestoreDebug.cmd`（SHA-256 校验、`*.Original.dll` 备份、一键还原）；
  - 支持配置文件 `%LOCALAPPDATA%\FastKeil\debug-proxy.json`（开关日志、短路策略、指定启用驱动）；
  - 可选：在 FastKeil 设置界面中统一展示 Pack Installer / Clangd Bridge / Debug Proxy 的启用状态。

### 验收标准

| 场景 | 验收指标 |
| --- | --- |
| **正常调试回归** | 单步、断点、Watch、Memory、外设寄存器、Flash 下载、正常 `Ctrl+F5` 退出与原版一致，无额外延迟 |
| **运行中/暂停中热拔出 → `Stop Debugging`** | 点击后 **1 秒内**退回编辑器界面，UI 无明显假死 |
| **热拔出 → 重新插上 → `Restart Target`** | 可按原版逻辑正常尝试重连，不被误短路 |
| **连续稳定性压力测试** | 连续执行 10 次“进 Debug → 拔线 → Stop Debugging → 插回 → 再进 Debug”，`UV4.exe` 无崩溃、无句柄/线程泄漏 |

---

## 7. 远期展望（方案二备忘）

若后续希望彻底突破 Keil 原版调试驱动的速度与功能上限（例如替代慢速 HID 版 `CMSIS_AGDI.dll`、原生支持高速 CMSIS-DAP v2 Bulk 烧录、内置 RTT/SWO 查看器与无缝热重连），可在 `FastKeil.DebugProxy` 验证完 AGDI 协议细节后，进一步演进为 `FastKeil.DebugBridge`：

- 前端（x86 DLL）：直接实现 AGDI 导出层并把协议桥接到本地 IPC；
- 后端（独立 64 位进程）：对接 `probe-rs`（支持 DAP-Link / ST-Link / J-Link），天然隔离硬件异常与 USB 驱动阻塞，即使硬件物理异常也能通过进程/异步通道瞬时复位。
