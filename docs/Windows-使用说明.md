# CoherencyLatency Windows 使用手册（命令行版）

**版本：** 1.1.1216（Release v1.1.1216，基于 CapFrameX MicroBenchX 1.0.5）  
**适用平台：** Windows Vista SP2 / 7 / 8 / 8.1 / 10 / 11；x86 与 x64 最低 Vista SP2，ARM64 需 Windows 10。单文件启动器自动匹配当前系统，不需要安装运行库。

> **关于 `N/A`**：Windows 版会真正把线程绑定到指定的逻辑处理器，并在绑定后复核；系统拒绝绑定、线程没有落到请求的核心时，该格写 `N/A`。`N/A` 表示“这一格没有可信的数字”，不是 0。相对地，macOS 版没有硬绑定能力，不会出现 `N/A`，两边的输出不能混用同一套判读规则（见 macOS 使用手册）。

## 1. 文件说明

Release 中的 `CoherencyLatency-Windows-v1.1.1216.exe` 是一个单文件启动器（796,672 字节）。内部嵌入了三份原生程序，启动时按当前系统自动选择对应版本，释放到临时目录运行，退出后自动删除临时文件。

| 内嵌 payload | 适用系统 | 最低系统 |
| --- | --- | --- |
| x86 | 32 位 Windows | Vista SP2 |
| x64 | 64 位 Windows | Vista SP2 |
| ARM64 | Windows on ARM | Windows 10 |

- 不需要安装，不写注册表。
- 内嵌程序都静态链接 CRT，不需要另行安装 Visual C++ 运行库。
- 自动适配当前 Windows 系统，不需要手动选择版本。
- 不依赖任何 CPU 扩展指令集。

SHA-256（Release 中的 `CoherencyLatency-Windows-v1.1.1216.exe`）：

```text
d01e632c4801359b7f22497a64b31cb225ee4d034fc0a7cbd966c4f28a566ccb
```

官方 Release 另附 `SHA256SUMS.txt`，下载后应与之核对。

## 2. 首次运行

### 2.1 放到本地目录

把 exe 复制到一个可写的目录，例如：

```text
D:\Tools\CoherencyLatency\
```

不要直接在压缩包里运行，也不要放在需要管理员权限才能写入的目录（CSV 默认写在当前工作目录）。

### 2.2 先检查程序

打开“命令提示符”或 PowerShell，切换到该目录后执行：

```bat
CoherencyLatency-Windows-v1.1.1216.exe --list
```

应看到 `CoherencyLatency 1.1.1216` 和 CPU 信息。`--list` 只打印信息，不运行测试。

### 2.3 Defender 与 SmartScreen

首次运行新下载的 exe 时，Windows Defender 或 SmartScreen 可能先扫描整个文件，启动会慢几秒到几十秒；扫描结果缓存后，后续启动恢复正常。

如果出现“Windows 已保护你的电脑”（SmartScreen）拦截：点击“更多信息”，再点“仍要运行”。如果文件被 Defender 直接隔离，请在“病毒和威胁防护 → 保护历史记录”里恢复并允许。

## 3. 启动方式

推荐在“命令提示符”或 PowerShell 中带参数运行。双击 exe 不带参数，等于直接跑默认测试；程序在测试前后会等待回车（`-y` 可跳过），不会一闪而过。

> 标准测试在核心数较多的机器上会运行很久。1.1.1216 起整轮采样完整执行两遍（见 4.7、8.1），耗时约为单遍的 2 倍。第一次使用建议先运行下面的“快速测试”。

## 4. 命令行使用

### 4.1 查看 CPU

```bat
CoherencyLatency-Windows-v1.1.1216.exe --list
```

### 4.2 快速测试

```bat
CoherencyLatency-Windows-v1.1.1216.exe --yes --cpus 4 --iterations 100000 --runs 3
```

只使用 4 个逻辑槽位，适合先确认程序能运行和观察大致延迟。

### 4.3 标准测试

```bat
CoherencyLatency-Windows-v1.1.1216.exe --yes
```

默认参数是每个线程 1,000,000 次操作、每个核心对 10 runs。1.1.1216 起整轮矩阵完整跑两遍并逐格取较小值，默认测试的耗时约为同等单遍采样的 2 倍；核心数越多，耗时增长越快。可以随时按 `Ctrl+C` 中断。

### 4.4 owned 模式

```bat
CoherencyLatency-Windows-v1.1.1216.exe --yes --mode owned --cpus 2 --iterations 100000 --runs 3
```

`bounce` 模式让两个线程竞争同一条 cache line；`owned` 模式让两个线程各自写自己的 cache line，再读取对方的 line。两种模式都会完整执行两遍采样。

### 4.5 指定 CSV 路径

```bat
CoherencyLatency-Windows-v1.1.1216.exe --yes --csv result.csv
```

不指定时，默认写入当前目录的：

```text
core_latencies_YYYYMMDD_HHMMSS.csv
```

### 4.6 兼容原版位置参数

```bat
CoherencyLatency-Windows-v1.1.1216.exe 1000000 bounce
CoherencyLatency-Windows-v1.1.1216.exe 1000000 owned
```

### 4.7 双遍测量（1.1.1216 起）

1.1.1216 的稳定性机制是“双遍测量、逐格取较小值”：整个矩阵完整跑两遍，每一遍都是完整采样（按 `--iterations` 与 `--runs` 跑满所有有序核心对），两遍各自独立采样，然后逐格取两遍中较小的读数作为最终结果。命令行版同样如此，`--runs` 只决定每一遍内部的轮数，两遍都按这个轮数执行。

- 单格结果是两次独立测量中较快的那次，不是两次的平均。
- 总耗时约为单遍的 2 倍；固定 `--iterations` 时，耗时随 `--runs` 近似成比例增长，减小 `--runs` 会同时缩短两遍的时间（详见 8.1）。
- 逐格离散度明显下降（32 线程 992 格，多次重复实测）：

| 指标 | 之前（单遍） | 1.1.1216（双遍） |
| --- | --- | --- |
| 逐格相对离散度中位数 | 约 7.0% | 约 3.9% |
| 离散度 > 20% 的格子 | 17.1% | 9.4% |
| 最差的格子 | 938% | 139% |

- 副作用：逐格取小会让数值整体略降（中位数约 −1.9%、均值约 −4.9%），因此 1.1.1216 的数据与 0.4 Beta 之前的数据不完全可比。

## 5. 输出格式

### 5.1 终端显示

终端输出是逗号分隔的矩阵，对角线为 `x`，绑核失败的格子为 `N/A`：

```text
x,22.376751,N/A
22.376751,x,18.902114
N/A,18.902114,x
```

### 5.2 CSV 文件

CSV 与原版 MicroBenchX 1.0.5 一致：

- 文件名：`core_latencies_YYYYMMDD_HHMMSS.csv`（可用 `--csv` 指定）
- 分隔符：分号 `;`
- 第一行：`;Core 0;Core 1;...`
- 每一行：`Core i;值;值;...`
- 对角线：`x`
- 绑核失败的格子：`N/A`
- 数值按原版 `defaultfloat` 精度 6 输出
- 单位：ns/op

原版输出的是 **CSV，不是 XLSX**。CSV 可以直接用 Excel 或 Numbers 打开，也可以在 Excel 中另存为 `.xlsx`；程序本身不生成 xlsx。Excel 会把 `N/A` 当作文本显示，这是预期行为。

## 6. 参数表

| 参数 | 说明 |
| --- | --- |
| `-i, --iterations N` | 每个线程的成功操作次数，默认 1,000,000 |
| `-r, --runs N` | 每个核心对的采样次数，默认 10；双遍测量会对两遍各执行同样的次数 |
| `-m, --mode MODE` | 测试模式：`bounce`（默认）或 `owned` |
| `--cpus N` | 最多使用 N 个逻辑槽位；默认使用全部逻辑 CPU |
| `--perf-only` | 仅在 macOS 上限制逻辑槽位；Windows 版无影响 |
| `--csv PATH` | 指定 CSV 输出路径 |
| `-y, --yes` | 跳过测试前后的 Enter 提示 |
| `--no-progress` | 禁用进度条 |
| `--no-affinity` | 关闭线程亲和性设置；关闭后线程完全交给调度器 |
| `--list` | 打印 CPU 信息后退出 |
| `-h, --help` | 显示帮助 |
| `--version` | 显示版本（当前为 1.1.1216） |

> 测量时建议保持默认（开启亲和性）。`--no-affinity` 只用于排查“是不是绑定本身影响了结果”，此时矩阵下标只是逻辑槽位，不能解释为“已锁定到某个逻辑处理器”。

## 7. 结果解读与限制

### 7.1 绑核与 N/A

Windows 版用 `SetThreadAffinityMask` 把每个工作线程绑定到矩阵对应的逻辑处理器，绑定后调用 `GetCurrentProcessorNumber()` 复核线程实际落在哪个核心上。如果系统拒绝这次绑定，或者线程没有落到请求的核心，这一对核心的格子写成 `N/A`；程序结束时在终端打印一条警告，说明有多少对未能绑定：

```text
Warning: 10 core pair(s) could not be pinned to the requested processors; those cells are N/A.
```

出现 `N/A` 的典型情况：

- 程序被限制在部分处理器上运行：处理器组（超过 64 个逻辑处理器的机器）、`start /affinity` 启动、任务管理器里设置了“相关性”、虚拟机或容器的 CPU 配额。
- 某些逻辑处理器被系统或驱动占用，线程无法落上去。
- Windows on ARM 或大小核机器上，调度器把线程留在了别的核上。

`N/A` 的含义是“这一格没有可信的数字”，不是“延迟为 0”，也不代表线程没有运行。想拿到完整矩阵，可以放开处理器限制（去掉 `start /affinity`、恢复相关性设置），或改用 `--cpus N` 缩小到实际可用的槽位后重跑。

### 7.2 数值口径

- 每个核心对的统计量是“最快的一次传递”（峰值基准），不是平均值；双遍是“两遍各自峰值中取更快的那个”，不做跨遍平均。
- 矩阵格 `[i][j]` 表示线程 i 交给线程 j 的延迟，对角线为 `x`，未测为 `·`，绑核失败为 `N/A`。
- 矩阵下标是逻辑处理器编号（逻辑槽位），不一定等于物理核心编号。
- 1.1.1216 的双遍取小会让数值整体略降（中位数约 −1.9%、均值约 −4.9%），与 0.4 Beta 之前的数据不完全可比；跨版本对比请保持同一版本、同一台机器、同一组参数。
- 每对线程的耗时会随 `--runs` 增大而增加，`--runs` 越大结果越稳定，但耗时也越长。

### 7.3 跨平台比较

- 不要把 Windows 与 macOS 的数值直接比较，平台和调度模型不同（macOS 只有尽力而为的 QoS 提示，没有硬绑定）。
- 建议连接电源、关闭其他负载、避免热降频后再测；笔记本在电池模式下可能被降频。
- ARM 平台（Windows on ARM）有计时分辨率护栏：本地定时器每跳超过 10 ns 时，程序只保留窗口内的实测值、不做方向聚合，避免用低分辨率定时器把相邻核对的延迟算错。x86/x64 上不做方向拆分：RDTSC 每核独立，两核各读自己的时钟无法还原单程延迟，单元格取「一次往返 / 2」，上下三角测的是同一个往返量、差异仅为独立测量噪声（ARM64 仍按单方向测量）。

## 8. 性能与内存

在保持命令行参数、采样次数、统计口径和输出格式不变的前提下，实现上做了以下处理：

- **线程只创建一次**：每个核心对只创建两个工作线程，用逐轮的启动闸门复用它们跑完所有 run 和两遍采样；线程创建和销毁的开销不进入测量窗口。
- **计时改成整数高精度时钟**：使用 `QueryPerformanceCounter`（频率只查一次），换算全程整数运算；不再使用毫秒精度的 `ftime`，短测试的时间分辨率不再受 1 ms 限制。
- **矩阵内存由 O(n² × runs) 降到 O(n²)**：每得到一个样本就与当前最小值比较并保留较小者，只保留最终的 n × n 最小延迟矩阵，不再保存每个核心对、每次 run 的原始样本。以 32 个逻辑槽位为例，矩阵固定为 4 KB（32 × 32 × 4 字节），并且不随 `--runs` 或测量遍数增长。
- **没有堆分配**：采样用的 cache-line 单元改为栈上对象，`bounce` 和 `owned` 两种模式都不再使用 `new`/`make_unique`，整个程序没有显式的动态内存分配。
- **进度条更跟手**：每完成一个核心对就重绘一次，不会跑完一整行才刷新（核心多时不会长时间停在 `[>] 0 %`）。
- **输出完全不变**：CSV 的列顺序、对角线 `x`、6 位有效数字精度与原版一致；双遍只改变保留哪个值，不改变格式。

### 8.1 耗时

双遍测量是 1.1.1216 的主要代价，整轮耗时约为单遍的 2 倍：

- 32 线程（992 格）、1,000,000 次迭代 × 3 轮的采样量下，单遍全矩阵约 6.6 分钟，双遍约 13.2 分钟。
- 命令行版的采样量由 `--iterations` 和 `--runs` 决定（`--runs` 默认 10，即每个核心对每遍 10 轮），两遍都按这一采样量执行，所以总耗时随 `--runs` 近似成比例增长，机器不同会有差异。
- 内存不随遍数或 `--runs` 增长：矩阵始终只有 n × n 个最小值（32 槽位为 4 KB），程序常驻内存只有几 MB。
- 测试过程中随时可以按 `Ctrl+C` 中断；减小 `--cpus`、`--runs` 或 `--iterations` 会直接缩短耗时。

## 9. 常见问题

### SmartScreen 拦截，提示“Windows 已保护你的电脑”

点击“更多信息 → 仍要运行”。单文件启动器未做代码签名，这是 SmartScreen 对新下载文件的常规提示。

### 首次启动很慢

Defender 正在扫描整个启动器和内嵌 payload，等扫描完成即可；之后启动会恢复正常。可以把所在目录加入 Defender 排除项。

### 提示“缺少 VCRUNTIME140.dll”

正常情况不会出现，内嵌程序都静态链接 CRT。若出现，说明文件被替换或损坏，请重新下载并与 `SHA256SUMS.txt` 核对。

### 矩阵里出现大量 N/A

先确认没有被 `start /affinity`、任务管理器“相关性”、虚拟机 CPU 配额限制。仍无法绑定时，用 `--cpus N` 缩小到实际可用的槽位重跑。原因清单见 7.1。

### 测试运行太久

按 `Ctrl+C` 中断，改用：

```bat
CoherencyLatency-Windows-v1.1.1216.exe --yes --cpus 4 --iterations 100000 --runs 3
```

1.1.1216 起默认测试会跑两遍，耗时约为单遍的 2 倍（见 8.1）；把 `--runs` 或 `--cpus` 调小可以直接缩短。

### 数值比以前的版本低

1.1.1216 采用双遍取小，逐格数值会整体略降（中位数约 −1.9%、均值约 −4.9%），同时逐格离散度明显下降。这是机制变化，不是测量失败。要和旧数据对比，请用同一版本、同一台机器、同一组参数重新测量。

### 想确认文件没有损坏

```bat
certutil -hashfile CoherencyLatency-Windows-v1.1.1216.exe SHA256
```

把输出与上面的 SHA-256 或 Release 中的 `SHA256SUMS.txt` 比较。文件大小应为 796,672 字节。

## 10. 卸载

直接删除 exe 即可。程序不写注册表、不装后台服务、不在系统目录留下文件；运行时释放的 payload 在退出后自动删除，CSV 默认写在当前工作目录。

## 11. 源码构建

- 仓库：https://github.com/ddYIbb/CoherencyLatency-MultiPlatform（MIT 许可，基于 CapFrameX MicroBenchX 1.0.5）
- 发布页（各平台安装包与 `SHA256SUMS.txt`）：https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/tag/v1.1.1216

源码和构建脚本说明见仓库中的 `windows/README.md`。流程分两步。

1）在 `windows/src` 下用 `build.bat` 生成三个 payload：

```bat
build.bat x86
build.bat x64
build.bat arm64
```

2）在仓库根目录构建单文件启动器：

```bat
cmake -S tools/launcher -B tools/launcher/build -A Win32
cmake --build tools/launcher/build --config Release
```

如果 CMake 的 Visual Studio 生成器找不到编译器，可以在 Visual Studio 开发者命令提示符中改用 Ninja：

```bat
cmake -S tools/launcher -B tools/launcher/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build tools/launcher/build
```

生成的 `tools/launcher/build/CoherencyLatency.exe` 就是单文件启动器；把三个 payload 嵌入后即为 Release 中的可执行文件。

## 问题反馈与支持

**① 入口**：命令行版没有应用内反馈入口，也没有诊断报告；反馈时请按下面的清单把 CSV 与终端输出发邮件。

**② 提交清单**：先完整跑完一轮（1.1.1216 默认跑两遍）；用 `--csv result.csv` 指定输出路径（不指定时写入当前目录的 `core_latencies_YYYYMMDD_HHMMSS.csv`），也可以把终端打印的矩阵另存为文本；把文件连同设备型号 / 系统版本 / 程序版本（`CoherencyLatency-Windows-v1.1.1216.exe`）/ 问题现象 / 复现步骤一起发到 ddyibb@163.com，主题建议 `[CoherencyLatency] 设备型号 + 问题简述`。

**③ 处理流程**：收到后先核对矩阵是否完整（行列数与线程数是否对得上、哪些格是 N/A、耗时是否异常），再按绑核 / 预算 / 时钟 / 截断四类分流，然后回信给结论；需要复测时会说明要改的参数。时限：4 小时内首响、24 小时内给结论、48 小时内给根因或下一步方案。

**④ 隐私**：程序不联网、不上传，CSV 只写在你用 `--csv` 指定的路径，不指定时写在当前工作目录。