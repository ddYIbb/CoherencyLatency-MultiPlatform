# CoherencyLatency-MultiPlatform

[English](README_EN.md) | 中文

[MicroBenchX v1.0.5](https://github.com/CXWorld/MicroBenchX) 中 `CoherencyLatency` 缓存一致性延迟测试的多平台移植合集，四个平台统一版本号 1.1.1216：

- **macOS** — macOS 10.7 Lion 或更高版本（Intel 与 Apple Silicon 通用二进制），命令行版与 AppKit 图形界面版
- **Windows** — Windows Vista SP2 / 7 / 8 / 8.1 / 10 / 11（x86 / x64 / ARM64），命令行版与 Win32 图形界面版
- **Android** — Android 4.1（API 16）或更高版本（命令行版四个 ABI；图形界面版为四 ABI 合一的通用 APK）
- **鸿蒙** — HarmonyOS 5.0.0（API 12）或更高版本（arm64-v8a 真机 / x86_64 模拟器）；已覆盖手机、折叠、阔折叠、三折叠、平板、2in1、折叠 PC、电视、车机、圆表、儿童表（11 个实例 / 7 类镜像），只通过华为应用市场分发，不提供任何文件下载（不含 zip / HAP）

每个平台保留独立的线程、亲和性、计时和打包实现，但测量语义、矩阵含义、CSV 格式与统计口径完全一致。Releases 只归档 Windows / macOS / Android 构建产物，不作为跨平台能力的证明；Release 资产中没有鸿蒙文件。鸿蒙版只通过华为应用市场分发 https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency ，不提供任何 zip / HAP 下载，源码见仓库 harmonyos/ 目录，自行构建的 HAP 按该目录 README.md 签名。

移植过程中总结的跨平台经验（真实落点校验、动态拓扑与无白名单、结果驱动 UI、失败如实标注）见 [移植经验与跨平台落点](docs/移植经验.md)。

## 当前版本：1.1.1216（Release 标签 v1.1.1216）

最新正式版：[Release 标签 v1.1.1216](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/tag/v1.1.1216)，版本号 1.1.1216。四个平台的命令行版、图形界面版与鸿蒙版共用版本号 1.1.1216，程序内 `--version` 与「关于」框显示的都是 `1.1.1216`。

**1.1.1216 的新增内容（四平台统一测量口径；功能修复与适配以鸿蒙侧为主）**：

- **修复原生 abort 卡死。** 停止时若恰好落在「一个测量线程已收工、另一个仍在测量窗口内」的交接窗口，旧版会永久阻塞在 `pthread_join`，界面停在「正在停止…」。1.1.1216 给原生交接单元加了 abort 出口，并为窗口等待、绑核重试与诊断重复采样三处循环补上 abort 门控；修后多次停止复验全部收敛、0 卡死。手表运行期「停止」按钮曾被自动滚动顶出视口，也已改为整行可见。
- **多形态适配。** 同一份 HAP 在 11 个实例 / 7 类镜像上完成实测：手机、折叠（Mate X8）、阔折叠（Pura X Max）、三折叠、平板、2in1、折叠 PC、电视、车机、圆表、儿童表。圆表按屏宽弦长定宽的整屏透镜式布局、儿童表正方形矩阵格、手机手势导航条（`TYPE_NAVIGATION_INDICATOR`）避让、车机系统栏与 Dock 避让、电视 / 车机遥控器焦点链与弹层滚动、2in1 自由窗口不锁方向等。
- **结果量化到 0.25 ns（四平台统一）。** 1.1.1216 起，macOS / Windows / Android / 鸿蒙的最终结果都量化到 0.25 ns，只可能长成 `50` / `50.25` / `50.5` / `50.75` 四种形态（鸿蒙版由原生一处量化，同时作用于矩阵、CSV 与诊断报告的最终值）；界面再四舍五入到 1 位小数，整数不带 `.0`（`50` / `50.3` / `50.5` / `50.8`）。原始样本不量化。 界面格子的文字、热力颜色与色阶最小值 / 最大值都按两次量化值显示（先量化到 0.25 ns，再四舍五入到 1 位小数，整数不带 `.0`）；导出（CSV / 诊断报告）只做一次量化（`50` / `50.25` / `50.5` / `50.75`）。
- **「测一轮」对齐（四平台统一）。** 1.1.1216 起四个平台都是每个有序线程对只测 1 遍：整张矩阵跑一遍，4 线程一轮 12 次（12 = n×(n−1)），完成与中止都按这个分母计数（12/12）；不再有整矩阵双遍、逐格取小。鸿蒙版双向各保留一次独立测量，不取平均、不镜像；内层「3 轮 · Bounce」不变。
- **诊断模式进度口径。** 界面进度按有序线程对计数（N×(N−1)，完成显示 N/N）；诊断模式开启时原生会为每个方向额外做重复采样，日志里每个方向的 `PAIRLAND` 记录约 3 条，二者不是同一计数单位。最终包复验中 UI 进度与方向计数一致，未复现旧版记录的「偏低」。
- **版本号统一。** 四平台统一为 1.1.1216；Android versionCode 10、鸿蒙源码工程 versionCode 1000306。

**1.1.1216 起四平台统一：单遍测量 + 最终值量化。** 每个有序线程对只测 1 遍——整张矩阵跑一遍（4 线程 12 对，完成与中止计数 12/12），不再有整矩阵双遍、逐格取小。最终结果量化到 0.25 ns，只可能出现 `50` / `50.25` / `50.5` / `50.75` 四种形态；界面在量化值上再四舍五入到 1 位小数，整数不带 `.0`（`50` / `50.3` / `50.5` / `50.8`）；原始样本不量化。统计量仍是「最快的一次传递」，不是平均值。macOS / Windows / Android / 鸿蒙四平台一致。

**历史数据（仅 1.0.1209 及更早：整矩阵双遍、逐格取小）。** 1.0.1209 曾引入整矩阵双遍、逐格取小；下表是该版本实测的 32 线程 992 格数据。1.1.1216 起四平台均已取消双遍取小、改为单遍 + 量化，这些数字不能再当作当前口径：

| 指标（32 线程 992 格，多次重复；1.0.1209 及更早，双遍取小） | 0.4 Beta（单遍） | 1.0.1209（双遍逐格取小） |
|---|---|---|
| 逐格相对离散度中位数 | 约 7.0% | 约 3.9%（降 44%） |
| 离散度 > 20% 的格子占比 | 17.1% | 9.4% |
| 最差格离散度 | 938% | 139% |
| 全矩阵耗时（1,000,000 次 × 3 轮） | 约 6.6 分钟 | 约 13.2 分钟 |

1.1.1216 起四平台回到每个有序线程对 1 遍：32 线程 992 格、1,000,000 次 × 3 轮的采样量下，全矩阵约 6.6 分钟（不再是双遍的约 13.2 分钟）。图形界面版与 Android APK 固定 1,000,000 次 × 3 轮；停止按钮任何时候都能中断，已测格子保留。历史上双遍取小还曾让数值整体略降（中位数约 −1.9%、均值约 −4.9%，约 29% 的格子降幅超过 5%），那是 1.0.1209 双遍口径的现象；1.1.1216 改为每个有序线程对只测 1 遍，并叠加 0.25 ns 最终值量化，与 0.4 Beta、1.0.1209 的数据都不完全可比，纵向对比请用同一版本、同参数。

其它现状（1.1.1216 继续有效）：Windows 图形界面 32 线程矩阵不再随机出现 `N/A`；ARM 平台加入计时分辨率护栏（本地定时器每跳 > 10 ns 时跳过方向聚合，只保留窗口实测值）；x86/x86_64 不做方向拆分、单元格取往返时间的一半（上下三角为同一个量，差异仅来自独立测量噪声）；Android 矩阵改为与其它平台一致的单元格背景热力填充；Windows / macOS 矩阵格子过小时自动隐藏行 / 列线程号；鸿蒙已完成 11 个实例 / 7 类镜像的设备形态实测并支持遥控器方向键操作；Android 图形界面对无法绑定的核心对给出明确原因说明。

## 系统兼容性

这些成品都不需要安装任何运行库，拷过去就能跑：

| 平台 | 成品 | 最低系统 | 支持的 CPU / 指令集 |
|---|---|---|---|
| macOS | `CoherencyLatency-macOS-v1.1.1216.zip` | Intel Mac：macOS 10.7 Lion（2011）；Apple Silicon Mac：macOS 11.0 Big Sur（2020） | 同一个 Universal 2 可执行文件，同时包含 x86_64 和 arm64（覆盖 M1/M2/M3/M4）切片，旧 Intel 和新 Apple Silicon Mac 无需选择版本 |
| macOS（图形界面） | `CoherencyLatency-macOS-GUI-v1.1.1216.zip` | Intel Mac：macOS 10.10 Yosemite（2014）；Apple Silicon Mac：macOS 11.0 | 原生 AppKit 界面，同一个 Universal 2 程序（x86_64 + arm64），内含 `.app` 应用包与独立可执行文件 |
| Windows | `CoherencyLatency-Windows-v1.1.1216.exe` | x86 / x64：Windows Vista SP2（2009）；ARM64：Windows 10 | 单文件启动器自动匹配 x86、x64、ARM64 原生程序；x86 版按最基础的 32 位指令集编译（连 SSE2 都不要求），x64/ARM64 为各自架构的基准指令集 |
| Windows（图形界面） | `CoherencyLatency-Windows-GUI-v1.1.1216.zip` | x86 / x64：Windows Vista SP2（2009）；ARM64：Windows 10 | 原生 Win32 界面，跟随系统深色模式与强调色；单文件启动器同样自动匹配 x86、x64、ARM64 |
| Android（命令行） | `CoherencyLatency-Android-v1.1.1216.zip` | Android 4.1（API 16） | 四个独立可执行文件：arm64-v8a / armeabi-v7a / x86 / x86_64；在 Termux 或 adb shell 中运行 |
| Android（图形界面） | `CoherencyLatency-Android-UI-v1.1.1216.apk` | Android 4.1（API 16） | 同一个 APK 内含 arm64-v8a、armeabi-v7a、x86、x86_64 四个原生库；versionCode 10；手机、平板、圆形手表、Android TV 通用 |
| 鸿蒙 | 华为应用市场安装（Release 资产中没有鸿蒙文件，不提供任何文件下载（不含 zip / HAP）） | HarmonyOS 5.0.0（API 12）及以上 | arm64-v8a 真机 / x86_64 模拟器；已覆盖手机、折叠、阔折叠、三折叠、平板、2in1、折叠 PC、电视、车机、圆表、儿童表（11 个实例 / 7 类镜像已实测）；动态识别 2–20 个逻辑线程 |

几点说明：

- **不挑指令集。** 源码是纯 C++17，不使用 SSE/AVX/NEON 等扩展指令集，原子操作直接用各架构自带的原子指令，任何 x86、x64、ARM64 CPU 都能执行。
- **不装运行库。** Windows 版静态链接 CRT；macOS 版只依赖系统自带的 `/usr/lib/libSystem.B.dylib`。
- **兼容旧系统的方式。** macOS 版不依赖较新系统才有的 C++ 运行库符号，10.10+ 才有的 QoS API 通过运行时 `dlsym` 动态获取、老系统自动跳过；Windows 版链接 `SUBSYSTEM 6.0` 并静态链接 CRT。
- **ARM64 Windows** 上单文件启动器（本身是 x86）通过系统内置的模拟层运行，内部的 ARM64 原生程序直接执行，不经过模拟。
- **架构自适应，不用选版本。** macOS 一个文件双架构，Windows 一个文件三架构，复制过去即可；`--version` 和 `--list` 可用来确认程序在你的机器上正常启动。
- **鸿蒙只通过应用市场分发。** Release 与成品包不提供任何鸿蒙文件（不含 zip / HAP）；正式版请到华为应用市场安装 https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency，源码见仓库 harmonyos/ 目录，自行构建的 HAP 按该目录 README.md 的签名步骤签名。
- **鸿蒙的兼容边界。** 已在 nova 12 Ultra 星耀版（ADA-AL10U，Kirin 9010L，9 线程 / 6 物理核，鸿蒙 7.0.0.111 / API 26）验证；API 12+ 的 arm64 设备通常可安装，但厂商调度器是否允许绑核必须实机确认，绑不住会显示 `N/A`。鸿蒙 4.x 及更早是安卓底座，请直接用 Android 版（APK 或命令行）；HarmonyOS NEXT 只有 arm64-v8a，不存在 32 位 ABI，本包也只提供 arm64-v8a 真机与 x86_64 模拟器两种。未逐台实测的后续机型仍需实机确认绑核。

> 非官方移植项目，与 CapFrameX / CXWorld 没有隶属或背书关系。

`CoherencyLatency` 测量一条缓存行在两个逻辑 CPU 之间传递的延迟。两个工作线程反复对同一条缓存行执行原子比较交换（`bounce`），或者各自写自己的缓存行、再读取对方的缓存行（`owned`）。程序会测量所有有序逻辑 CPU 对，并输出分号分隔的矩阵。

## 下载

最新版本：1.1.1216（Release 标签 [v1.1.1216](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/tag/v1.1.1216)），四个平台统一版本号，共 7 个成品资产 + `SHA256SUMS.txt`（Release 资产中没有鸿蒙文件）。

| 平台 | Release 文件 |
|---|---|
| macOS | [CoherencyLatency-macOS-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-macOS-v1.1.1216.zip) |
| macOS（图形界面） | [CoherencyLatency-macOS-GUI-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-macOS-GUI-v1.1.1216.zip) |
| Windows | [CoherencyLatency-Windows-v1.1.1216.exe](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Windows-v1.1.1216.exe) |
| Windows（图形界面） | [CoherencyLatency-Windows-GUI-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Windows-GUI-v1.1.1216.zip) |
| Android（命令行） | [CoherencyLatency-Android-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Android-v1.1.1216.zip) |
| Android（图形界面） | [CoherencyLatency-Android-UI-v1.1.1216.apk](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Android-UI-v1.1.1216.apk) |
| 鸿蒙 | [华为应用市场（Release 资产中没有鸿蒙文件，不提供任何文件下载，不含 zip / HAP）](https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency) |
| 全部成品 | [CoherencyLatency-QuanBuChengPin-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-QuanBuChengPin-v1.1.1216.zip) |

macOS 版下载后解压得到一个可执行文件。如果首次打开被 Gatekeeper 拦截，请右键选择“打开”，或执行 `xattr -dr com.apple.quarantine CoherencyLatency` 清除隔离属性。

Windows 版是一个单文件 `.exe`：启动时自动选择与当前 Windows 匹配的原生程序，退出后删除临时释放的文件。不需要安装，不写注册表；静态链接 CRT，不需要安装 Visual C++ 运行库。新下载的 exe 首次运行时，Windows Defender 可能会扫描几秒到几十秒，之后启动很快。

Android 命令行版是一个 zip，解压后得到四个 ABI 的可执行文件，适合 Termux 或 `adb shell`；图形界面版是单个 APK，手机、平板、圆形手表和 Android TV 通用。两者都支持 Android 4.1（API 16）及以上。

鸿蒙版不提供任何文件下载（不含 zip / HAP），Release 资产里没有鸿蒙文件，请到华为应用市场安装 https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency；源码见仓库 [harmonyos/](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/tree/main/harmonyos) 目录，自行构建的 HAP 按该目录 README 的签名步骤用 DevEco Studio 或 `hap-sign-tool` 签名后才能安装。

Windows 和 macOS 还各有一个**图形界面版**：同样的测量核心，界面按各自系统的原生风格重写（Windows 用 Win32 控件与系统强调色，macOS 用 AppKit 原生控件），默认窗口紧凑（竖向），点“开始测试”即测量全部逻辑线程，矩阵按延迟热力着色，测完自动把 CSV 存到“文档/CoherencyLatency”。图形界面版的详细说明见 [桌面图形界面使用说明](docs/GUI-使用说明.md)（[PDF](docs/GUI-使用说明.pdf)）。

详细的中文文档：

- [macOS 使用手册](docs/使用手册.md)（[PDF](docs/使用手册.pdf)）
- [Windows 使用说明](docs/Windows-使用说明.md)
- [桌面图形界面使用说明](docs/GUI-使用说明.md)（[PDF](docs/GUI-使用说明.pdf)）
- [Android 命令行使用手册](android/docs/使用手册.md)（[PDF](android/docs/使用手册.pdf)）
- [Android APK 使用说明](android/docs/APK使用说明.md)（[PDF](android/docs/APK使用说明.pdf)）
- [鸿蒙使用手册](harmonyos/docs/使用手册.md)（[PDF](harmonyos/docs/使用手册.pdf)）

## 已知限制

- **Android 上被系统暂停的核心。** 厂商的省电策略（core_ctl）会把部分核心从可调度集合里摘掉，此时 `sched_setaffinity` 返回 `EINVAL`，这些核心对无法测量，矩阵里显示 `N/A`，图例写明「N/A = 系统为省电暂停了该核心，无法绑定测量」。实例：小米 Pad 6 Pro（SM8475 / HyperOS）8 个核心中 cpu5、cpu6 被暂停，涉及 14/56 个核心对（25%）。这是系统策略而非程序缺陷；程序不会用「喂线程顶起集群」之类的办法绕开，那会污染测量。
- **macOS 无法硬绑定。** 程序只请求尽力而为的 QoS 提示，调度器仍可能在性能核与能效核之间迁移线程；矩阵下标是逻辑槽位，不是经过验证的物理核心编号，因此 macOS 不会出现 `N/A`。
- **ARM 计时分辨率护栏。** 本地定时器每跳 > 10 ns 时（部分 ARM 平台）不做方向聚合，只保留窗口实测值，避免低分辨率定时器算错 SMT 相邻核对。
- **x86 不做方向拆分。** x86 的 RDTSC 是每核独立的计数器，固件不保证各核同步；两核各读自己的时钟无法还原单程延迟（实测同一对的两个方向之和恒为 47 ns，单方向却在 1.6–44.3 ns 之间摆动）。x86/x86_64 上单元格改取「一次往返 / 2」，上下三角测的是同一个量，差异仅为独立测量的噪声；ARM64 / Apple Silicon 的 CNTVCT_EL0 与 mach_absolute_time 是系统级时基，仍按单方向测量。
- **1.1.1216 的结果口径变化。** 四平台统一为每个有序线程对只测 1 遍 + 最终值量化（界面再取 1 位小数）；不再做 1.0.1209 的整矩阵双遍取小，也不再有双遍带来的耗时翻倍；详见上文「当前版本」。

## 与原项目的关系

这是一个移植版本，不是小补丁。测试思路、`bounce` / `owned` 两种模式、全矩阵输出和分号 CSV 格式来自 CapFrameX 的 [MicroBenchX](https://github.com/CXWorld/MicroBenchX)（MIT）；线程、亲和性、计时和打包层则针对各平台重写。

| | [MicroBenchX CoherencyLatency](https://github.com/CXWorld/MicroBenchX) | CoherencyLatency-MultiPlatform（本仓库） |
|---|---|---|
| 平台 | Windows（官方 v1.0.5 发布版） | macOS、Windows、Android、鸿蒙 |
| 计时 | `QueryPerformanceCounter` | macOS 用 `mach_absolute_time`，Windows 用 `QueryPerformanceCounter`，Android 与鸿蒙用 `clock_gettime(CLOCK_MONOTONIC)` |
| CPU 亲和性 | Windows 线程亲和性 | Windows 用 `SetThreadAffinityMask` 并用 `GetCurrentProcessorNumber` 校验落点；Android 用 `sched_setaffinity` 并用 `sched_getcpu` 校验落点；鸿蒙用 `sched_setaffinity` 绑核并用 `sched_getcpu` 校验落点，绑不住显示 `N/A`；macOS 使用尽力而为的 QoS 提示 |
| 线程 | 每次 run 都新建两个线程 | 每个核心对复用两个线程，逐轮同步 |
| 矩阵内存 | O(n² × runs) 采样缓冲 | O(n²) 矩阵，在线取最小值，缓存行对象放在栈上 |
| 统计 | 每个核心对取最快一轮 | 每个核心对取最快一轮；1.1.1216 起四平台统一每个有序线程对只测 1 遍，最终结果量化到 0.25 ns |
| 构建 | Visual Studio 解决方案 | macOS 用 CMake，Windows 用 MSVC 批处理脚本，Android 用 NDK r21e clang 脚本，鸿蒙用 DevEco Studio / hvigor |

## 本移植版新增的内容

**原生 macOS 构建。** 计时使用 `mach_absolute_time`，从 macOS 10.7 起就可用，不依赖更高版本系统的 `std::chrono` 符号。发布的可执行文件兼容新旧 Mac。

**Windows 单文件启动器。** 启动器把 Windows 原生程序作为资源嵌入同一个 exe。运行时释放匹配当前系统的程序到临时文件，执行完毕后删除。因此只需要一个可执行文件。

**Android 原生移植。** 命令行版用 NDK r21e 交叉编译为 arm64-v8a、armeabi-v7a、x86、x86_64 四个 ABI，32 位最低 Android 4.1（API 16）；图形界面版是同一个 APK 内含四个原生库，手机、平板、圆形手表和 Android TV 自动适配。Android 版同样使用 `sched_setaffinity` 绑定核心并用 `sched_getcpu` 复核，绑核失败的核心对显示 `N/A`。

**鸿蒙原生移植。** 测量核心用 C++ NAPI 模块，界面用 ArkTS；启动时探测可绑定逻辑线程，按实际线程数动态构建 2–20 的 N×N 矩阵；从 sysfs 读取 SMT、簇和最高性能核，无机型白名单；绑核失败或测量期间线程迁移的线程对显示 `N/A`。1.1.1216 起四平台统一为每个有序线程对测 1 遍、最终延迟量化到 0.25 ns、界面显示再取 1 位小数（整数不带 `.0`）；原生 abort 卡死已修，停止后正常收敛。Release 与成品包不提供 zip / HAP；正式版通过华为应用市场分发 https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency，源码见仓库 harmonyos/ 目录，自行构建的 HAP 需按该目录 README.md 签名。

**修复最小值统计。** 原版源码在最小值判断循环里多了一个分号，导致结果实际取的是最后一次 run，而不是最快的 run。本移植版改为在所有 run 中取最小值。

**稳定性机制的历史（1.0.1209 → 1.1.1216）。** 1.0.1209 曾引入整矩阵跑两遍、逐格取较小值，用来压低跨运行的随机跳变；1.1.1216 起四平台均已取消双遍取小，改为每个有序线程对只测 1 遍，并把最终结果量化到 0.25 ns（界面再取 1 位小数），原始样本不量化。

**更低的运行开销。** 每个核心对只创建两个线程，用逐轮的启动闸门复用它们跑完所有 run，线程创建/销毁不再混进测量；计时改用整数高精度时钟（Windows `QueryPerformanceCounter`，macOS `mach_absolute_time`），不再受毫秒精度 `ftime` 限制。

**降低内存占用。** 矩阵只保留一个 O(n²) 的浮点数组。每一对 CPU 的最小值在 run 执行过程中在线更新，不再分配 O(n² × runs) 的采样缓冲；每对 CPU 使用的两个缓存行对象放在栈上。

**保留命令行和输出格式。** 原版的两种模式、参数名、全矩阵输出和分号 CSV 格式保持不变；原有脚本可以继续使用相同参数和默认的 `core_latencies_<time>.csv` 文件名。

**绑核失败显示 N/A。** Windows 版在绑定线程后会用 `GetCurrentProcessorNumber()` 复核线程实际落在哪个逻辑处理器上；如果系统（处理器组限制、虚拟机、容器、被其他程序占满的核心、厂商省电策略）拒绝了绑定，或者线程没能落到请求的核心，这一对核心的格子就写成 `N/A`，并在终端末尾打印一条警告，而不是把在错误核心上测到的数字当成结果。CSV 里同样是 `N/A`，可以直接看出哪些格不可信。macOS 本身没有硬绑定，所以 macOS 版不会出现 `N/A`。

## 命令行

| 选项 | 含义 |
|---|---|
| `-i, --iterations N` | 每个线程成功完成锁操作的次数。默认 1000000。 |
| `-r, --runs N` | 每个有序 CPU 对的采样次数。默认 10。 |
| `-m, --mode MODE` | `bounce`（同一缓存行，默认）或 `owned`（各自独立的缓存行）。 |
| `--cpus N` | 最多使用 N 个逻辑槽位。默认使用全部逻辑 CPU。 |
| `--perf-only` | 在支持的 Mac 上，把逻辑槽位限制为可检测到的性能核数。 |
| `--csv PATH` | CSV 输出路径。默认在当前目录生成 `core_latencies_<time>.csv`。 |
| `-y, --yes` | 测试前后不等待回车。 |
| `--no-progress` | 关闭进度条。 |
| `--no-affinity` | 关闭尽力而为的亲和性/QoS 提示。 |
| `--list` | 打印 CPU 信息后退出。 |
| `-h, --help` | 显示帮助。 |
| `--version` | 显示版本。 |

四平台统一：每个有序线程对只测 1 遍（整张矩阵跑一遍）。命令行版的 `--runs` 只决定每个核心对的采样轮数，不改变遍数。示例：

```text
./CoherencyLatency --cpus 8 --iterations 1000000 --runs 10 --mode bounce --yes
```

生成的 CSV 使用分号分隔，每行和每列各对应一个逻辑 CPU 槽位。

## 编译

环境要求：

- macOS 10.7 Lion 或更高版本
- Xcode Command Line Tools
- CMake 3.20 或更高版本
- Windows 需要 Visual Studio 2022 或更新版本，并勾选 **使用 C++ 的桌面开发** 工作负载；单文件启动器还需要 CMake 3.20 或更高版本
- Android 需要 NDK r21e、Android SDK build-tools 31.0.0、platforms/android-31 和 JDK 17
- 鸿蒙需要 DevEco Studio 5.0 或更新版本，以及鸿蒙 SDK API 12+（工程 compatibleSdkVersion 5.0.0(12)）

项目不依赖第三方库，只使用 C++17 标准库和平台 API。

### macOS

Apple Silicon：

```bash
git clone https://github.com/ddYIbb/CoherencyLatency-MultiPlatform.git
cd CoherencyLatency-MultiPlatform

cmake -S . -B build-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0
cmake --build build-arm64 --config Release -j
```

Intel 改用 `x86_64` 和部署目标 `10.7`：

```bash
cmake -S . -B build-x86_64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=10.7
cmake --build build-x86_64 --config Release -j
```

要生成 Release 中的通用可执行文件，先分别完成两次构建，再合并：

```bash
lipo -create build-x86_64/coherency_latency build-arm64/coherency_latency \
  -output CoherencyLatency
```

`bash scripts/build.sh` 会用相同的 CMake 参数构建 Apple Silicon 版本。图形界面版在 `gui/macos` 下用同一套 CMake 配置构建。

### Windows payload

在 `windows\src` 目录运行：

```bat
build.bat x86
build.bat x64
build.bat arm64
```

三个 payload 分别生成到 `windows/x86/CoherencyLatency.exe`、`windows/x64/CoherencyLatency.exe` 和 `windows/ARM64/CoherencyLatency.exe`。脚本使用 `/MT` 静态链接 CRT，x86/x64 目标为 Windows Vista SP2，ARM64 目标为 Windows 10。如果 Visual Studio 不在默认路径，请设置 `VSINSTALL` 环境变量指向安装目录。

### Windows 单文件启动器

`tools/launcher` 会把三个 payload 作为 RCDATA 资源嵌入。请务必先完成上面的三个 payload 构建，再配置启动器，因为资源编译器在配置阶段就要读取这些文件：

```bash
cmake -S tools/launcher -B tools/launcher/build -A Win32
cmake --build tools/launcher/build --config Release
```

产物是 `tools/launcher/build/CoherencyLatency.exe`。它刻意按 Win32（x86）编译，这样同一个文件能在所有 Windows 机器上运行：x86 和 x64 原生执行，ARM64 通过系统内置的模拟层运行。图形界面版在 `gui/windows` 下构建，再与 `tools/launcher-gui` 组合成单文件 exe。

### Android

命令行版（四个 ABI）：

```bash
cd android
python build_cli.py
python make-android-zip.py
```

图形界面 APK（同一个 APK 内含四个 ABI）：

```bash
cd android/app
python build_apk.py
```

`build_cli.py` 默认使用 `D:\ndk21\android-ndk-r21e`；`build_apk.py` 默认使用 `D:/AndroidTools` 下的 JDK 17 与 Android SDK，可通过 `JAVA_HOME`、`ANDROID_SDK_ROOT`、`ANDROID_NDK_ROOT` 覆盖。

### 鸿蒙

用 DevEco Studio 打开 `harmonyos/`，修改 `AppScope/app.json5` 里的 `bundleName`，配置签名后 Build。命令行构建：

```bash
export DEVECO_SDK_HOME="/path/to/DevEco Studio/sdk"
node "/path/to/DevEco Studio/tools/hvigor/bin/hvigorw.js" \
  --mode module -p product=default assembleHap --no-daemon
```

产物为 `harmonyos/entry/build/default/outputs/default/entry-default-unsigned.hap`。仓库不包含签名证书；签名和安装步骤见 [harmonyos/README.md](harmonyos/README.md)。

## 问题反馈与支持

**① 入口**：各平台能力不同——鸿蒙版在应用底部「关于 · 开源许可 · 隐私说明 · 问题反馈」里点「问题反馈」，可直接导出诊断报告；Windows / macOS（图形界面与命令行）和 Android（APK 与命令行）没有内置反馈入口，按本节清单把文件发邮件即可。各平台的具体操作见对应手册的「问题反馈与支持」小节。

**② 提交清单**：先完整跑完一轮测试；按对应平台手册的方式导出结果（鸿蒙版点「导出诊断报告」，其它平台导出 CSV）；把文件连同设备型号 / 系统版本 / 应用版本 / 问题现象 / 复现步骤一起发到 ddyibb@163.com，主题建议 `[CoherencyLatency] 设备型号 + 问题简述`。

**③ 处理流程**：收到后先核对文件是否完整（结构是否齐全、哪些字段缺失、断在哪里），再按固定字段表分流到绑核 / 预算 / 时钟 / 截断四类，然后回信给结论。时限：4 小时内首响、24 小时内给结论、48 小时内给根因或下一步方案。

**④ 隐私**：应用不联网、不上传，文件只在您点击导出时写入您选择的位置；您通过邮件主动发来的诊断报告只用于定位您反馈的问题。

## 第三方组件

无。项目只使用 C++17 标准库和平台 API（macOS 的 `pthread` 与 Mach API，Windows 的 Win32 API，鸿蒙的 pthread / libc / QoS API），编译和运行都不需要安装第三方库。

## 许可协议

MIT，详见 [LICENSE](LICENSE)。

本项目基于 CapFrameX 的 [MicroBenchX](https://github.com/CXWorld/MicroBenchX)（MIT 许可）修改而来，原版权声明 `Copyright (c) 2021 CapFrameX` 保留在 `LICENSE` 中。

本仓库只涉及 `CoherencyLatency`，不包含 `MicroBenchX.Ipc` 及其他 MicroBenchX 工具。