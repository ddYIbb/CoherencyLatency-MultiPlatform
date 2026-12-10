import { pasteboard, batteryInfo, thermal } from '@kit.BasicServicesKit';
import { deviceInfo as sysDeviceInfo } from '@kit.BasicServicesKit';
import { window, display, LengthMetrics, ColorMetrics, promptAction } from '@kit.ArkUI';
import { i18n } from '@kit.LocalizationKit';
import { displaySync } from '@kit.ArkGraphics2D';
import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { common, ConfigurationConstant, bundleManager } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import {
  version as benchVersion,
  deviceInfo as benchDeviceInfo,
  start as benchStart,
  poll as benchPoll,
  matrix as benchMatrix,
  csv as benchCsv,
  abort as benchAbort,
  probeThreads as benchProbeThreads,
  coreTopology as benchCoreTopology,
  diagEnable as benchDiagEnable,
  diagReport as benchDiagReport,
  benchDiagSetAppInfo,
  benchQuality,
  PollResult
} from 'libclbench.so';

const DEFAULT_ITERATIONS: number = 1000000;
const DEFAULT_RUNS: number = 3;
const POLL_INTERVAL_MS: number = 120;
/** P10-D：诊断模式下测量期的环境采样间隔（5 s），只走 UI 定时器，不进原生计时窗口。 */
const DIAG_SAMPLE_INTERVAL_MS: number = 5000;

/** 反馈邮箱：与「隐私说明」公示的是同一个地址。应用不联网，只由用户手动用邮件发送。 */
const FEEDBACK_EMAIL: string = 'ddyibb@163.com';
/** 诊断文件顶层 schema 由原生库输出（cl-diag-3 起），这里不再改写；原值只记进 env.nativeSchema。env 段版本见下。 */
const ENV_SCHEMA: string = 'cl-env-1';

const BACKGROUND: string = '#F4F6F9';
const CARD: string = '#FFFFFF';
const TEXT_PRIMARY: string = '#101828';
const TEXT_SECONDARY: string = '#667085';
const TEXT_TERTIARY: string = '#98A2B3';
const ACCENT: string = '#2563EB';
const ACCENT_DARK: string = '#1E40AF';
const ACCENT_BORDER: string = '#BFD3FE';
const BORDER: string = '#E4E7EC';
const STOP_BACKGROUND: string = '#F2F4F7';

const STATE_IDLE: number = 0;
const STATE_RUNNING: number = 1;
const STATE_FINISHED: number = 2;
const STATE_ABORTED: number = 3;
const STATE_FAILED: number = 4;

/** benchQuality() 返回的 JSON：C++ 现版键名为 quality_flags/quality_note，兼容旧的 flags/note。 */
interface QualityReport {
  quality_flags?: number;
  quality_note?: string;
  flags?: number;
  note?: string;
}

/** P10-D：测量期的一次 batteryInfo 采样（tMs 相对本轮开始）。 */
interface DiagEnvSample {
  tMs: number;
  temperatureC: number | null;
  batterySOC: number | null;
  chargingStatus: number | null;
  pluggedType: number | null;
}

/** P10-D：env.samplesSummary，温度区间与充电状态变化次数。 */
interface DiagEnvSamplesSummary {
  count: number;
  minTempC: number | null;
  maxTempC: number | null;
  startTempC: number | null;
  endTempC: number | null;
  chargingChanges: number;
}

@Entry
@Component
struct Index {
  @State private logicalCores: number = 2;
  @State private coreIds: number[] = [];
  @State private cacheLine: number = 128;
  @State private abi: string = '';
  @State private n: number = 2;
  /** -1 未测，NaN 表示绑核失败 */
  @State private cells: number[] = [];
  @State private running: boolean = false;
  @State private donePairs: number = 0;
  @State private totalPairs: number = 0;
  @State private statusText: string = '就绪';
  @State private caption: string = '线程延迟矩阵 · ns/op';
  @State private savedMessage: string = ' ';
  /** 诊断模式：开启后原生侧逐格记录明细，测试略慢，但可导出离线定位用的报告。 */
  @State private diagMode: boolean = false;
  /** 结果质量提示（benchQuality 解析所得），空串表示不显示。 */
  @State private qualityText: string = '';
  @State private hasResult: boolean = false;
  @State private versionText: string = '';
  @State private physicalCount: number = 0;
  @State private smtText: string = '';
  @State private hasSmt: boolean = false;
  @State private darkMode: boolean = false;
  /** 系统颜色模式：0 深色 / 1 浅色 / -1 未设置。EntryAbility 写入 AppStorage，前台切换即时生效。 */
  @StorageLink('clColorMode') @Watch('onColorModeChanged') private systemColorMode: number = -1;
  /** 状态栏高度（vp）：沉浸式下内容下移，背景仍铺满整屏。 */
  @State private statusBarHeight: number = 0;
  /** 底部手势条/导航条高度（vp）。 */
  @State private navBarHeight: number = 0;
  /** 关于 / 开源许可 / 隐私说明 弹层：0 关闭，1 关于，2 许可，3 隐私 */
  @State private aboutDlg: number = 0;
  @State private showFullLicense: boolean = false;
  /** 测试期间逐帧递增，强制 ArkUI 持续请求 vsync，避免窗口被系统判定为空闲。 */
  @State private framePulse: number = 0;
  /** 当前窗口宽度（vp）。单屏/双屏保持单列，三屏或平板/2in1 自动切双列。 */
  @State private viewWidth: number = 360;
  /** 当前窗口高度（vp）：关于弹层按可用高度自适应，避免卡片超出屏幕。 */
  @State private viewHeight: number = 0;
  /** 电视：遥控器 D-pad 焦点导航 + 焦点描边。 */
  @State private tvMode: boolean = false;
  @State private roundScreen: boolean = true;
  @State private focusKey: string = '';

  // 缓存矩阵统计量：cells 每次更新只重算一次，避免每个单元格都全表扫描（O(n^4)→O(n^2)）
  private statMin: number = 0;
  private statMax: number = 0;
  private statAverage: number = 0;
  private statsValid: boolean = false;

  private timerId: number = -1;
  /** P10-D：本轮测量期采到的环境样本；诊断关闭时保持空数组。 */
  private diagSamples: DiagEnvSample[] = [];
  /** P10-D：采样是否正在进行（仅诊断模式且已开始本轮测量）。 */
  private diagSampling: boolean = false;
  private diagSampleTimer: number = -1;
  private diagSampleStartMs: number = 0;
  private resizeTimer: number = -1;
  /** 小屏（手表）点开始后自动滚到矩阵，省掉一次手动滑动。 */
  private scroller: Scroller = new Scroller();
  private pendingWidth: number = 0;
  private frameSync: displaySync.DisplaySync | null = null;
  private startMillis: number = 0;
  private lastCsv: string = '';
  private lastCsvName: string = '';
  private physicalKeys: number[] = [];
  private smtFlags: boolean[] = [];

  aboutToAppear(): void {
    try {
      const deviceType: string = sysDeviceInfo.deviceType;
      this.tvMode = deviceType === 'tv' || deviceType === 'car';
    } catch (error) {
      this.tvMode = false;
    }
    try {
      const info = display.getDefaultDisplaySync();
      this.roundScreen = info.screenShape === display.ScreenShape.ROUND;
      console.info('[CL] shape=' + info.screenShape + ' round=' + this.roundScreen);
    } catch (error) {
      this.roundScreen = true;
    }
    this.readDevice();
    // 页头版本号以安装包 versionName 为准（1.0.1209）；native version() 是硬编码的 "1.0"，仅在取不到时兜底。
    try {
      const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
      const installVersion: string | null = this.textOrNull(info.versionName);
      this.versionText = installVersion !== null ? installVersion : benchVersion();
    } catch (error) {
      this.versionText = benchVersion();
    }
    this.applySystemTheme();
    this.applyWindowInsets();
    // A 9x9 run takes tens of seconds and a 20x20 run takes minutes.  If the
    // display sleeps mid-run the platform parks cores and rewrites thread
    // placement, which is exactly when pins start failing and cells turn into
    // N/A.  Keeping the screen on for the lifetime of this page removes that
    // failure mode without asking the user to keep swiping.
    this.setKeepScreenOn(true);
  }

  // TV 遥控器焦点：电视没有触摸，必须靠方向键在四个按钮之间移动、按 OK 激活。
  private tvFocusOrder(): string[] {
    const list: string[] = [];
    if (!this.running && this.n >= 2) {
      list.push('start');
    }
    if (this.running) {
      list.push('stop');
    }
    if (this.hasResult && !this.running) {
      list.push('csv');
      list.push('save');
    }
    if (!this.running) {
      list.push('diagmode');
      list.push('diag');
    }
    if (list.length === 0) {
      list.push('start');
    }
    return list;
  }

  private tvFocusId(key: string): string {
    if (key === 'start') {
      return 'btn_start';
    }
    if (key === 'stop') {
      return 'btn_stop';
    }
    if (key === 'csv') {
      return 'btn_csv';
    }
    if (key === 'diagmode') {
      return 'btn_diagmode';
    }
    if (key === 'diag') {
      return 'btn_diag';
    }
    return 'btn_save';
  }

  private tvApplyFocus(): void {
    if (!this.tvMode) {
      return;
    }
    try {
      this.getUIContext().getFocusController().requestFocus(this.tvFocusId(this.focusKey));
    } catch (error) {
    }
  }

  private tvMoveFocus(step: number): void {
    const order: string[] = this.tvFocusOrder();
    let index: number = order.indexOf(this.focusKey);
    if (index < 0) {
      index = 0;
    } else {
      index = (index + step + order.length) % order.length;
    }
    this.focusKey = order[index];
    this.tvApplyFocus();
  }

  private tvActivate(): void {
    const order: string[] = this.tvFocusOrder();
    if (order.indexOf(this.focusKey) < 0) {
      this.focusKey = order[0];
    }
    if (this.focusKey === 'start' && !this.running && this.n >= 2) {
      this.startTest();
    } else if (this.focusKey === 'stop' && this.running) {
      this.stopTest();
    } else if (this.focusKey === 'csv' && this.hasResult && !this.running) {
      this.copyCsv();
    } else if (this.focusKey === 'save' && this.hasResult && !this.running) {
      this.exportAgain().catch((error: BusinessError) => {
        this.savedMessage = '保存失败：' + error.message;
      });
    } else if (this.focusKey === 'diagmode' && !this.running) {
      this.diagMode = !this.diagMode;
    }
  }

  private onTvKey(code: number): void {
    if (code === 2013 || code === 2015) {
      this.tvMoveFocus(1);
    } else if (code === 2012 || code === 2014) {
      this.tvMoveFocus(-1);
    } else if (code === 2054 || code === 2055 || code === 2016 || code === 23) {
      this.tvActivate();
    }
  }

  private setKeepScreenOn(keep: boolean): void {
    try {
      window.getLastWindow(getContext(this)).then((win: window.Window) => {
        win.setWindowKeepScreenOn(keep).catch(() => {
        });
      }).catch(() => {
      });
    } catch (error) {
    }
  }

  onPageShow(): void {
    this.applySystemTheme();
    this.applyWindowInsets();
    if (this.tvMode) {
      this.focusKey = 'start';
      setTimeout(() => {
        this.tvApplyFocus();
      }, 500);
    }
  }

  /** @StorageLink 变化时由 @Watch 调起，配合 EntryAbility.onConfigurationUpdate 实现前台即时切换。 */
  private onColorModeChanged(): void {
    this.darkMode = this.systemColorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
  }

  private applySystemTheme(): void {
    try {
      const context = getContext(this) as common.UIAbilityContext;
      // UIAbilityContext.config 由框架随系统配置刷新：0 深色 / 1 浅色。
      const mode: number = context.config.colorMode as number;
      this.systemColorMode = mode;
      this.darkMode = mode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    } catch (error) {
      this.darkMode = false;
    }
  }

  /** 沉浸式布局下读取系统栏避让区，顶部/底部按真实高度留白，避免内容被状态栏或手势条遮挡。 */
  private applyWindowInsets(): void {
    try {
      window.getLastWindow(getContext(this)).then((win: window.Window) => {
        const area: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
        this.statusBarHeight = px2vp(area.topRect.height);
        this.navBarHeight = px2vp(area.bottomRect.height);
        console.info('[CL] inset top=' + this.statusBarHeight + ' bottom=' + this.navBarHeight);
      }).catch((error: BusinessError) => {
        console.warn('[CL] getWindowAvoidArea failed: ' + error.message);
      });
    } catch (error) {
    }
  }

  aboutToDisappear(): void {
    if (this.resizeTimer !== -1) {
      clearTimeout(this.resizeTimer);
      this.resizeTimer = -1;
    }
    this.setKeepScreenOn(false);
    this.stopTimer();
    if (this.running) {
      benchAbort();
    }
  }

  onPageHide(): void {
    if (this.running) {
      benchAbort();
    }
    this.stopTimer();
  }

  // -------------------------------------------------------------------------
  // 关于 / 开源许可 / 隐私说明
  // -------------------------------------------------------------------------

  private aboutTitle(): string {
    if (this.aboutDlg === 4) {
      return '问题反馈';
    }
    if (this.aboutDlg === 2) {
      return this.getString('about_license_title');
    }
    if (this.aboutDlg === 3) {
      return this.getString('about_privacy_title');
    }
    return this.getString('about_about_title');
  }

  private aboutBody(): string {
    if (this.aboutDlg === 2) {
      return this.getString('about_license_body');
    }
    if (this.aboutDlg === 3) {
      return this.getString('about_privacy_body');
    }
    return this.getString('about_about_body');
  }

  private getString(name: string): string {
    try {
      return getContext(this).resourceManager.getStringByNameSync(name);
    } catch (error) {
      return '';
    }
  }

  // -------------------------------------------------------------------------
  // 设备信息与矩阵初始化
  // -------------------------------------------------------------------------

  private readDevice(): void {
    let cores: number = 2;
    let line: number = 128;
    let abi: string = 'arm64-v8a';
    const raw: string = benchDeviceInfo();
    if (raw.length > 0) {
      const parts: string[] = raw.split('|');
      if (parts.length > 0 && parts[0].length > 0) {
        cores = Number.parseInt(parts[0]);
        if (Number.isNaN(cores) || cores < 1) {
          cores = 2;
        }
      }
      if (parts.length > 1) {
        const parsed: number = Number.parseInt(parts[1]);
        if (!Number.isNaN(parsed)) {
          line = parsed;
        }
      }
      if (parts.length > 2 && parts[2].length > 0) {
        abi = parts[2];
      }
    }
    if (cores > 32) {
      cores = 32;
    }
    this.logicalCores = cores;
    this.cacheLine = line;
    this.abi = abi;

    let threads: number[] = [];
    try {
      threads = benchProbeThreads();
    } catch (error) {
      threads = [];
    }
    this.coreIds = threads;
    this.n = threads.length;
    this.resetCells(this.n);
    this.totalPairs = this.n * (this.n - 1);
    this.parseTopology();
    if (this.n < 2) {
      this.statusText = '本机没有探测到可测试的逻辑线程，无法测试';
    } else {
      if (this.isCompact()) {
        // 手表一行只有约 220 vp，长句会被折成两行还断开词，改用短句。
        this.statusText = '就绪 · ' + this.n + ' 线程 · ' + this.n + '×' + this.n + ' 矩阵';
      } else {
        this.statusText = '就绪 · ' + this.n + ' 个逻辑线程（' + this.coreLabel() +
          '）· ' + this.n + '×' + this.n + ' 线程矩阵';
      }
    }
  }

  private parseTopology(): void {
    this.physicalKeys = [];
    this.smtFlags = [];
    this.physicalCount = 0;
    this.smtText = '';
    this.hasSmt = false;
    for (let index = 0; index < this.coreIds.length; ++index) {
      this.physicalKeys.push(this.coreIds[index]);
      this.smtFlags.push(false);
    }
    // The native side reports "physical:threads" entries such as "3:3/4";
    // each slash-separated thread is one logical CPU sharing that core.
    const raw: string = benchCoreTopology();
    const distinct: number[] = [];
    if (raw.length > 0) {
      const parts: string[] = raw.split(';');
      for (let index = 0; index < parts.length; ++index) {
        const pair: string[] = parts[index].split(':');
        if (pair.length !== 2) {
          continue;
        }
        const physical: number = Number.parseInt(pair[0]);
        if (Number.isNaN(physical)) {
          continue;
        }
        const threads: string[] = pair[1].split('/');
        let found: boolean = false;
        for (let t = 0; t < threads.length; ++t) {
          const thread: number = Number.parseInt(threads[t]);
          if (Number.isNaN(thread)) {
            continue;
          }
          const at: number = this.coreIds.indexOf(thread);
          if (at < 0) {
            continue;
          }
          found = true;
          this.physicalKeys[at] = physical;
          if (threads.length > 1) {
            this.smtFlags[at] = true;
            this.hasSmt = true;
          }
        }
        if (found) {
          let seen: boolean = false;
          for (let d = 0; d < distinct.length; ++d) {
            if (distinct[d] === physical) {
              seen = true;
              break;
            }
          }
          if (!seen) {
            distinct.push(physical);
          }
          if (threads.length > 1) {
            if (this.smtText.length > 0) {
              this.smtText += '、';
            }
            this.smtText += 'T' + threads.join('/T');
          }
        }
      }
    }
    this.physicalCount = distinct.length;
  }

  private coreLabel(): string {
    const parts: string[] = [];
    for (let index = 0; index < this.coreIds.length; ++index) {
      parts.push('T' + this.coreIds[index]);
    }
    return parts.join(',');
  }

  private coreHeading(index: number): string {
    const thread: number = this.coreIds[index];
    const suffix: string = index >= 0 && index < this.smtFlags.length && this.smtFlags[index] ? '*' : '';
    return 'T' + thread + suffix;
  }

  /** 宽屏断点：>= 840 vp（三屏态 / 平板 / 2in1）切换为双列布局。 */
  private isWide(): boolean {
    return this.viewWidth >= 840;
  }

  /** 小屏（圆形手表 466 vp 及其它 <600 vp 设备）：压缩标题与卡片内边距。 */
  private isCompact(): boolean {
    return this.viewWidth < 600 && sysDeviceInfo.deviceType === 'wearable';
  }

  /** 圆形表盘需要更大的左右留白，方形表盘可以贴着边框排布。 */
  private isRoundWatch(): boolean {
    return this.isCompact() && this.roundScreen;
  }

  private watchPadding(): number {
    if (!this.isCompact()) {
      return 16;
    }
    return this.roundScreen ? 30 : 12;
  }

  /** 方形表盘屏幕更矮（480x408），按钮随之收窄，避免首屏只剩按钮。 */
  private btnHeight(): number {
    if (!this.isCompact()) {
      return 48;
    }
    return this.roundScreen ? 44 : 40;
  }

  /** 方形表盘可用宽度更大，矩阵可以按实际宽度铺开。 */
  private compactMatrixWidth(): number {
    return this.roundScreen ? 150 : 196;
  }

  private matrixLabelWidth(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 26 : 24;
    }
    if (this.n >= 13) {
      return 22;
    }
    if (this.n >= 10) {
      return 21;
    }
    return this.n >= 9 ? 27 : 40;
  }

  // Horizontal gap between two matrix columns.  The header row must use the
  // very same gap, otherwise every header label drifts half a gap further left
  // than the column it names and the last one is visibly off centre.
  private matrixCellGap(): number {
    if (this.n >= 10) {
      return 0;
    }
    return this.n >= 9 ? 1 : 2;
  }

  // The matrix has to fit the card for every topology, not just the 9-thread
  // Kirin layout.  A four-cluster phone can expose 10-16 logical CPUs; derive
  // the cell width from the available width (about 332 vp inside the card)
  // instead of hard-coding one branch per matrix size.
  private matrixCellWidth(): number {
    const wide: boolean = this.isWide();
    if (this.isCompact()) {
      const compactAvailable: number = this.compactMatrixWidth();
      const compactComputed: number = Math.floor(
        (compactAvailable - this.matrixLabelWidth() - (this.n - 1) * this.matrixCellGap()) / Math.max(1, this.n));
      return this.roundScreen ? Math.max(20, Math.min(30, compactComputed)) : Math.max(24, Math.min(38, compactComputed));
    }
    const available: number = wide ? this.wideMatrixAvailable() : 332;
    const label: number = this.matrixLabelWidth();
    const gap: number = this.matrixCellGap();
    const computed: number = Math.floor(
      (available - label - (this.n - 1) * gap) / Math.max(1, this.n));
    if (this.n >= 9) {
      // The matrix card scrolls horizontally, so keep cells readable instead
      // of squeezing a 20-thread layout into the card width.
      return wide ? Math.max(28, Math.min(36, computed)) : Math.max(20, Math.min(32, computed));
    }
    if (!wide) {
      if (this.viewWidth >= 600) {
        const bigAvailable: number = Math.min(this.viewWidth, 620) - 60;
        const bigComputed: number = Math.floor(
          (bigAvailable - label - (this.n - 1) * gap) / Math.max(1, this.n));
        return Math.max(44, Math.min(72, bigComputed));
      }
      if (this.n === 8) {
        return 33;
      }
      if (this.n === 7) {
        return 37;
      }
      if (this.n >= 6) {
        return 44;
      }
      return 46;
    }
    // 宽屏时把 4~8 线程矩阵放大到卡片可用宽度，避免中间只占一小块。
    // 高屏（isWideTall）上 4~6 线程的宽度上限再放宽一档：格子会随可用高度一起长高，
    // 宽度若仍卡在 120 vp 就会变成又高又窄的竖条。矮宽屏保持原上限，逐像素不变。
    if (this.n === 8) {
      return Math.min(78, Math.max(56, computed));
    }
    if (this.n === 7) {
      return Math.min(90, Math.max(60, computed));
    }
    if (this.n >= 6) {
      return Math.min(this.isWideTall() ? 200 : 100, Math.max(64, computed));
    }
    return Math.min(this.isWideTall() ? 210 : 120, Math.max(60, computed));
  }

  // ---------------------------------------------------------------- 宽屏密度
  // 平板 / 2in1 的可用高度远大于手机：2880x1920（密度 2）有 960 vp 可排布，而改前
  // 4~6 线程格子固定 56 vp、正文字号 11.5~13 vp，内容只到 585 vp，下面 40% 是纯背景。
  // 下面这些 helper 只被 isWideTall() 分支使用；窄屏 / 手表 / TV，以及「宽但矮」
  // （横屏手机，viewHeight < 640）走的仍是原来的常量，输出逐像素不变。
  // tvMode（TV / 车机）自带遥控器焦点版式，即使 4K 大屏也不放大，保持原密度。
  private isWideTall(): boolean {
    return this.isWide() && this.viewHeight >= 640 && !this.tvMode;
  }

  private clampNumber(value: number, min: number, max: number): number {
    return Math.max(min, Math.min(max, value));
  }

  /** 宽屏左列最大宽度：矮屏保持 440，高屏放宽到 480 让两列更均衡。 */
  private wideLeftMax(): number {
    return this.isWideTall() ? 480 : 440;
  }

  /** 矩阵卡在宽屏下的可用内容宽度：页面内容宽 - 左列 - 列间距 - 卡片边框与 padding。 */
  private wideMatrixAvailable(): number {
    if (!this.isWideTall()) {
      return 640;
    }
    const pageWidth: number = Math.min(this.viewWidth, 1180) - 48;
    const leftColumn: number = Math.min(this.wideLeftMax(), Math.floor(pageWidth / 3));
    const padding: number = 2 * (this.isWideTall() ? 14 : (this.n >= 9 ? 8 : 12));
    return Math.max(332, Math.floor(pageWidth - leftColumn - 24 - 2 - padding));
  }

  /**
   * 高屏 4~6 线程格子高度上限：视口高扣掉状态栏 / 导航条 / 页头 / 卡片头尾等固定开销
   * （实测约 245 vp）后按 n 行等分，再夹在 56~180 vp。矮屏返回 56，与改前一致。
   */
  private wideCellHeightCap(): number {
    if (!this.isWideTall()) {
      return 56;
    }
    const chrome: number = this.statusBarHeight + this.navBarHeight + 206;
    const budget: number = Math.floor((this.viewHeight - chrome) / Math.max(1, this.n));
    return this.clampNumber(budget, 56, 180);
  }

  private matrixCellHeight(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 22 : 26;
    }
    if (this.isWide() && this.n <= 6) {
      if (!this.isWideTall()) {
        return 56;
      }
      // 原来固定 56 vp。高屏按可用高度放大，同时用宽高比封顶（宽 * 0.95），
      // 保证格子是横向胶囊而不是竖条。
      const aspectCap: number = Math.floor(this.matrixCellWidth() * 0.95);
      return Math.max(56, Math.min(this.wideCellHeightCap(), aspectCap));
    }
    if (this.viewWidth >= 600 && this.n <= 6) {
      return 40;
    }
    return 26;
  }

  private matrixFontSize(): number {
    if (this.isWideTall()) {
      // 与格子尺寸脱钩的分档在放大后的格子里会显得过小：改为随行高缩放。
      // 22 vp 时 "N/A" 约 4 字符 * 13 vp = 52 vp，最窄格子 163 vp，仍有余量。
      return this.clampNumber(this.matrixCellHeight() * 0.30, 9.5, 30);
    }
    if (this.n >= 17) {
      return 7;
    }
    if (this.n >= 13) {
      return 7.5;
    }
    if (this.n >= 10) {
      return 8;
    }
    if (this.n >= 9) {
      return 8.5;
    }
    if (this.n >= 8) {
      return 9.5;
    }
    if (this.n >= 6) {
      return 11;
    }
    return 11.5;
  }

  private matrixHeaderFontSize(): number {
    if (this.isWideTall()) {
      return this.clampNumber(this.matrixCellHeight() * 0.20, 10, 14);
    }
    if (this.n >= 17) {
      return 7.5;
    }
    if (this.n >= 13) {
      return 8;
    }
    if (this.n >= 10) {
      return 9;
    }
    return this.n >= 9 ? 9.5 : 11;
  }

  private resetCells(cores: number): void {
    const cells: number[] = [];
    for (let index = 0; index < cores * cores; ++index) {
      cells.push(-1);
    }
    this.cells = cells;
    this.statsValid = false;
  }

  // -------------------------------------------------------------------------
  // 测试生命周期
  // -------------------------------------------------------------------------

  private startTest(): void {
    if (this.running || this.n < 2) {
      return;
    }
    const coreIds: number[] = [];
    for (let index = 0; index < this.coreIds.length; ++index) {
      coreIds.push(this.coreIds[index]);
    }
    this.n = coreIds.length;
    this.resetCells(this.n);
    this.donePairs = 0;
    this.totalPairs = this.n * (this.n - 1);
    this.caption = '实时原始值 · ns/op';
    this.statusText = '准备中…';
    this.hasResult = false;
    this.qualityText = '';
    this.savedMessage = ' ';
    this.lastCsv = '';
    this.lastCsvName = '';

    // 必须在 start() 之前下发：原生侧据此决定是否记录逐格明细。
    // 旧版 .so 尚未导出该符号时不能把整次测试拖垮，因此单独兜底。
    try {
      benchDiagEnable(this.diagMode);
    } catch (error) {
    }
    const code: number = benchStart(coreIds, DEFAULT_ITERATIONS, DEFAULT_RUNS, false, true);
    if (code !== 0) {
      this.statusText = '测试失败：' + this.describeError(code);
      return;
    }
    this.running = true;
    this.startMillis = Date.now();
    this.startTimer();
    this.startDiagSampling();
    this.startFramePump();
    if (this.isCompact()) {
      // 手表一屏放不下：点开始后自动把矩阵滚进视野。方形表盘屏幕更矮、
      // 首屏更紧凑，滚动距离要小一些，否则矩阵的表头行会被顶出屏幕。
      const matrixOffset: number = this.roundScreen ? 210 : 170;
      setTimeout(() => {
        try {
          this.scroller.scrollTo({ xOffset: 0, yOffset: matrixOffset, animation: { duration: 300 } });
        } catch (error) {
        }
      }, 80);
    }
  }

  private startFramePump(): void {
    this.stopFramePump();
    try {
      const sync = displaySync.create();
      sync.setExpectedFrameRateRange({ min: 60, max: 120, expected: 120 });
      sync.on('frame', () => {
        this.framePulse = (this.framePulse + 1) % 1000000;
      });
      sync.start();
      this.frameSync = sync;
    } catch (error) {
      this.frameSync = null;
    }
  }

  private stopFramePump(): void {
    if (this.frameSync !== null) {
      try {
        this.frameSync.stop();
        this.frameSync.off('frame');
      } catch (error) {
      }
      this.frameSync = null;
    }
  }

  private startTimer(): void {
    this.stopTimer();
    this.timerId = setInterval(() => {
      this.pollOnce();
    }, POLL_INTERVAL_MS);
  }

  private stopTimer(): void {
    if (this.timerId !== -1) {
      clearInterval(this.timerId);
      this.timerId = -1;
    }
    this.stopDiagSampling();
    this.stopFramePump();
  }

  /**
   * P10-D：本轮测量开始时重置采样。只有诊断模式才真正起 5 s 定时器；
   * 定时器走 ArkTS 事件循环，与原生测量线程的计时窗口完全分离。
   */
  private startDiagSampling(): void {
    this.stopDiagSampling();
    this.diagSamples = [];
    this.diagSampleStartMs = Date.now();
    if (!this.diagMode) {
      return;
    }
    this.diagSampling = true;
    this.captureDiagSample();
    this.diagSampleTimer = setInterval(() => {
      this.captureDiagSample();
    }, DIAG_SAMPLE_INTERVAL_MS);
  }

  private stopDiagSampling(): void {
    if (this.diagSampleTimer !== -1) {
      clearInterval(this.diagSampleTimer);
      this.diagSampleTimer = -1;
    }
    this.diagSampling = false;
  }

  private captureDiagSample(): void {
    if (!this.diagSampling) {
      return;
    }
    const tMs: number = Date.now() - this.diagSampleStartMs;
    let sample: DiagEnvSample = {
      tMs: tMs,
      temperatureC: null,
      batterySOC: null,
      chargingStatus: null,
      pluggedType: null
    };
    try {
      const rawTemp: number = batteryInfo.batteryTemperature;
      const tempC: number | null = Number.isFinite(rawTemp) && rawTemp >= -400 && rawTemp <= 1200
        ? rawTemp / 10
        : null;
      sample = {
        tMs: tMs,
        temperatureC: tempC,
        batterySOC: this.safeNumber(batteryInfo.batterySOC),
        chargingStatus: this.safeNumber(batteryInfo.chargingStatus),
        pluggedType: this.safeNumber(batteryInfo.pluggedType)
      };
    } catch (error) {
    }
    const next: DiagEnvSample[] = this.diagSamples.slice();
    next.push(sample);
    this.diagSamples = next;
  }

  private pollOnce(): void {
    const result: PollResult = benchPoll();
    if (result.state === STATE_RUNNING) {
      // 原生侧每完成一个线程对才递增 done；这里只在出现新结果时更新界面，
      // 避免 120 ms 轮询把"用时"刷成高频跳动的数字（与 Android 版一致）。
      if (result.done <= this.donePairs) {
        return;
      }
      if (result.row >= 0 && result.column >= 0 &&
        result.row < this.n && result.column < this.n) {
        const next: number[] = this.cells.slice();
        next[result.row * this.n + result.column] = Number.isNaN(result.latency) ? Number.NaN : result.latency;
        this.cells = next;
        this.statsValid = false;
      }
      this.donePairs = result.done;
      this.totalPairs = result.total;
      if (result.row >= 0) {
        const rowLabel: string = 'T' + this.coreIds[result.row];
        const columnLabel: string = 'T' + this.coreIds[result.column];
        if (Number.isNaN(result.latency)) {
          this.statusText = '测量中 ' + result.done + '/' + result.total + ' 次 · ' +
            rowLabel + '-' + columnLabel + ' N/A（绑核失败）';
        } else {
          this.statusText = '测量中 ' + result.done + '/' + result.total + ' 次 · ' +
            rowLabel + '-' + columnLabel + ' ' + result.latency.toFixed(1) +
            ' ns · 用时 ' + this.elapsedSeconds().toFixed(1) + ' s';
        }
      }
      return;
    }
    if (result.state === STATE_FINISHED) {
      this.finishTest(result);
      return;
    }
    if (result.state === STATE_ABORTED) {
      this.abortTest();
      return;
    }
    if (result.state === STATE_FAILED) {
      this.failTest(result.error);
    }
  }

  private finishTest(result: PollResult): void {
    if (this.tvMode) {
      this.focusKey = 'start';
    }
    this.stopTimer();
    this.running = false;
    const finalMatrix: number[] = benchMatrix();
    if (finalMatrix.length === this.n * this.n) {
      this.cells = finalMatrix;
      this.statsValid = false;
    }
    this.donePairs = this.totalPairs;
    this.caption = '最终结果 · 双向独立 · ns/op';
    const naPairs: number = this.countNaPairs();
    const elapsed: string = this.elapsedSeconds().toFixed(2);
    // totalPairs counts pair measurements (two passes), not distinct pairs;
    // the completion line names the thread pairs, so compute n*(n-1).
    let summary: string = '完成 · ' + this.n * (this.n - 1) + ' 个线程对（每对 2 遍）';
    if (naPairs > 0) {
      summary += ' · ' + naPairs + ' 个 N/A（绑核失败）';
    }
    this.statusText = summary + ' · 用时 ' + elapsed + ' s';
    this.qualityText = this.qualityHint();
    this.lastCsv = benchCsv();
    this.lastCsvName = 'thread_latencies_' + this.timestamp() + '.csv';
    if (this.lastCsv.length > 0) {
      this.hasResult = true;
      this.savedMessage = '结果已生成，尚未保存 · 点「另存一份」选择保存位置（可存到「下载」）';
    }
  }

  private abortTest(): void {
    this.stopTimer();
    this.running = false;
    this.caption = '已停止 · 部分结果';
    const naPairs: number = this.countNaPairs();
    if (naPairs > 0) {
      this.statusText = '已停止 · 已完成 ' + this.donePairs + '/' + this.totalPairs +
        ' 次测量（每对 2 遍）· ' + naPairs + ' 个 N/A';
    } else {
      this.statusText = '已停止 · 已完成 ' + this.donePairs + '/' + this.totalPairs +
        ' 次测量（每对 2 遍）';
    }
    this.savedMessage = ' ';
  }

  private failTest(error: string): void {
    this.stopTimer();
    this.running = false;
    this.caption = '结果矩阵 · ns/op';
    this.statusText = '测试失败：' + (error.length > 0 ? error : '原生错误');
    this.savedMessage = ' ';
  }

  private stopTest(): void {
    if (this.tvMode) {
      this.focusKey = 'start';
    }
    if (!this.running) {
      return;
    }
    this.statusText = '正在停止…';
    benchAbort();
  }

  // -------------------------------------------------------------------------
  // 导出
  // -------------------------------------------------------------------------

  private copyCsv(): void {
    if (this.lastCsv.length === 0) {
      this.savedMessage = '请先完成一次测试';
      return;
    }
    const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, this.lastCsv);
    pasteboard.getSystemPasteboard().setData(data).then(() => {
      this.savedMessage = 'CSV 已复制到剪贴板（' + this.lastCsvName + '）';
    }).catch((error: BusinessError) => {
      this.savedMessage = '复制失败：' + error.message;
    });
  }

  private async exportAgain(): Promise<void> {
    if (this.lastCsv.length === 0) {
      this.savedMessage = '请先完成一次测试';
      return;
    }
    try {
      const options = new picker.DocumentSaveOptions();
      options.newFileNames = [this.lastCsvName];
      options.fileSuffixChoices = ['CSV 表格|.csv'];
      const documentPicker = new picker.DocumentViewPicker(getContext(this) as common.UIAbilityContext);
      this.savedMessage = '请选择保存位置…';
      const uris: Array<string> = await documentPicker.save(options);
      if (uris.length === 0 || uris[0].length === 0) {
        this.savedMessage = '已取消保存';
        return;
      }
      const uri: string = uris[0];
      const file = fs.openSync(uri, fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        fs.writeSync(file.fd, this.lastCsv);
      } finally {
        fs.closeSync(file);
      }
      this.savedMessage = '已保存到：' + this.readableSavedPath(uri);
    } catch (error) {
      const failure = error as BusinessError;
      if (failure.code === 13900042) {
        this.savedMessage = '已取消保存';
        return;
      }
      this.savedMessage = '保存失败：' + failure.message;
    }
  }

  // 把 picker 返回的 file://docs URI 换成用户能在文件管理里对得上的位置描述。
  private readableSavedPath(uri: string): string {
    let readable: string = uri;
    if (readable.startsWith('file://docs')) {
      readable = readable.substring('file://docs'.length);
    }
    const name: string = readable.substring(readable.lastIndexOf('/') + 1);
    let folder: string = '文件管理';
    if (readable.indexOf('/Download/') >= 0) {
      folder = '文件管理 > 下载';
    } else if (readable.indexOf('/Documents/') >= 0) {
      folder = '文件管理 > 文档';
    }
    return folder + '/' + name;
  }

  /** 解析 benchQuality() 的 JSON：质量标记非 0 时给出一句中文警示，解析失败或为 0 返回空串。 */
  private qualityHint(): string {
    let json: string = '';
    try {
      json = benchQuality();
    } catch (error) {
      return '';
    }
    if (json.length === 0) {
      return '';
    }
    try {
      const parsed: QualityReport = JSON.parse(json) as QualityReport;
      let flags: number = 0;
      if (parsed.quality_flags !== undefined) {
        flags = parsed.quality_flags;
      } else if (parsed.flags !== undefined) {
        flags = parsed.flags;
      }
      if (flags === 0) {
        return '';
      }
      let note: string = '';
      if (parsed.quality_note !== undefined) {
        note = parsed.quality_note;
      } else if (parsed.note !== undefined) {
        note = parsed.note;
      }
      if (note.length > 0) {
        return note;
      }
      return '本轮结果存在质量告警（标记 ' + flags + '），数值可能偏乐观，建议重测。';
    } catch (error) {
      return '';
    }
  }

  /** 导出诊断报告：由 DocumentViewPicker 让用户自选位置，未跑过测试也能导出环境快照。 */
  private async exportDiag(): Promise<void> {
    try {
      let json: string = '';
      // 原生报告里的 version 来自 cpp 常量：导出前先把应用真实版本透传给原生（旧包缺该 NAPI 会抛异常，失败原因写进 env.errors）。
      const appInfoError: string = this.pushAppInfoToNative();
      try {
        json = benchDiagReport();
      } catch (error) {
        this.savedMessage = '当前原生库未提供诊断报告，请更新应用后再试';
        return;
      }
      if (json.length === 0) {
        this.savedMessage = '诊断报告为空';
        return;
      }
      // 在原生 JSON 外层补一节 env（电池 / 温度 / 设备 / 屏幕 / 语言 / 版本）。
      // 只用字符串拼接，不 JSON.parse 大文件；拼完后整体仍是合法 JSON。
      json = this.wrapDiagJson(json, appInfoError);
      const options = new picker.DocumentSaveOptions();
      options.newFileNames = ['CoherencyLatency_diag_' + this.timestamp() + '.json'];
      options.fileSuffixChoices = ['JSON 文件|.json', '文本文件|.txt'];
      const documentPicker = new picker.DocumentViewPicker(getContext(this) as common.UIAbilityContext);
      this.savedMessage = '请选择保存位置…';
      const uris: Array<string> = await documentPicker.save(options);
      if (uris.length === 0 || uris[0].length === 0) {
        this.savedMessage = '已取消保存';
        return;
      }
      const file = fs.openSync(uris[0], fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        fs.writeSync(file.fd, json);
      } finally {
        fs.closeSync(file);
      }
      this.savedMessage = (this.hasResult
        ? '诊断报告已保存到：'
        : '环境快照已保存到（还没跑测试，文件里没有矩阵数据）：') + this.readableSavedPath(uris[0]);
    } catch (error) {
      const failure = error as BusinessError;
      if (failure.code === 13900042) {
        this.savedMessage = '已取消保存';
        return;
      }
      this.savedMessage = '保存失败：' + failure.message;
    }
  }

  // -------------------------------------------------------------------------
  // 诊断环境补全 + 问题反馈
  // 原生侧读 /sys 被拒时（thermal 空数组、power 全 null），这里用系统 API 补上；
  // 全部 try/catch 降级，取不到就写 null，绝不抛，错误收进 env.errors。
  // -------------------------------------------------------------------------

  private safeText(value: string): string {
    if (typeof value === 'string') {
      return value;
    }
    return '';
  }

  private textOrNull(value: string): string | null {
    const text: string = this.safeText(value);
    return text.length > 0 ? text : null;
  }

  private safeNumber(value: number): number | null {
    if (typeof value === 'number' && Number.isFinite(value)) {
      return value;
    }
    return null;
  }

  private firstNonEmpty(values: string[]): string {
    let index: number = 0;
    while (index < values.length) {
      const value: string = values[index];
      if (typeof value === 'string' && value.length > 0) {
        return value;
      }
      index += 1;
    }
    return 'unknown';
  }

  private errText(failure: BusinessError): string {
    try {
      const message: string = failure.message;
      if (typeof message === 'string' && message.length > 0) {
        return message;
      }
    } catch (error) {
      return 'unknown';
    }
    return 'unknown';
  }

  /** 把任意字符串转成 JSON 字符串字面量（含引号），处理 \ " 换行 制表 与控制字符。 */
  private jsonQuote(value: string): string {
    let out: string = '"';
    let index: number = 0;
    while (index < value.length) {
      const ch: string = value.charAt(index);
      if (ch === '"') {
        out += '\\"';
      } else if (ch === '\\') {
        out += '\\\\';
      } else if (ch === '\n') {
        out += '\\n';
      } else if (ch === '\r') {
        out += '\\r';
      } else if (ch === '\t') {
        out += '\\t';
      } else if (ch.charCodeAt(0) < 32) {
        out += ' ';
      } else {
        out += ch;
      }
      index += 1;
    }
    return out + '"';
  }

  private jsonStringOrNull(value: string | null): string {
    if (value === null) {
      return 'null';
    }
    return this.jsonQuote(value);
  }

  private jsonNumberOrNull(value: number | null): string {
    if (value === null || !Number.isFinite(value)) {
      return 'null';
    }
    return '' + value;
  }

  /** 布尔值的 JSON 字面量：null 写 null，不猜默认值。 */
  private jsonBoolOrNull(value: boolean | null): string {
    if (value === null) {
      return 'null';
    }
    return value ? 'true' : 'false';
  }

  /** BatteryChargeState: 0 NONE / 1 ENABLE(充电中) / 2 DISABLE(未充电) / 3 FULL。 */
  private chargingText(state: number): string {
    if (state === 1) {
      return 'charging';
    }
    if (state === 2) {
      return 'discharging';
    }
    if (state === 3) {
      return 'full';
    }
    return 'unknown';
  }

  /** ThermalLevel: 0 COOL / 1 NORMAL / 2 WARM / 3 HOT / 4 OVERHEATED / 5 EMERGENCY。 */
  private thermalText(level: number): string {
    if (level === 0) {
      return 'COOL';
    }
    if (level === 1) {
      return 'NORMAL';
    }
    if (level === 2) {
      return 'WARM';
    }
    if (level === 3) {
      return 'HOT';
    }
    if (level === 4) {
      return 'OVERHEATED';
    }
    if (level === 5) {
      return 'EMERGENCY';
    }
    return 'LEVEL_' + level;
  }

  /** AppStorage 的 clColorMode：0 深色 / 1 浅色 / 其它未设置。 */
  private colorModeName(): string {
    if (this.systemColorMode === 0) {
      return 'dark';
    }
    if (this.systemColorMode === 1) {
      return 'light';
    }
    return 'unset';
  }

  /** env 段：电池 / 温度 / 设备 / 应用版本 / 屏幕 / 语言 / 颜色模式 / 采集错误。 */
  private buildEnvJson(errors: string[], nativeSchema: string): string {
    const fields: string[] = [];
    const nowMs: number = Date.now();
    fields.push('"schema":' + this.jsonQuote(ENV_SCHEMA));
    fields.push('"nativeSchema":' + this.jsonStringOrNull(nativeSchema.length > 0 ? nativeSchema : null));
    fields.push('"exportedAtMs":' + nowMs);
    let iso: string = '';
    try {
      iso = new Date(nowMs).toISOString();
    } catch (error) {
      iso = '';
    }
    fields.push('"exportedAtIso":' + this.jsonStringOrNull(iso.length > 0 ? iso : null));

    // 电池：原生侧 /sys/class/power_supply/battery 被拒，这里用系统 API 补上。
    let batteryJson: string = 'null';
    try {
      const soc: number = batteryInfo.batterySOC;
      const state: number = batteryInfo.chargingStatus;
      const rawTemp: number = batteryInfo.batteryTemperature;
      const tempC: number | null = Number.isFinite(rawTemp) && rawTemp >= -400 && rawTemp <= 1200
        ? rawTemp / 10
        : null;
      batteryJson = '{"batterySOC":' + this.jsonNumberOrNull(this.safeNumber(soc)) +
        ',"chargingStatus":' + this.jsonNumberOrNull(this.safeNumber(state)) +
        ',"chargingText":' + this.jsonStringOrNull(this.safeNumber(state) !== null ? this.chargingText(state) : null) +
        ',"temperatureC":' + this.jsonNumberOrNull(tempC) +
        ',"temperatureDeciC":' + this.jsonNumberOrNull(this.safeNumber(rawTemp)) +
        ',"isBatteryPresent":' + (batteryInfo.isBatteryPresent === true ? 'true' : 'false') +
        ',"pluggedType":' + this.jsonNumberOrNull(this.safeNumber(batteryInfo.pluggedType)) + '}';
    } catch (error) {
      errors.push('batteryInfo: ' + this.errText(error as BusinessError));
    }
    fields.push('"batteryInfo":' + batteryJson);

    // 温度等级：原生 thermal 数组在真机上空，这里至少给出系统热等级。
    let thermalJson: string = 'null';
    try {
      const level: number = thermal.getThermalLevel();
      if (Number.isFinite(level)) {
        thermalJson = '{"level":' + level + ',"levelText":' + this.jsonQuote(this.thermalText(level)) + '}';
      } else {
        errors.push('thermal: level unavailable');
      }
    } catch (error) {
      errors.push('thermal: ' + this.errText(error as BusinessError));
    }
    fields.push('"thermal":' + thermalJson);

    // 设备：原生 device.soc 读 /proc/device-tree/compatible 为空，这里补型号与系统版本。
    let deviceJson: string = 'null';
    try {
      const model: string = this.firstNonEmpty([
        this.safeText(sysDeviceInfo.productModel),
        this.safeText(sysDeviceInfo.productModelAlias),
        this.safeText(sysDeviceInfo.marketName),
        this.safeText(sysDeviceInfo.hardwareModel),
        this.safeText(sysDeviceInfo.softwareModel)
      ]);
      deviceJson = '{"model":' + this.jsonQuote(model) +
        ',"productModel":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.productModel)) +
        ',"productModelAlias":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.productModelAlias)) +
        ',"marketName":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.marketName)) +
        ',"brand":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.brand)) +
        ',"manufacture":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.manufacture)) +
        ',"deviceType":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.deviceType)) +
        ',"hardwareModel":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.hardwareModel)) +
        ',"softwareModel":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.softwareModel)) +
        ',"osFullName":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.osFullName)) +
        ',"displayVersion":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.displayVersion)) +
        ',"distributionOSVersion":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.distributionOSVersion)) +
        ',"sdkApiVersion":' + this.jsonNumberOrNull(this.safeNumber(sysDeviceInfo.sdkApiVersion)) +
        ',"abiList":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.abiList)) +
        ',"chipType":' + this.jsonStringOrNull(this.textOrNull(sysDeviceInfo.chipType)) + '}';
    } catch (error) {
      errors.push('deviceInfo: ' + this.errText(error as BusinessError));
    }
    fields.push('"deviceInfo":' + deviceJson);

    // 应用版本：ApplicationInfo 没有 versionName，用 bundleManager 取；debug 是构建类型。
    let appJson: string = 'null';
    try {
      const abilityContext: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      let bundleName: string | null = this.textOrNull(abilityContext.applicationInfo.name);
      let versionName: string | null = null;
      let versionCode: number | null = null;
      let debug: boolean | null = null;
      try {
        // P10-A：DEFAULT 不填充 appInfo，必须带 WITH_APPLICATION 才能读到构建类型。
        const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
        versionName = this.textOrNull(info.versionName);
        versionCode = this.safeNumber(info.versionCode);
        if (bundleName === null) {
          bundleName = this.textOrNull(info.name);
        }
        // 构建类型：info.appInfo.debug 取不到就写 null，不编造。
        try {
          const debugValue: boolean | undefined = info.appInfo.debug;
          debug = debugValue === true ? true : (debugValue === false ? false : null);
        } catch (error) {
          debug = null;
        }
      } catch (error) {
        errors.push('bundleInfo: ' + this.errText(error as BusinessError));
      }
      appJson = '{"bundleName":' + this.jsonStringOrNull(bundleName) +
        ',"versionName":' + this.jsonStringOrNull(versionName) +
        ',"versionCode":' + this.jsonNumberOrNull(versionCode) +
        ',"debug":' + this.jsonBoolOrNull(debug) + '}';
    } catch (error) {
      errors.push('app: ' + this.errText(error as BusinessError));
    }
    fields.push('"app":' + appJson);

    let displayJson: string = 'null';
    try {
      const info = display.getDefaultDisplaySync();
      displayJson = '{"width":' + this.jsonNumberOrNull(this.safeNumber(info.width)) +
        ',"height":' + this.jsonNumberOrNull(this.safeNumber(info.height)) +
        ',"densityDPI":' + this.jsonNumberOrNull(this.safeNumber(info.densityDPI)) +
        ',"refreshRate":' + this.jsonNumberOrNull(this.safeNumber(info.refreshRate)) +
        ',"rotation":' + this.jsonNumberOrNull(this.safeNumber(info.rotation)) + '}';
    } catch (error) {
      errors.push('display: ' + this.errText(error as BusinessError));
    }
    fields.push('"display":' + displayJson);

    let localeJson: string = 'null';
    try {
      localeJson = '{"language":' + this.jsonStringOrNull(this.textOrNull(i18n.System.getSystemLanguage())) +
        ',"region":' + this.jsonStringOrNull(this.textOrNull(i18n.System.getSystemRegion())) + '}';
    } catch (error) {
      errors.push('locale: ' + this.errText(error as BusinessError));
    }
    fields.push('"locale":' + localeJson);

    fields.push('"colorMode":' + this.jsonQuote(this.colorModeName()));
    fields.push('"diagModeOn":' + (this.diagMode ? 'true' : 'false'));
    // P10-D：诊断关闭时强制空数组与 sampling=false；开启时导出本轮样本与摘要。
    fields.push('"samples":' + this.diagSamplesJson());
    fields.push('"samplesSummary":' + this.diagSamplesSummaryJson());
    fields.push('"sampling":' + (this.diagMode && this.diagSamples.length > 0 ? 'true' : 'false'));
    fields.push('"hasResult":' + (this.hasResult ? 'true' : 'false'));
    fields.push('"matrixN":' + this.n);
    fields.push('"errors":[' + errors.map((item: string): string => this.jsonQuote(item)).join(',') + ']');
    return '{' + fields.join(',') + '}';
  }

  /** P10-D：导出本轮采样；诊断关闭或没有样本时恒为 []。 */
  private diagSamplesJson(): string {
    if (!this.diagMode || this.diagSamples.length === 0) {
      return '[]';
    }
    const parts: string[] = [];
    for (let index = 0; index < this.diagSamples.length; ++index) {
      const sample: DiagEnvSample = this.diagSamples[index];
      parts.push('{"tMs":' + sample.tMs +
        ',"temperatureC":' + this.jsonNumberOrNull(sample.temperatureC) +
        ',"batterySOC":' + this.jsonNumberOrNull(sample.batterySOC) +
        ',"chargingStatus":' + this.jsonNumberOrNull(sample.chargingStatus) +
        ',"pluggedType":' + this.jsonNumberOrNull(sample.pluggedType) + '}');
    }
    return '[' + parts.join(',') + ']';
  }

  /** P10-D：从同批样本算摘要，温度只统计非 null 的采样。 */
  private diagSamplesSummaryJson(): string {
    const samples: DiagEnvSample[] = this.diagMode ? this.diagSamples : [];
    const count: number = samples.length;
    let minTempC: number | null = null;
    let maxTempC: number | null = null;
    let startTempC: number | null = null;
    let endTempC: number | null = null;
    let chargingChanges: number = 0;
    let previousCharging: number | null = null;
    for (let index = 0; index < samples.length; ++index) {
      const sample: DiagEnvSample = samples[index];
      if (sample.temperatureC !== null) {
        if (startTempC === null) {
          startTempC = sample.temperatureC;
        }
        endTempC = sample.temperatureC;
        if (minTempC === null || sample.temperatureC < minTempC) {
          minTempC = sample.temperatureC;
        }
        if (maxTempC === null || sample.temperatureC > maxTempC) {
          maxTempC = sample.temperatureC;
        }
      }
      if (sample.chargingStatus !== null) {
        if (previousCharging !== null && sample.chargingStatus !== previousCharging) {
          chargingChanges += 1;
        }
        previousCharging = sample.chargingStatus;
      }
    }
    return '{"count":' + count +
      ',"minTempC":' + this.jsonNumberOrNull(minTempC) +
      ',"maxTempC":' + this.jsonNumberOrNull(maxTempC) +
      ',"startTempC":' + this.jsonNumberOrNull(startTempC) +
      ',"endTempC":' + this.jsonNumberOrNull(endTempC) +
      ',"chargingChanges":' + chargingChanges + '}';
  }

  /**
   * 把应用版本名/版本号透传给原生诊断报告，替代 cpp 里硬编码的 version。
   * 具名导入直接调用 benchDiagSetAppInfo；旧包缺这个 NAPI 时会抛异常，catch 后返回说明，
   * 由调用方写进 env.errors——导出本身不能因此失败。返回空串表示成功。
   */
  private pushAppInfoToNative(): string {
    let versionName: string | null = null;
    let versionCode: number | null = null;
    try {
      const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
      versionName = this.textOrNull(info.versionName);
      versionCode = this.safeNumber(info.versionCode);
    } catch (error) {
      return 'appInfo: ' + this.errText(error as BusinessError);
    }
    if (versionName === null || versionCode === null) {
      return 'appInfo: versionName/versionCode unavailable';
    }
    try {
      benchDiagSetAppInfo(versionName, versionCode);
      return '';
    } catch (error) {
      return 'appInfo: benchDiagSetAppInfo failed: ' + this.errText(error as BusinessError);
    }
  }

  /**
   * 扫描整串判断是否为配平的 JSON 对象：字符串态内忽略括号、处理反斜杠转义，O(n) 一遍，不用正则。
   * 以下情况一律判失败：深度跌到负数、收尾深度不为 0、字符串未闭合、有尾随内容、首字符不是 {。
   */
  private isBalancedJsonObject(text: string): boolean {
    let depth: number = 0;
    let inString: boolean = false;
    let escaped: boolean = false;
    let closedAt: number = -1;
    let index: number = 0;
    while (index < text.length) {
      const ch: string = text.charAt(index);
      if (inString) {
        if (escaped) {
          escaped = false;
        } else if (ch === '\\') {
          escaped = true;
        } else if (ch === '"') {
          inString = false;
        }
      } else if (ch === '"') {
        inString = true;
      } else if (ch === '{') {
        depth += 1;
      } else if (ch === '}') {
        depth -= 1;
        if (depth < 0) {
          return false;
        }
        if (depth === 0) {
          closedAt = index;
        }
      }
      index += 1;
    }
    if (inString || escaped || depth !== 0 || closedAt < 0 || text.charAt(0) !== '{') {
      return false;
    }
    let tail: number = closedAt + 1;
    while (tail < text.length) {
      const rest: string = text.charAt(tail);
      if (rest !== ' ' && rest !== '\t' && rest !== '\n' && rest !== '\r') {
        return false;
      }
      tail += 1;
    }
    return true;
  }

  /**
   * 给原生诊断 JSON 追加 env 段：只做字符串拼接（不 parse 大文件），顶层 schema 原样保留。
   * 先整串扫一遍确认括号配平，再把 ,"env":{...} 插到最后一个 } 之前；其余字节不动。
   * 配平失败（native 输出被截断/损坏）不硬拼：输出 cl-diag-error 兜底 JSON，保证文件永远能 json.load。
   */
  private wrapDiagJson(native: string, appInfoError: string): string {
    const errors: string[] = [];
    if (appInfoError.length > 0) {
      errors.push(appInfoError);
    }
    const body: string = native.trim();
    let nativeSchema: string = '';
    const schemaPattern = new RegExp('"schema"\\s*:\\s*"([^"]*)"');
    const schemaHit = schemaPattern.exec(body);
    if (schemaHit !== null && schemaHit.length > 1) {
      nativeSchema = schemaHit[1];
    }
    if (nativeSchema.length === 0) {
      errors.push('native: schema field missing or unreadable');
    }
    if (!this.isBalancedJsonObject(body)) {
      errors.push('native: unbalanced JSON (bracket/quote scan failed); wrote cl-diag-error fallback');
      const fallbackEnv: string = this.buildEnvJson(errors, nativeSchema);
      const head: string = native.substring(0, 200);
      const tail: string = native.substring(Math.max(0, native.length - 200));
      return '{"schema":"cl-diag-error","reason":"native-unbalanced","nativeBytes":' + native.length +
        ',"nativeHead":' + this.jsonQuote(head) +
        ',"nativeTail":' + this.jsonQuote(tail) +
        ',"env":' + fallbackEnv + '}';
    }
    const env: string = this.buildEnvJson(errors, nativeSchema);
    // 插入点取原始串里最后一个 }（判定用去空白副本，输出保留原始字节，其余一概不动）。
    const cut: number = native.lastIndexOf('}');
    return native.substring(0, cut) + ',"env":' + env + native.substring(cut);
  }

  /** 反馈邮件模板：只填事实字段，报告 JSON 里已有的环境信息不重复抄。 */
  private mailTemplate(): string {
    return '【CoherencyLatency 反馈】\n' +
      '设备型号：\n' +
      '系统版本：\n' +
      '应用版本：\n' +
      '\n' +
      '问题现象：\n' +
      '复现步骤：\n' +
      ' 1. \n' +
      ' 2. \n' +
      ' 3. \n' +
      '\n' +
      '是否插电：\n' +
      '是否发热：\n' +
      '\n' +
      '（导出的 JSON 已作为附件：env 段含型号 / 系统 / 版本 / 电池 / 屏幕，run 段含本轮矩阵数据。）';
  }

  private toast(message: string): void {
    try {
      promptAction.showToast({ message: message, duration: 2000 });
    } catch (error) {
      this.savedMessage = message;
    }
  }

  private copyText(text: string, okText: string): void {
    if (text.length === 0) {
      return;
    }
    try {
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      pasteboard.getSystemPasteboard().setData(data).then(() => {
        this.toast(okText);
      }).catch((error: BusinessError) => {
        this.toast('复制失败：' + this.errText(error));
      });
    } catch (error) {
      this.toast('复制失败：' + this.errText(error as BusinessError));
    }
  }

  // -------------------------------------------------------------------------
  // 渲染辅助
  // -------------------------------------------------------------------------

  private countNaPairs(): number {
    let count: number = 0;
    for (let row = 0; row < this.n; ++row) {
      for (let column = 0; column < this.n; ++column) {
        if (row !== column) {
          const value: number = this.cells[row * this.n + column];
          if (Number.isNaN(value)) {
            count += 1;
          }
        }
      }
    }
    return count;
  }


  private measuredValues(): number[] {
    const values: number[] = [];
    for (let row = 0; row < this.n; ++row) {
      for (let column = 0; column < this.n; ++column) {
        if (row !== column) {
          const value: number = this.cells[row * this.n + column];
          if (!Number.isNaN(value) && value > 0) {
            values.push(value);
          }
        }
      }
    }
    return values;
  }

  private refreshStats(): void {
    let min: number = Number.POSITIVE_INFINITY;
    let max: number = Number.NEGATIVE_INFINITY;
    let sum: number = 0;
    let count: number = 0;
    for (let row = 0; row < this.n; ++row) {
      for (let column = 0; column < this.n; ++column) {
        if (row === column) {
          continue;
        }
        const value: number = this.cells[row * this.n + column];
        if (!Number.isNaN(value) && value > 0) {
          if (value < min) {
            min = value;
          }
          if (value > max) {
            max = value;
          }
          sum += value;
          count += 1;
        }
      }
    }
    if (count === 0) {
      this.statMin = 0;
      this.statMax = 0;
      this.statAverage = 0;
    } else {
      this.statMin = min;
      this.statMax = max;
      this.statAverage = sum / count;
    }
  }

  private minimum(): number {
    this.refreshStats();
    return this.statMin;
  }

  private maximum(): number {
    this.refreshStats();
    return this.statMax;
  }

  private average(): number {
    this.refreshStats();
    return this.statAverage;
  }

  private heatColor(value: number, min: number, max: number): string {
    if (max - min < 0.0001) {
      return '#12B76A';
    }
    const ratio: number = Math.max(0, Math.min(1, (value - min) / (max - min)));
    const green: number[] = [18, 183, 106];
    const yellow: number[] = [247, 144, 9];
    const red: number[] = [240, 68, 56];
    const from: number[] = ratio < 0.5 ? green : yellow;
    const to: number[] = ratio < 0.5 ? yellow : red;
    const weight: number = ratio < 0.5 ? ratio * 2 : (ratio - 0.5) * 2;
    const red_channel: number = Math.round(from[0] + (to[0] - from[0]) * weight);
    const green_channel: number = Math.round(from[1] + (to[1] - from[1]) * weight);
    const blue_channel: number = Math.round(from[2] + (to[2] - from[2]) * weight);
    return '#' + this.hexPair(red_channel) + this.hexPair(green_channel) + this.hexPair(blue_channel);
  }

  private hexPair(value: number): string {
    const text: string = value.toString(16);
    return text.length === 1 ? '0' + text : text;
  }

  // -------------------------------------------------------------------------
  // 主题：跟随系统深色 / 浅色
  // -------------------------------------------------------------------------

  private bgColor(): string {
    return this.darkMode ? '#121417' : '#F4F6F9';
  }

  private cardColor(): string {
    return this.darkMode ? '#1C1F24' : '#FFFFFF';
  }

  private textPrimary(): string {
    return this.darkMode ? '#E8EAED' : '#101828';
  }

  private textSecondary(): string {
    return this.darkMode ? '#A5ACB8' : '#667085';
  }

  private textTertiary(): string {
    return this.darkMode ? '#7C8492' : '#98A2B3';
  }

  private accentColor(): string {
    return this.darkMode ? '#3B82F6' : '#2563EB';
  }

  private accentDark(): string {
    return this.darkMode ? '#93B4FD' : '#1E40AF';
  }

  private accentBorder(): string {
    return this.darkMode ? '#2F4A7D' : '#BFD3FE';
  }

  /** 质量告警文字色（浅色深红 / 深色亮红），保持深浅色体系。 */
  private warnColor(): string {
    return this.darkMode ? '#F97066' : '#B42318';
  }

  private lineColor(): string {
    return this.darkMode ? '#333941' : '#E4E7EC';
  }

  private stopColor(): string {
    return this.darkMode ? '#262A30' : '#F2F4F7';
  }

  private cellEmptyColor(): string {
    return this.darkMode ? '#262A30' : '#F2F4F7';
  }

  private cellDiagonalColor(): string {
    return this.darkMode ? '#23272D' : '#EEF2F6';
  }

  private cellText(row: number, column: number): string {
    if (row === column) {
      return 'x';
    }
    const value: number = this.cells[row * this.n + column];
    if (Number.isNaN(value)) {
      return 'N/A';
    }
    if (value <= 0) {
      return '·';
    }
    return value.toFixed(1);
  }

  private cellBackground(row: number, column: number): string {
    if (row === column) {
      return this.cellDiagonalColor();
    }
    const value: number = this.cells[row * this.n + column];
    if (Number.isNaN(value)) {
      return '#D92D20';
    }
    if (value <= 0) {
      return this.cellEmptyColor();
    }
    return this.heatColor(value, this.minimum(), this.maximum());
  }

  private cellForeground(row: number, column: number): string {
    if (row === column) {
      return this.textTertiary();
    }
    const value: number = this.cells[row * this.n + column];
    if (Number.isNaN(value)) {
      return '#FFFFFF';
    }
    if (value <= 0) {
      return this.textTertiary();
    }
    return '#FFFFFF';
  }

  private indices(): number[] {
    const list: number[] = [];
    for (let index = 0; index < this.n; ++index) {
      list.push(index);
    }
    return list;
  }

  private elapsedSeconds(): number {
    if (this.startMillis === 0) {
      return 0;
    }
    return (Date.now() - this.startMillis) / 1000;
  }

  private timestamp(): string {
    const now: Date = new Date();
    const pad = (value: number): string => value < 10 ? '0' + value : '' + value;
    return '' + now.getFullYear() + pad(now.getMonth() + 1) + pad(now.getDate()) +
      '_' + pad(now.getHours()) + pad(now.getMinutes()) + pad(now.getSeconds());
  }

  private describeError(code: number): string {
    if (code === 1) {
      return '已有测试在运行';
    }
    if (code === 2) {
      return '核心数无效';
    }
    if (code === 3) {
      return '迭代次数无效';
    }
    if (code === 4) {
      return '采样轮数无效';
    }
    if (code === 6) {
      return '无法创建测量线程';
    }
    return '原生错误 ' + code;
  }

  // -------------------------------------------------------------------------
  // 界面
  // -------------------------------------------------------------------------

  @Builder
  private sectionTitle(label: string) {
    Text(label)
      .fontSize(this.isWideTall() ? 12.5 : 12)
      .fontWeight(FontWeight.Medium)
      .fontColor(this.textTertiary())
      .letterSpacing(1)
      .margin({ bottom: 8 })
  }

  @Builder
  private infoCard() {
    Column() {
      this.sectionTitle('设备信息')
      Text(this.logicalCores + ' 个逻辑线程 · ' + this.cacheLine + ' B 缓存行 · ' + this.abi)
        .fontSize(this.isCompact() ? 11.5 : (this.isWideTall() ? 13.5 : 13))
        .fontColor(this.textSecondary())
        .fontFamily('monospace')
        .textAlign(TextAlign.Start)
        .width('100%')
      if (this.physicalCount > 0) {
        Text('物理核 ' + this.physicalCount + ' 个' + (this.hasSmt ?
          ' · 同核超线程：' + this.smtText : ''))
          .fontSize(this.isCompact() ? 10 : (this.isWideTall() ? 12.5 : 11.5))
          .fontColor(this.textSecondary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.n < this.logicalCores) {
        Text('可稳定绑定 ' + this.n + ' 个线程，另有 ' +
          (this.logicalCores - this.n) + ' 个线程未纳入矩阵（系统限制）')
          .fontSize(this.isCompact() ? 10 : (this.isWideTall() ? 12.5 : 11.5))
          .fontColor(this.textTertiary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.hasSmt) {
        Text('测量对象：' + this.coreLabel() + ' 共 ' + this.n + ' 个逻辑线程；同核两个线程之间的延迟通常约 25 ns（22–28 ns）')
          .fontSize(this.isCompact() ? 10 : (this.isWideTall() ? 12.5 : 11.5))
          .fontColor(this.textTertiary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      Text('固定参数：' + this.n + ' 个逻辑线程 · 1,000,000 次 · 3 轮 · Bounce')
        .fontSize(this.isCompact() ? 10 : (this.isWideTall() ? 12.5 : 11.5))
        .fontColor(this.textTertiary())
        .textAlign(TextAlign.Start)
        .margin({ top: 6 })
        .width('100%')
      Text(this.versionText)
        .fontSize(this.isCompact() ? 9.5 : (this.isWideTall() ? 11.5 : 11))
        .fontColor(this.textTertiary())
        .textAlign(TextAlign.Start)
        .margin({ top: 4 })
        .width('100%')
    }
    .alignItems(HorizontalAlign.Start)
    .padding(this.isCompact() ? (this.roundScreen ? 10 : 12) : 16)
    .width('100%')
    .backgroundColor(this.cardColor())
    .borderRadius(this.isCompact() ? 10 : 14)
    .margin({ top: this.isCompact() ? 10 : 16 })
  }

  @Builder
  private matrixCard() {
    Column() {
      Row() {
        Text(this.isCompact() ? '最终结果 · ns/op' : this.caption)
          .fontSize(this.isCompact() ? 10.5 : (this.isWideTall() ? 13 : 12))
          .fontWeight(FontWeight.Medium)
          .fontColor(this.textTertiary())
          .letterSpacing(this.isCompact() ? 0 : 1)
          .layoutWeight(1)
        Blank()
        Text(this.donePairs + '/' + Math.max(0, this.totalPairs) + ' 次')
          .fontSize(11.5)
          .fontColor(this.textTertiary())
      }
      .width('100%')
      .margin({ bottom: 10 })

      Scroll() {
        Row() {
        Column() {
          Row() {
            Text('')
              .width(this.matrixLabelWidth())
            ForEach(this.indices(), (column: number) => {
              Text(this.coreHeading(column))
                .fontSize(this.matrixHeaderFontSize())
                .fontColor(this.textTertiary())
                .width(this.matrixCellWidth())
                .textAlign(TextAlign.Center)
                .margin({ right: this.matrixCellGap() })
            }, (column: number) => 'h' + column)
          }
          .margin({ bottom: 4 })

          ForEach(this.indices(), (row: number) => {
            Row() {
              Text(this.coreHeading(row))
                .fontSize(this.matrixHeaderFontSize())
                .fontColor(this.textTertiary())
                .width(this.matrixLabelWidth())
              ForEach(this.indices(), (column: number) => {
                Text(this.cellText(row, column))
                  .fontSize(this.matrixFontSize())
                  .fontColor(this.cellForeground(row, column))
                  .backgroundColor(this.cellBackground(row, column))
                  .borderRadius(5)
                  .width(this.matrixCellWidth())
                  .height(this.matrixCellHeight())
                  .textAlign(TextAlign.Center)
                  .margin({ right: this.matrixCellGap(), bottom: 3 })
              }, (column: number) => 'c' + row + '_' + column)
            }
          }, (row: number) => 'r' + row)
        }
        .alignItems(HorizontalAlign.Start)
        }
        .width('100%')
        .justifyContent((this.isWide() || this.viewWidth >= 600) ? FlexAlign.Center : FlexAlign.Start)
      }
      .scrollable(ScrollDirection.Horizontal)
      .scrollBar(BarState.Off)
      .width('100%')

      Row() {
        if (!this.isCompact()) {
          Text('低').fontSize(10.5).fontColor(this.textTertiary())
          Row()
            .width(72)
            .height(6)
            .borderRadius(3)
            .linearGradient({
              angle: 90,
              colors: [['#12B76A', 0.0], ['#F79009', 0.5], ['#F04438', 1.0]]
            })
            .margin({ left: 6, right: 6 })
          Text('高').fontSize(10.5).fontColor(this.textTertiary())
          Blank()
        }
        Text(this.isCompact() ?
          ('平均 ' + this.average().toFixed(1) + ' · 最大 ' + this.maximum().toFixed(1) + ' ns') :
          ('平均 ' + this.average().toFixed(1) + ' · 最小 ' + this.minimum().toFixed(1) +
            ' · 最大 ' + this.maximum().toFixed(1) + ' ns'))
          .fontSize(this.isCompact() ? 9.5 : 10.5)
          .fontColor(this.textSecondary())
      }
      .width('100%')
      .margin({ top: 10 })

      if (this.countNaPairs() > 0) {
        Text('N/A = 该线程对未能精确绑定到指定逻辑线程')
          .fontSize(11)
          .fontColor(this.textTertiary())
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.hasSmt) {
        Text('带 * 的线程互为同核超线程（' + this.smtText + '）；这些格子通常约 25 ns（22–28 ns）')
          .fontSize(11)
          .fontColor(this.textTertiary())
          .margin({ top: 6 })
          .width('100%')
      }
    }
    .alignItems(HorizontalAlign.Start)
    .padding(this.isCompact() ? (this.roundScreen ? 8 : 10) :
      (this.isWideTall() ? 14 : (this.n >= 9 ? 8 : 12)))
    .width('100%')
    .backgroundColor(this.cardColor())
    .borderRadius(this.isCompact() ? 10 : 14)
    .margin({ top: this.isCompact() ? 10 : 16 })
  }


  // -------------------------------------------------------------------------
  // 响应式页面骨架：单屏/双屏单列，三屏/平板/2in1 双列
  // -------------------------------------------------------------------------

  @Builder
  private pageHeader() {
    Text('CoherencyLatency')
      .fontSize(this.isCompact() ? (this.roundScreen ? 19 : 17) : (this.isWideTall() ? 28.5 : 27))
      .fontWeight(FontWeight.Bold)
      .fontColor(this.textPrimary())
      .textAlign(this.isCompact() ? TextAlign.Center : TextAlign.Start)
      .width('100%')
    Text(this.isCompact() && this.roundScreen ? '缓存一致性延迟测试' : '缓存一致性延迟测试 · HarmonyOS 原生版')
      .fontSize(this.isCompact() ? (this.roundScreen ? 10 : 9.5) : (this.isWideTall() ? 14 : 13))
      .fontColor(this.textSecondary())
      .textAlign(this.isCompact() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: 2 })
      .width('100%')
  }

  @Builder
  private actionSection() {
    Row() {
      Button(this.running ? '测试中…' : '开始测试')
        .fontSize(this.isCompact() ? 14 : 15)
        .fontWeight(FontWeight.Bold)
        .fontColor('#FFFFFF')
        .backgroundColor(this.accentColor())
        .borderRadius(12)
        .height(this.btnHeight())
        .layoutWeight(this.isCompact() ? 3 : 2)
        .id('btn_start')
        .border({ width: this.tvMode && this.focusKey === 'start' ? 3 : 0, color: '#FFFFFF' })
        .focusable(this.tvMode)
        .defaultFocus(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'start'; })
        .enabled(!this.running && this.n >= 2)
        .opacity(this.running || this.n < 2 ? 0.45 : 1)
        .onClick(() => {
          this.startTest();
        })

      Button('停止')
        .fontSize(this.isCompact() ? 13 : 15)
        .padding(this.isCompact() ? { left: 2, right: 2 } : { left: 16, right: 16 })
        .fontWeight(FontWeight.Bold)
        .fontColor(this.textPrimary())
        .backgroundColor(this.stopColor())
        .borderRadius(12)
        .border({ width: this.tvMode && this.focusKey === 'stop' ? 3 : 1, color: this.tvMode && this.focusKey === 'stop' ? '#FFFFFF' : this.lineColor() })
        .height(this.btnHeight())
        .layoutWeight(this.isCompact() ? 2 : 1)
        .margin({ left: 10 })
        .id('btn_stop')
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'stop'; })
        .enabled(this.running)
        .opacity(this.running ? 1 : 0.5)
        .onClick(() => {
          this.stopTest();
        })
    }
    .width('100%')
    .margin({ top: this.isCompact() ? 10 : 16 })

    Stack({ alignContent: Alignment.Start }) {
      Progress({ value: this.donePairs, total: Math.max(1, this.totalPairs), type: ProgressType.Linear })
        .color(this.accentColor())
        .backgroundColor(this.lineColor())
        .height(6)
        .width('100%')
      if (this.running) {
        // 测试进行中保持界面持续出帧。部分设备的电源/调度策略会把长时间
        // 静止的窗口当成空闲，并在此时收紧绑核窗口；displaySync 以 120 fps
        // 主动请求 vsync，同时每次回调都改变一个真实绘制的极小文本，确保
        // 系统看到的是持续动画而不是静止窗口，用户不必靠手指滑动来维持。
        Text(this.framePulse.toString())
          .fontSize(1)
          .width(1)
          .height(1)
          .opacity(0.02)
          .position({ x: 0, y: 0 })
      }
    }
    .height(6)
    .width('100%')
    .margin({ top: 18 })

    Text(this.statusText)
      .fontSize(this.isCompact() ? 11 : 12.5)
      .fontColor(this.textSecondary())
      .textAlign(TextAlign.Start)
      .margin({ top: this.isCompact() ? 6 : 8 })
      .width('100%')

    if (this.qualityText.length > 0) {
      Text('⚠ ' + this.qualityText)
        .fontSize(11.5)
        .fontColor(this.warnColor())
        .textAlign(TextAlign.Start)
        .margin({ top: 6 })
        .width('100%')
    }

    if (this.tvMode) {
      Text('遥控器：方向键移动焦点 · OK 键确认')
        .fontSize(11.5)
        .fontColor(this.textTertiary())
        .margin({ top: 4 })
        .width('100%')
    }
  }

  @Builder
  private exportSection() {
    Row() {
      Button('复制 CSV')
        .fontSize(this.isWideTall() ? 17 : 15)
        .fontWeight(FontWeight.Bold)
        .fontColor(this.accentColor())
        .backgroundColor(this.cardColor())
        .borderRadius(12)
        .border({ width: this.tvMode && this.focusKey === 'csv' ? 3 : 1, color: this.tvMode && this.focusKey === 'csv' ? '#FFFFFF' : this.accentBorder() })
        .height(this.btnHeight())
        .layoutWeight(1)
        .id('btn_csv')
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'csv'; })
        .enabled(this.hasResult && !this.running)
        .opacity(this.hasResult && !this.running ? 1 : 0.5)
        .onClick(() => {
          this.copyCsv();
        })

      Button('另存一份')
        .fontSize(this.isWideTall() ? 17 : 15)
        .fontWeight(FontWeight.Bold)
        .fontColor(this.accentDark())
        .backgroundColor(this.cardColor())
        .borderRadius(12)
        .border({ width: this.tvMode && this.focusKey === 'save' ? 3 : 1, color: this.tvMode && this.focusKey === 'save' ? '#FFFFFF' : this.accentBorder() })
        .height(this.btnHeight())
        .layoutWeight(1)
        .margin({ left: 10 })
        .id('btn_save')
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'save'; })
        .enabled(this.hasResult && !this.running)
        .opacity(this.hasResult && !this.running ? 1 : 0.5)
        .onClick(() => {
          this.exportAgain().catch((error: BusinessError) => {
            this.savedMessage = '保存失败：' + error.message;
          });
        })
    }
    .width('100%')
    .margin({ top: 12 })

    Row() {
      Button(this.diagMode ? '诊断模式 · 已开启' : '诊断模式 · 已关闭')
        .fontSize(this.isWideTall() ? 17 : 15)
        .fontWeight(FontWeight.Bold)
        .fontColor(this.diagMode ? '#FFFFFF' : this.accentDark())
        .backgroundColor(this.diagMode ? this.accentColor() : this.cardColor())
        .borderRadius(12)
        .border({
          width: this.tvMode && this.focusKey === 'diagmode' ? 3 : (this.diagMode ? 0 : 1),
          color: this.tvMode && this.focusKey === 'diagmode' ? '#FFFFFF' : this.accentBorder()
        })
        .height(this.btnHeight())
        .layoutWeight(1)
        .id('btn_diagmode')
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'diagmode'; })
        .enabled(!this.running)
        .opacity(this.running ? 0.5 : 1)
        .animation({ duration: 180, curve: Curve.EaseInOut })
        .onClick(() => {
          if (!this.running) {
            this.diagMode = !this.diagMode;
          }
        })

      Button(this.hasResult ? '导出诊断报告' : '导出环境快照')
        .fontSize(this.isWideTall() ? 17 : 15)
        .fontWeight(FontWeight.Bold)
        .fontColor(this.accentDark())
        .backgroundColor(this.cardColor())
        .borderRadius(12)
        .border({ width: this.tvMode && this.focusKey === 'diag' ? 3 : 1, color: this.tvMode && this.focusKey === 'diag' ? '#FFFFFF' : this.accentBorder() })
        .height(this.btnHeight())
        .layoutWeight(1)
        .margin({ left: 10 })
        .id('btn_diag')
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
        .onFocus(() => { this.focusKey = 'diag'; })
        .enabled(!this.running)
        .opacity(this.running ? 0.5 : 1)
        .onClick(() => {
          this.exportDiag().catch((error: BusinessError) => {
            this.savedMessage = '保存失败：' + error.message;
          });
        })
    }
    .width('100%')
    .margin({ top: 10 })

    Text(this.hasResult
      ? '诊断模式开启后记录逐格明细，测试会略慢；跑完可导出报告发给开发者定位问题。'
      : '还没跑测试，导出的只是设备与环境快照（型号 / 系统 / 版本 / 电池 / 屏幕 / 语言），不含矩阵数据；建议先跑一轮再导出，报告更完整。')
      .fontSize(this.isWideTall() ? 12.5 : 11.5)
      .fontColor(this.textTertiary())
      .margin({ top: 6 })
      .width('100%')

    Text(this.savedMessage)
      .fontSize(this.isWideTall() ? 12.5 : 11.5)
      .fontColor(this.textTertiary())
      .margin({ top: 6 })
      .width('100%')

    Text('数值是每次原子操作的往返延迟，越低越好。导出后可导入表格软件。')
      .fontSize(this.isWideTall() ? 12.5 : 11.5)
      .fontColor(this.textTertiary())
      .margin({ top: 18 })
      .width('100%')
  }

  @Builder
  private footerSection() {
    Row() {
      Text('关于')
        .fontSize(this.isWideTall() ? 13 : 12)
        .fontColor(this.textSecondary())
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onClick(() => {
          this.aboutDlg = 1;
        })
      Text('·').fontSize(this.isWideTall() ? 13 : 12).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('开源许可')
        .fontSize(this.isWideTall() ? 13 : 12)
        .fontColor(this.textSecondary())
        .onClick(() => {
          this.showFullLicense = false;
          this.aboutDlg = 2;
        })
      Text('·').fontSize(this.isWideTall() ? 13 : 12).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('隐私说明')
        .fontSize(this.isWideTall() ? 13 : 12)
        .fontColor(this.textSecondary())
        .onClick(() => {
          this.aboutDlg = 3;
        })
      Text('·').fontSize(this.isWideTall() ? 13 : 12).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('问题反馈')
        .fontSize(this.isWideTall() ? 13 : 12)
        .fontColor(this.textSecondary())
        .focusable(this.tvMode)
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onClick(() => {
          this.showFullLicense = false;
          this.aboutDlg = 4;
        })
    }
    .width('100%')
    .alignItems(VerticalAlign.Center)
    .margin({ top: 10 })

  }

  /** 问题反馈正文：步骤说明 + 可复制邮箱 + 直接导出 + 可复制邮件模板，复用现有覆盖层与 exportDiag。 */
  @Builder
  private feedbackBody() {
    Column() {
      Text('三步提交：')
        .fontSize(12.5)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.textPrimary())
        .width('100%')

      Text('① 点下面的「导出诊断报告」，把 JSON 存到你能找到的位置（跑过测试的话建议顺手导出 CSV 表格）。')
        .fontSize(12.5)
        .fontColor(this.textPrimary())
        .lineHeight(20)
        .margin({ top: 6 })
        .width('100%')

      Text('② 用邮件客户端把导出的文件当附件，发到下面这个邮箱。')
        .fontSize(12.5)
        .fontColor(this.textPrimary())
        .lineHeight(20)
        .margin({ top: 6 })
        .width('100%')

      Text('③ 主题建议：[CoherencyLatency] 设备型号 + 问题简述；正文可直接粘贴下面的模板。')
        .fontSize(12.5)
        .fontColor(this.textPrimary())
        .lineHeight(20)
        .margin({ top: 6 })
        .width('100%')

      Row() {
        Text(FEEDBACK_EMAIL)
          .id('txt_mail')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.accentDark())
          .copyOption(CopyOptions.LocalDevice)
          .layoutWeight(1)
        Button('复制邮箱')
          .id('btn_copy_mail')
          .fontSize(12.5)
          .height(34)
          .margin({ left: 8 })
          .onClick(() => {
            this.copyText(FEEDBACK_EMAIL, '邮箱已复制');
          })
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)
      .margin({ top: 10 })
      .padding(10)
      .backgroundColor(this.darkMode ? '#1F2329' : '#F7F8FA')
      .borderRadius(8)

      Button('导出诊断报告')
        .id('btn_feedback_export')
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .width('100%')
        .height(42)
        .margin({ top: 12 })
        .enabled(!this.running)
        .opacity(this.running ? 0.5 : 1)
        .onClick(() => {
          this.exportDiag().catch((error: BusinessError) => {
            this.savedMessage = '保存失败：' + error.message;
          });
        })

      Text('邮件模板（长按可选中复制，或点下面的按钮）')
        .fontSize(12)
        .fontColor(this.textTertiary())
        .margin({ top: 14 })
        .width('100%')

      Text(this.mailTemplate())
        .id('txt_mail_template')
        .fontSize(12.5)
        .fontColor(this.textPrimary())
        .lineHeight(20)
        .copyOption(CopyOptions.LocalDevice)
        .width('100%')
        .padding(10)
        .backgroundColor(this.darkMode ? '#1F2329' : '#F7F8FA')
        .borderRadius(8)
        .margin({ top: 6 })

      Button('复制模板')
        .id('btn_copy_template')
        .fontSize(12.5)
        .height(36)
        .margin({ top: 8 })
        .onClick(() => {
          this.copyText(this.mailTemplate(), '模板已复制');
        })

      Text('隐私：本应用不联网、不会自动上传。报告只在你点导出时写到你自选的位置，发不发、发给谁由你决定。')
        .fontSize(12)
        .fontColor(this.textTertiary())
        .lineHeight(18)
        .margin({ top: 14 })
        .width('100%')

      Text('没跑过测试也能导出：这时文件里是设备与环境快照（型号 / 系统 / 版本 / 电池 / 屏幕 / 语言），没有矩阵数据；先跑一轮再导出，报告更完整。')
        .fontSize(12)
        .fontColor(this.textTertiary())
        .lineHeight(18)
        .margin({ top: 8 })
        .width('100%')
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }

  /** 关于 / 开源许可 / 隐私说明 / 问题反馈：全屏遮罩 + 居中卡片，脱离文档流，开关不改变正文布局。 */
  @Builder
  private aboutOverlay() {
    Stack() {
      Column()
        .width('100%')
        .height('100%')
        .backgroundColor('#66000000')
        .onClick(() => {
          this.aboutDlg = 0;
          this.showFullLicense = false;
        })
      Column() {
        Text(this.aboutTitle())
          .fontSize(16)
          .fontWeight(FontWeight.Bold)
          .fontColor(this.textPrimary())
          .width('100%')
        Scroll() {
          Column() {
            if (this.aboutDlg === 4) {
              this.feedbackBody()
            } else {
              Text(this.aboutDlg === 2 && !this.showFullLicense ?
                this.aboutBody().split('\n\n').slice(0, 1).join('\n\n') + '\n\n' +
                'Copyright (c) 2021 CapFrameX\n\n' +
                '本应用基于 MicroBenchX（MIT 许可）修改，许可全文见下。' : this.aboutBody())
                .fontSize(12.5)
                .fontColor(this.textPrimary())
                .lineHeight(20)
                .copyOption(CopyOptions.LocalDevice)
                .width('100%')
              if (this.aboutDlg === 2 && !this.showFullLicense) {
                Button('展开许可全文')
                  .fontSize(13)
                  .height(36)
                  .margin({ top: 12 })
                  .onClick(() => {
                    this.showFullLicense = true;
                  })
              }
            }
          }
          .alignItems(HorizontalAlign.Start)
          .width('100%')
        }
        .align(Alignment.Top)
        .width('100%')
        .constraintSize({ maxHeight: Math.max(120, Math.min(560, this.viewHeight > 0 ? this.viewHeight - 120 : 560) - 132) })
        .margin({ top: 12 })
        .scrollBar(BarState.Auto)
        Button('关闭')
          .fontSize(14)
          .width('100%')
          .height(42)
          .margin({ top: 12 })
          .id('btn_dlg_close')
          .onClick(() => {
            this.aboutDlg = 0;
            this.showFullLicense = false;
          })
      }
      .alignItems(HorizontalAlign.Start)
      .padding(20)
      .width(Math.min(560, this.viewWidth - 48))
      .constraintSize({ maxHeight: Math.min(560, this.viewHeight > 0 ? this.viewHeight - 120 : 560) })
      .backgroundColor(this.cardColor())
      .borderRadius(14)
      .border({ width: 1, color: this.darkMode ? '#2A2E35' : '#E4E7EC' })
      .shadow({ radius: 24, color: '#40000000', offsetY: 8 })
    }
    .width('100%')
    .height('100%')
    .transition(TransitionEffect.OPACITY.animation({ duration: 180 }))
  }

  @Builder
  private narrowBody() {
    Column() {
      if (this.isCompact()) {
        // 圆形表盘：先给主操作，再给矩阵，设备信息后置，避免一屏只见说明。
        this.actionSection()
        this.matrixCard()
        this.infoCard()
      } else {
        this.infoCard()
        this.actionSection()
        this.matrixCard()
      }
      this.exportSection()
      this.footerSection()
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }

  @Builder
  private wideBody() {
    Row() {
      Column() {
        this.infoCard()
        this.actionSection()
        this.exportSection()
        this.footerSection()
      }
      .layoutWeight(1)
      .constraintSize({ maxWidth: this.wideLeftMax() })
      .alignItems(HorizontalAlign.Start)

      Column() {
        this.matrixCard()
      }
      .layoutWeight(2)
      .margin({ left: 24 })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
    .alignItems(VerticalAlign.Top)
  }

  build() {
    Stack() {
      Row() {
        Scroll(this.scroller) {
          Column() {
            this.pageHeader()
            if (this.isWide()) {
              this.wideBody()
            } else {
              this.narrowBody()
            }
          }
          .alignItems(HorizontalAlign.Start)
          .width('100%')
          .constraintSize({ minHeight: '100%' })
          .padding({
            left: this.isCompact() ? this.watchPadding() : (this.isWide() ? 24 : (this.n >= 9 ? 10 : 16)),
            right: this.isCompact() ? this.watchPadding() : (this.isWide() ? 24 : (this.n >= 9 ? 10 : 16)),
            top: (this.isCompact() ? (this.roundScreen ? 26 : 14) : 18) + this.statusBarHeight,
            bottom: (this.isCompact() ? (this.roundScreen ? 30 : 18) : 30) + this.navBarHeight
          })
        }
        .width('100%')
        .height('100%')
        .constraintSize({ maxWidth: this.isWide() ? 1180 : 620 })
        .scrollBar(BarState.Auto)
      }
      .width('100%')
      .height('100%')
      .justifyContent(FlexAlign.Center)
      .backgroundColor(this.bgColor())

      if (this.aboutDlg > 0) {
        this.aboutOverlay()
      }
    }
    .width('100%')
    .height('100%')
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
    .backgroundColor(this.bgColor())
    .onKeyEvent((event: KeyEvent) => {
      if (this.tvMode && event.type === KeyType.Down) {
        this.onTvKey(event.keyCode);
      }
    })
    .onAreaChange((oldValue: Area, newValue: Area) => {
      const width: number = Number(newValue.width);
      if (!Number.isNaN(width) && width > 0) {
        this.pendingWidth = width;
        if (this.resizeTimer !== -1) {
          clearTimeout(this.resizeTimer);
        }
        this.resizeTimer = setTimeout(() => {
          this.viewWidth = this.pendingWidth;
          this.resizeTimer = -1;
        }, 150);
      }
      const height: number = Number(newValue.height);
      if (!Number.isNaN(height) && height > 0) {
        this.viewHeight = height;
      }
    })
  }
}
