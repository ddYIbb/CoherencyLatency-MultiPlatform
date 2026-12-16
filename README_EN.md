# CoherencyLatency-MultiPlatform

[中文](README.md) | English

A multi-platform collection of ports of `CoherencyLatency`, the cache-coherency latency benchmark from [MicroBenchX v1.0.5](https://github.com/CXWorld/MicroBenchX), with one shared version number across four platforms: 1.1.1216.

- **macOS** — macOS 10.7 Lion or later (universal binary for Intel and Apple Silicon), CLI and AppKit GUI
- **Windows** — Windows Vista SP2 / 7 / 8 / 8.1 / 10 / 11 (x86 / x64 / ARM64), CLI and Win32 GUI
- **Android** — Android 4.1 (API 16) or later (four ABIs for the CLI build; one universal APK for the GUI build)
- **HarmonyOS** — HarmonyOS 5.0.0 (API 12) or later (arm64-v8a devices, x86_64 emulator); verified on phones, foldables, wide foldables, tri-folds, tablets, 2-in-1, foldable PCs, TV, car units, round watches and kids' watches (11 instances / 7 image classes); distributed only via HUAWEI AppGallery, with no file downloads of any kind (no zip / HAP)

Each platform keeps its own threading, affinity, timing and packaging implementation, but the measurement semantics, matrix layout, CSV format and statistic are identical everywhere. Releases archive Windows / macOS / Android build artefacts only; they are not a proof of cross-platform capability, and Release assets contain no HarmonyOS files. The HarmonyOS build is distributed only through HUAWEI AppGallery (https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency), with no zip / HAP download of any kind; the source is in the repository's harmonyos/ directory, and a locally built HAP must be signed following that directory's README.

The cross-platform lessons from the HarmonyOS port — verifying the actual landing CPU, reading topology dynamically without a model whitelist, result-driven UI and honest failure labelling — are written up in [移植经验与跨平台落点](docs/移植经验.md) (Chinese).

## Current version: 1.1.1216 (Release tag v1.1.1216)

Latest stable release: [Release tag v1.1.1216](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/tag/v1.1.1216), version 1.1.1216. The CLI, GUI and HarmonyOS builds share version 1.1.1216; `--version` and the About box both report `1.1.1216`.

**What is new in 1.1.1216 (one measurement definition for all four platforms; fixes and adaptations mainly in the HarmonyOS build)**:

- **Native abort hang fixed.** If Stop lands in the hand-off window where one measurement thread has finished while the other is still inside its measurement window, the old build blocked forever in `pthread_join` and the UI stayed on “Stopping…”. 1.1.1216 gives the native hand-off cell an abort exit and adds abort gates to the window wait, affinity retry and diagnostic repeat loops; repeated Stop tests after the fix all converged with no hangs. The watch run-time Stop button, which the automatic scroll used to push out of view, is now kept fully visible as well.
- **Form-factor coverage.** One HAP was verified on 11 instances / 7 image classes: phone, foldable (Mate X8), wide foldable (Pura X Max), tri-fold, tablet, 2-in-1, foldable PC, TV, car, round watch and kids' watch. This includes the round-watch lens layout sized by chord width, square matrix cells on the kids' watch, gesture-navigation-indicator avoidance on phones, system-bar and Dock avoidance in car units, the TV / car remote-control focus chain with scrollable dialogs, and no orientation lock in 2-in-1 freeform windows.
- **Results quantized to 0.25 ns (all four platforms).** From 1.1.1216 the final results on every platform are quantized to 0.25 ns and can only take the forms `50` / `50.25` / `50.5` / `50.75` (on HarmonyOS one native quantizer applies to the matrix, the CSV and the final values in the diagnostic report); the UI rounds once more to one decimal place and drops `.0` for integers (`50` / `50.3` / `50.5` / `50.8`). Raw samples are not quantized. On-screen cell text, heat colours and the colour-scale minimum / maximum all use the twice-quantized value (first quantized to 0.25 ns, then rounded to one decimal place, with integers shown without `.0`); exports (CSV / diagnostic report) are quantized once only (`50` / `50.25` / `50.5` / `50.75`).
- **“One round” aligned (all four platforms).** From 1.1.1216 every platform measures each ordered thread pair once: a single sweep of the whole matrix, 12 measurements for 4 threads, and both the completion and abort counts use that denominator (12/12). There is no whole-matrix two-pass sweep or per-cell minimum any more. On HarmonyOS, both directions are kept as independent measurements — no averaging, no mirroring; the inner “3 rounds · Bounce” setting is unchanged.
- **Diagnostic-mode progress.** The UI counts ordered thread pairs (N×(N−1), showing N/N when complete); with diagnostic mode on, the native side takes extra repeat samples per direction, so the log has about 3 `PAIRLAND` records per direction. The two are not the same counting unit. On the final build the UI progress matched the direction counts; the “too low” reading recorded for the earlier build was not reproduced.
- **One version number.** All four platforms are 1.1.1216; Android versionCode 10 and HarmonyOS source project versionCode 1000306.

**From 1.1.1216 all four platforms share one definition: measure each ordered thread pair once, then quantize the final value.** The whole matrix is swept once (4 threads = 12 pairs, completion and abort counts 12/12); the whole-matrix two-pass sweep and the per-cell minimum are gone. Final results are quantized to 0.25 ns and can only be `50` / `50.25` / `50.5` / `50.75`; the UI rounds the quantized value to one decimal place and drops `.0` for integers (`50` / `50.3` / `50.5` / `50.8`); raw samples are not quantized. The statistic is still the fastest hand-off, not an average. This applies identically to macOS, Windows, Android and HarmonyOS.

**Historical data (1.0.1209 and earlier only: whole-matrix two passes, per-cell minimum).** 1.0.1209 introduced the two-pass sweep and kept the smaller reading per cell. The 32-thread / 992-cell figures below were measured for that release; from 1.1.1216 all four platforms have dropped the two-pass minimum and use single-pass measurement plus quantization, so they are no longer the current definition:

| Metric (32 threads, 992 cells, repeated runs; 1.0.1209 and earlier, two-pass minimum) | 0.4 Beta (single pass) | 1.0.1209 (two passes, per-cell minimum) |
|---|---|---|
| Median per-cell relative spread | ≈ 7.0% | ≈ 3.9% (−44%) |
| Cells with > 20% spread | 17.1% | 9.4% |
| Worst-cell spread | 938% | 139% |
| Full-matrix time (1,000,000 iterations × 3 runs) | ≈ 6.6 min | ≈ 13.2 min |

From 1.1.1216 the four platforms are back to one pass per ordered thread pair: at 32 threads / 992 cells and 1,000,000 iterations × 3 runs, a full sweep takes about 6.6 minutes (no longer the ≈ 13.2 minutes of two passes). The GUI builds and the Android APK are fixed at 1,000,000 iterations × 3 runs; Stop interrupts at any point and keeps the cells already measured. Historically the two-pass minimum also lowered the numbers slightly (median ≈ −1.9%, mean ≈ −4.9%, about 29% of cells down by more than 5%) — that was the 1.0.1209 two-pass effect. 1.1.1216 measures each pair once and quantizes the final value to 0.25 ns, so results are not directly comparable with either 0.4 Beta or 1.0.1209; compare within the same version and parameters.

Other current behaviour (unchanged in 1.1.1216): the Windows GUI 32-thread matrix no longer produces random `N/A` cells; ARM platforms carry a timer-resolution guard (when the local clock ticks coarser than 10 ns the directional aggregate is skipped and only the window value is kept); x86/x86_64 builds do not split directions — a cell is half a round trip, so both triangles estimate the same quantity; the Android matrix uses the same per-cell heat fill as the other platforms; Windows and macOS hide row/column labels when cells get too small; the HarmonyOS build has been verified on 11 instances / 7 image classes and supports remote-control navigation; the Android GUI explains why a core pair cannot be pinned.

## System compatibility

None of the downloads requires installing any runtime — copy it over and it runs:

| Platform | Release asset | Minimum OS | Supported CPUs / instruction sets |
|---|---|---|---|
| macOS | `CoherencyLatency-macOS-v1.1.1216.zip` | Intel Mac: macOS 10.7 Lion (2011); Apple Silicon Mac: macOS 11.0 Big Sur (2020) | A single Universal 2 executable containing both x86_64 and arm64 slices (M1/M2/M3/M4), so old Intel and new Apple Silicon Macs need no version picking |
| macOS (GUI) | `CoherencyLatency-macOS-GUI-v1.1.1216.zip` | Intel Mac: macOS 10.10 Yosemite (2014); Apple Silicon Mac: macOS 11.0 | Native AppKit UI in the same Universal 2 binary (x86_64 + arm64), shipped as a double-clickable `.app` plus a standalone executable |
| Windows | `CoherencyLatency-Windows-v1.1.1216.exe` | x86 / x64: Windows Vista SP2 (2009); ARM64: Windows 10 | A single-file launcher that auto-matches x86, x64 and ARM64 payloads; the x86 payload targets the most basic 32-bit instruction set (not even SSE2 required), x64/ARM64 use their architectural baseline |
| Windows (GUI) | `CoherencyLatency-Windows-GUI-v1.1.1216.zip` | x86 / x64: Windows Vista SP2 (2009); ARM64: Windows 10 | Native Win32 UI that follows the system dark mode and accent colour; the same single-file launcher covers x86, x64 and ARM64 |
| Android (CLI) | `CoherencyLatency-Android-v1.1.1216.zip` | Android 4.1 (API 16) | Four standalone executables: arm64-v8a / armeabi-v7a / x86 / x86_64; run from Termux or `adb shell` |
| Android (GUI) | `CoherencyLatency-Android-UI-v1.1.1216.apk` | Android 4.1 (API 16) | One APK containing arm64-v8a, armeabi-v7a, x86 and x86_64 native libraries; versionCode 10; works on phones, tablets, round watches and Android TV |
| HarmonyOS | HUAWEI AppGallery (no HarmonyOS files in Release assets; no zip / HAP download) | HarmonyOS 5.0.0 (API 12) or later | arm64-v8a devices and the x86_64 emulator; covers phones, foldables, wide foldables, tri-folds, tablets, 2-in-1, foldable PCs, TV, car units, round watches and kids' watches (11 instances / 7 image classes verified); detects 2–20 logical threads dynamically |

Notes:

- **No instruction-set requirements.** The source is plain C++17 with no SSE/AVX/NEON intrinsics; atomics compile to each architecture's native atomic instructions, so any x86, x64 or ARM64 CPU can run it.
- **No runtimes to install.** The Windows build links the CRT statically; the macOS build depends only on the system-provided `/usr/lib/libSystem.B.dylib`.
- **How old systems are supported.** The macOS build avoids newer C++ runtime symbols and resolves the 10.10+ QoS API at runtime via `dlsym` (skipped on older systems). The Windows build links `SUBSYSTEM 6.0` and the CRT statically.
- **On ARM64 Windows** the launcher itself (x86) runs through the built-in emulation layer, while the embedded ARM64 payload executes natively.
- **Architecture-adaptive, no version picking.** One file covers two macOS architectures; one file covers three Windows architectures. `--version` and `--list` confirm that the program starts correctly on your machine.
- **HarmonyOS is distributed only via AppGallery.** The Release and product bundles ship no HarmonyOS files at all (no zip / HAP); install the official build from HUAWEI AppGallery (https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency), and the source is in the repository's harmonyos/ directory with signing steps in that directory's README.
- **HarmonyOS compatibility boundary.** Verified on nova 12 Ultra (ADA-AL10U, Kirin 9010L, 9 threads / 6 physical cores, HarmonyOS 7.0.0.111 / API 26). API 12+ arm64 devices usually install, but whether the vendor scheduler allows pinning must be confirmed on the device — pairs that cannot be pinned show `N/A`. HarmonyOS 4.x and earlier are Android-based - use the Android build (APK or CLI) there. HarmonyOS NEXT is arm64-v8a only: there is no 32-bit ABI, and this package ships arm64-v8a for devices plus x86_64 for the emulator. Untested newer models still need on-device confirmation of pinning.

> This is an unofficial port and is not affiliated with, or endorsed by, CapFrameX or CXWorld.

`CoherencyLatency` measures how long a cache line takes to move between two logical CPUs. Two worker threads repeatedly perform an atomic compare-and-swap on the same cache line (`bounce`), or write their own cache lines and then read the other's (`owned`). The program measures every ordered logical CPU pair and prints a semicolon-separated matrix.

## Download

Latest release: 1.1.1216 (Release tag [v1.1.1216](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/tag/v1.1.1216)) — one version number across macOS / Windows / Android / HarmonyOS, seven product assets plus `SHA256SUMS.txt` (Release assets contain no HarmonyOS files).

| Platform | Release asset |
|---|---|
| macOS | [CoherencyLatency-macOS-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-macOS-v1.1.1216.zip) |
| macOS (GUI) | [CoherencyLatency-macOS-GUI-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-macOS-GUI-v1.1.1216.zip) |
| Windows | [CoherencyLatency-Windows-v1.1.1216.exe](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Windows-v1.1.1216.exe) |
| Windows (GUI) | [CoherencyLatency-Windows-GUI-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Windows-GUI-v1.1.1216.zip) |
| Android (CLI) | [CoherencyLatency-Android-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Android-v1.1.1216.zip) |
| Android (GUI) | [CoherencyLatency-Android-UI-v1.1.1216.apk](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-Android-UI-v1.1.1216.apk) |
| HarmonyOS | [HUAWEI AppGallery (no HarmonyOS files; no file downloads of any kind)](https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency) |
| All products | [CoherencyLatency-QuanBuChengPin-v1.1.1216.zip](https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/releases/download/v1.1.1216/CoherencyLatency-QuanBuChengPin-v1.1.1216.zip) |

The macOS download is a zip containing a native executable. If Gatekeeper blocks the first launch, right-click the file and choose **Open**, or run `xattr -dr com.apple.quarantine CoherencyLatency`.

The Windows download is a single `.exe`: it runs the native payload matching the current Windows installation and deletes the temporary extracted file afterwards. Nothing is installed and nothing is written to the registry; the CRT is linked statically, so no Visual C++ runtime is needed. Windows Defender may scan the freshly downloaded exe for a few seconds to tens of seconds on first launch.

The Android CLI build is a zip with four ABI executables for Termux or `adb shell`; the GUI build is a single APK for phones, tablets, round watches and Android TV. Both support Android 4.1 (API 16) and later.

HarmonyOS is not distributed as a zip or HAP, and Release assets contain no HarmonyOS files: install the official build from HUAWEI AppGallery (https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency). The source is in the repository's `harmonyos/` directory (https://github.com/ddYIbb/CoherencyLatency-MultiPlatform/tree/main/harmonyos), and signing steps are in that directory's README.

Windows and macOS additionally get a **GUI build**: the same measurement core with an interface written natively for each system (Win32 controls and the system accent colour on Windows, AppKit controls on macOS). The window is compact and vertical by default; Start measures every logical thread, the matrix is heat-coloured by latency, and the CSV is saved automatically to Documents/CoherencyLatency. Details: [中文 GUI 手册](docs/GUI-使用说明.md) / [PDF](docs/GUI-使用说明.pdf).

Chinese manuals ship with every asset; the repository also carries them: [macOS 使用手册](docs/使用手册.md) ([PDF](docs/使用手册.pdf)), [Windows 使用说明](docs/Windows-使用说明.md), [桌面图形界面使用说明](docs/GUI-使用说明.md) ([PDF](docs/GUI-使用说明.pdf)), [Android 命令行使用手册](android/docs/使用手册.md) ([PDF](android/docs/使用手册.pdf)), [Android APK 使用说明](android/docs/APK使用说明.md) ([PDF](android/docs/APK使用说明.pdf)), [HarmonyOS 使用手册](harmonyos/docs/使用手册.md) ([PDF](harmonyos/docs/使用手册.pdf)).

## Known limitations

- **Cores parked by the system on Android.** Vendor power management (`core_ctl`) removes some cores from the schedulable set, so `sched_setaffinity` returns `EINVAL` and those pairs cannot be measured; they show `N/A` with the legend “N/A = 系统为省电暂停了该核心，无法绑定测量” (the system parked this core for power saving). Example: on a Xiaomi Pad 6 Pro (SM8475 / HyperOS), cpu5 and cpu6 are parked, which affects 14 of 56 pairs (25%). This is a system policy, not a program defect; the program deliberately does not try to wake the cluster by feeding it threads, because that would pollute the measurement.
- **No hard pinning on macOS.** The program asks for a best-effort QoS hint, but the scheduler may still migrate threads between performance and efficiency cores. Matrix indices are logical slots, not verified physical core numbers, so macOS never reports `N/A`.
- **ARM timer-resolution guard.** When the local clock ticks coarser than 10 ns (some ARM platforms), the directional aggregate is skipped and only the measured window value is kept, so that a low-resolution timer cannot miscompute SMT-sibling pairs. x86/x86_64 builds do not split directions at all: per-core RDTSC cannot be trusted across cores, so a cell is half a round trip and the two triangles estimate the same quantity, their difference being only measurement noise.
- **Result definition change in 1.1.1216.** All four platforms measure each ordered thread pair once and quantize the final value to 0.25 ns (the UI then rounds to one decimal place). The 1.0.1209 two-pass minimum is gone, and the runtime is no longer doubled; see “Current version” above.

## Relationship to the original

This is a port, not a small patch. The benchmark idea, the `bounce` / `owned` modes, the all-to-all matrix and the semicolon-separated CSV format come from CapFrameX's [MicroBenchX](https://github.com/CXWorld/MicroBenchX) (MIT). The threading, affinity, timing and packaging layers were rewritten per platform.

| | [MicroBenchX CoherencyLatency](https://github.com/CXWorld/MicroBenchX) | CoherencyLatency-MultiPlatform (this repository) |
|---|---|---|
| Platforms | Windows (official v1.0.5 release) | macOS, Windows, Android, HarmonyOS |
| Timing | `QueryPerformanceCounter` | `mach_absolute_time` on macOS, `QueryPerformanceCounter` on Windows, `clock_gettime(CLOCK_MONOTONIC)` on Android and HarmonyOS |
| CPU affinity | Windows thread affinity | `SetThreadAffinityMask` plus a `GetCurrentProcessorNumber` check on Windows; `sched_setaffinity` plus a `sched_getcpu` check on Android; `sched_setaffinity` plus `sched_getcpu` on HarmonyOS, showing `N/A` when pinning fails; best-effort QoS hints on macOS |
| Threads | Two new threads per run | Two threads per pair, reused across runs |
| Matrix memory | O(n² × runs) sample buffer | O(n²) matrix, online minimum, stack-allocated cache-line cells |
| Statistic | Fastest run per pair | Fastest run per pair; from 1.1.1216 all four platforms measure each ordered thread pair once and quantize the final result to 0.25 ns |
| Build | Visual Studio solution | CMake for macOS, MSVC batch scripts for Windows, NDK r21e clang scripts for Android, DevEco Studio / hvigor for HarmonyOS |

## What this port adds

**Native macOS build.** The timing layer uses `mach_absolute_time`, which works back to macOS 10.7, instead of newer `std::chrono` symbols. The shipped executable runs on old and new Macs.

**Windows single-file launcher.** The launcher embeds the Windows native payloads as resources, extracts the one matching the current system to a temporary file, runs it, and deletes it afterwards. That is why a single executable is enough.

**Native Android port.** The CLI build is cross-compiled with NDK r21e into four ABIs (arm64-v8a, armeabi-v7a, x86, x86_64), with 32-bit builds targeting Android 4.1 (API 16); the GUI build is one APK carrying all four native libraries and adapting to phones, tablets, round watches and Android TV. Android also pins with `sched_setaffinity` and verifies with `sched_getcpu`, reporting `N/A` when a pair cannot be pinned.

**Native HarmonyOS port.** The measurement core is a C++ NAPI module and the UI is ArkTS. At startup it probes pinnable logical threads and builds a dynamic 2–20 N×N matrix; SMT, cluster and top-performance cores are read from sysfs without a model whitelist; pairs that fail to pin or that migrate during measurement show `N/A`. Release assets contain no HarmonyOS files at all (no HAP or source zip); the official build is distributed through HUAWEI AppGallery (https://appgallery.huawei.com/app/detail?id=com.ddyibb.coherencylatency), the source is in the repository's harmonyos/ directory, and locally built HAPs must be signed following that directory's README. From 1.1.1216 all four platforms measure each ordered pair once and quantize final latencies to 0.25 ns (the UI shows them to one decimal place without a trailing `.0` on integers); on HarmonyOS the native abort hang is fixed.

**Fixed minimum statistic.** The original source contains a stray semicolon in the minimum-selection loop, which makes the reported value the last run instead of the fastest one. This port takes the minimum across all runs.

**Stability mechanism, historical (1.0.1209 → 1.1.1216).** 1.0.1209 introduced a whole-matrix two-pass sweep that kept the smaller value per cell to suppress run-to-run jumps. From 1.1.1216 all four platforms have dropped that two-pass minimum: every ordered thread pair is measured once, the final result is quantized to 0.25 ns, the UI rounds it to one decimal place, and raw samples stay unquantized.

**Lower runtime overhead.** Each core pair creates two threads once and reuses them for every run through a per-round start gate, so thread creation and destruction stay out of the measurement. Timing uses integer high-resolution clocks (`QueryPerformanceCounter` on Windows, `mach_absolute_time` on macOS) instead of millisecond `ftime`.

**Lower memory use.** The matrix is stored as one O(n²) float array. Each pair's minimum is updated online while runs execute, so no O(n² × runs) sample buffer is allocated; each pair's two cache-line cells live on the stack.

**Alignment of measured numbers with the original.** The optimisations reduce sweep time and memory use only; they do not change the per-operation latency being measured. In cross-checks on the same machine (4 slots, 1,000,000 iterations per run, 10 runs), this port and a rebuilt original stayed within 0.1–2.4 ns per cell, which is environment noise (thread migration between processor groups can shift ±2–3 ns). The small differences come from two deliberate fixes: taking the minimum over all runs (the original reported the last run because of the semicolon) and using a high-resolution clock (the original used millisecond `ftime`). Expect single-digit-nanosecond jitter rather than a systematic bias.

**Preserved command line and output.** The original modes, option names, all-to-all matrix and semicolon-separated CSV output are preserved, so existing scripts keep working with the same options and the default `core_latencies_<time>.csv` file name.

**macOS scheduling caveat.** macOS does not allow hard CPU pinning. The port asks for a best-effort affinity/QoS hint, but the scheduler can still migrate threads between performance and efficiency cores. Matrix indices are logical slots, not verified physical core numbers.

**Unpinned pairs are reported as N/A.** On Windows each worker verifies its placement with `GetCurrentProcessorNumber()` after `SetThreadAffinityMask`. If the system refuses the pin (processor-group limits, virtual machines, containers, cores saturated by other programs, vendor power management) or the thread does not land on the requested core, that cell is written as `N/A` and a warning is printed at the end of the run, rather than reporting a number measured on the wrong core. The CSV contains the same `N/A`, so unusable cells are visible at a glance. macOS has no hard pinning and therefore never reports `N/A`.

## Command line

| Option | Meaning |
|---|---|
| `-i, --iterations N` | Successful lock operations per thread. Default: 1000000. |
| `-r, --runs N` | Samples per ordered CPU pair. Default: 10. |
| `-m, --mode MODE` | `bounce` (same cache line, default) or `owned` (separate lines). |
| `--cpus N` | Use at most N logical slots. Default: all logical CPUs. |
| `--perf-only` | On supported Macs, limit logical slots to the detectable performance-core count. |
| `--csv PATH` | CSV output path. Default: `core_latencies_<time>.csv` in the current directory. |
| `-y, --yes` | Do not wait for Enter before and after the test. |
| `--no-progress` | Disable the progress bar. |
| `--no-affinity` | Disable the best-effort affinity/QoS hint. |
| `--list` | Print CPU information and exit. |
| `-h, --help` | Show help. |
| `--version` | Show version. |

All four platforms measure each ordered thread pair once (one sweep of the whole matrix); `--runs` only sets the number of sampling rounds per pair and does not change the number of passes. Example:

```text
./CoherencyLatency --cpus 8 --iterations 1000000 --runs 10 --mode bounce --yes
```

The resulting CSV uses semicolons as separators and contains one row and one column per logical CPU slot.

## Building

Requirements:

- macOS 10.7 Lion or later
- Xcode Command Line Tools
- CMake 3.20 or newer
- For Windows: Visual Studio 2022 or newer with the **Desktop development with C++** workload, plus CMake 3.20 or newer for the launcher
- For Android: NDK r21e, Android SDK build-tools 31.0.0, platforms/android-31 and JDK 17
- For HarmonyOS: DevEco Studio 5.0 or newer with HarmonyOS SDK API 12+ (the project uses compatibleSdkVersion 5.0.0(12))

No third-party libraries are needed; the project uses only the C++17 standard library and platform APIs.

### macOS

For Apple Silicon:

```bash
git clone https://github.com/ddYIbb/CoherencyLatency-MultiPlatform.git
cd CoherencyLatency-MultiPlatform

cmake -S . -B build-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0
cmake --build build-arm64 --config Release -j
```

For Intel, use `x86_64` and deployment target `10.7`:

```bash
cmake -S . -B build-x86_64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=10.7
cmake --build build-x86_64 --config Release -j
```

To produce the universal binary shipped in Releases, build both configurations and combine them:

```bash
lipo -create build-x86_64/coherency_latency build-arm64/coherency_latency \
  -output CoherencyLatency
```

`bash scripts/build.sh` builds the Apple Silicon configuration with the same CMake flags. The GUI lives in `gui/macos` and uses the same CMake setup.

### Windows payloads

From `windows\src`, run:

```bat
build.bat x86
build.bat x64
build.bat arm64
```

The three payloads are written to `windows/x86/CoherencyLatency.exe`, `windows/x64/CoherencyLatency.exe` and `windows/ARM64/CoherencyLatency.exe`. The scripts link the CRT statically with `/MT`, target Windows Vista SP2 for x86/x64 and Windows 10 for ARM64. If Visual Studio is not in the default location, point the `VSINSTALL` environment variable at the installation.

### Windows launcher

`tools/launcher` embeds the three payloads as RCDATA resources. Configure it only after all three payloads above have been built, because the resource compiler reads them at configure time:

```bash
cmake -S tools/launcher -B tools/launcher/build -A Win32
cmake --build tools/launcher/build --config Release
```

If the Visual Studio generator cannot find the compiler, use Ninja from a Visual Studio Developer Command Prompt instead:

```bash
cmake -S tools/launcher -B tools/launcher/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build tools/launcher/build
```

The result is `tools/launcher/build/CoherencyLatency.exe`, deliberately built as Win32 so the same file runs on every Windows machine: x86 and x64 natively, ARM64 through the built-in emulation layer. The GUI is built under `gui/windows` and folded into a single-file exe with `tools/launcher-gui`.

### Android

CLI build (four ABIs):

```bash
cd android
python build_cli.py
python make-android-zip.py
```

GUI APK (the same four ABIs in one APK):

```bash
cd android/app
python build_apk.py
```

`build_cli.py` defaults to `D:\ndk21\android-ndk-r21e`; `build_apk.py` defaults to the JDK 17 and Android SDK under `D:/AndroidTools`, overridable with `JAVA_HOME`, `ANDROID_SDK_ROOT` and `ANDROID_NDK_ROOT`.

### HarmonyOS

Open `harmonyos/` in DevEco Studio, change `bundleName` in `AppScope/app.json5`, configure signing and build. Command-line build:

```bash
export DEVECO_SDK_HOME="/path/to/DevEco Studio/sdk"
node "/path/to/DevEco Studio/tools/hvigor/bin/hvigorw.js" \
  --mode module -p product=default assembleHap --no-daemon
```

The output is `harmonyos/entry/build/default/outputs/default/entry-default-unsigned.hap`. The repository contains no signing certificate; signing and installation steps are in [harmonyos/README.md](harmonyos/README.md).

## 问题反馈与支持

**Entry**: capabilities differ by platform. On HarmonyOS the footer reads "About · Open-source licences · Privacy · Feedback"; tap the last item to open the feedback sheet, which exports a diagnostic report. Windows / macOS (GUI and command line) and Android (APK and command line) have no in-app entry, so send the files by e-mail as described below. Per-platform steps are in the "问题反馈与支持" section of each platform manual.

**What to send**: run one complete pass first; export results the way your platform manual describes (HarmonyOS: "Export diagnostic report"; other platforms: export the CSV); attach the files together with device model / OS version / app version / symptom / reproduction steps to ddyibb@163.com, subject `[CoherencyLatency] <device model> + <one-line summary>`.

**How we handle it**: we first check the file for completeness (structure present, missing fields, where it breaks off), then triage against a fixed field table (affinity / budget / clock / truncation) and reply with a conclusion. Response times: first reply within 4 hours, conclusion within 24 hours, root cause or next-step plan within 48 hours.

**Privacy**: the app has no network access and uploads nothing; files are written only where you choose when you click export. Diagnostic reports you send us by e-mail are used only to diagnose the issue you reported.

## Third-party components

None. The port uses only the C++17 standard library and the platform APIs (`pthread` and Mach on macOS, Win32 on Windows, pthread / libc / QoS APIs on HarmonyOS), so building and running need no third-party packages.

## Licence

MIT — see [LICENSE](LICENSE).

Based on [MicroBenchX](https://github.com/CXWorld/MicroBenchX) by CapFrameX, licensed under the MIT Licence. The original copyright notice `Copyright (c) 2021 CapFrameX` is kept in `LICENSE`.

This repository covers `CoherencyLatency` only; `MicroBenchX.Ipc` and the other MicroBenchX tools are out of scope.