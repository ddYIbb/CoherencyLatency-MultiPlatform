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
/** 双列布局断点（vp）：>= 840 vp 切两列（三屏态 / 平板 / 2in1 自由窗口）。 */
const WIDE_BREAKPOINT_VP: number = 840;
/** 手机形态阈值：窗口短边（或物理屏短边）< 600 vp 视为手机，锁竖屏。 */
const PHONE_SHORT_SIDE_VP: number = 600;
/** 窗口尺寸稳定多久后重新判定方向：旋转 / 折叠动画期间会连发 shape change。 */
const ORIENT_SETTLE_MS: number = 260;
/**
 * task-207 R4-robust：PORTRAIT 下发后的校验点间隔（ms）。前三次正好落在 +450 / +1200 / +2500 ms，
 * 第四次是兜底（+5000 ms）；单次形态变化最多重试 ORIENT_RETRY_MAX 次，绝不允许无限重试。
 */
const ORIENT_RETRY_GAPS: number[] = [450, 750, 1300, 2500];
const ORIENT_RETRY_MAX: number = 4;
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
  /** 诊断轮是否已跑完（诊断模式开启 + 本轮结果有效）：导出按钮的唯一解锁条件。 */
  @State private diagRoundDone: boolean = false;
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
  /** task-241：导航条（手势条）的真实高度（vp），不带 car 门控。
   *  手机手势导航下 TYPE_SYSTEM.bottomRect 恒为 0，导航条只从 TYPE_NAVIGATION_INDICATOR 暴露，
   *  单列版式的底部留白靠 navIndicatorPad() 兜底。 */
  @State private navIndicatorHeight: number = 0;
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
  /**
   * task-208：显式交叉淡化的"残影"状态。旧版式作为一层残影叠在新版式之上淡出，
   * 两层都铺满同一个 Stack，所以换树这一帧在视觉上由不透明的残影遮住，不会看到硬切。
   */
  @State private pageGhostOn: boolean = false;
  @State private pageGhostWide: boolean = false;
  @State private pageGhostAlpha: number = 0;
  @State private btnGhostOn: boolean = false;
  @State private btnGhostStacked: boolean = false;
  @State private btnGhostAlpha: number = 0;
  /**
   * task-224：残影淡出时长 260 → 320 ms。30 fps 宿主抓帧下 260 ms 只有 7~8 帧，
   * 838.95↔842.11 这种「一帧跨过去」的断点看不出交叉淡化；320 ms 配 8 ms 步进 = 40 步。
   */
  private fadeMs: number = 320;
  private pageFadeTimer: number = -1;
  private btnFadeTimer: number = -1;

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
  /** 方向重判定时器：窗口尺寸稳定后再下发，避开旋转 / 折叠的过渡帧。 */
  private orientTimer: number = -1;
  /** 最近一次下发的方向数值；-1 = 还没发过，-2 = 2in1 电脑形态跳过。 */
  private lastOrientation: number = -1;
  /** task-202 R4：形状变化后强制复核一次窗口状态（悬浮窗 / 分屏不许锁竖屏），否则目标不变会被去重掉。 */
  private orientRecheck: boolean = false;
  /** task-202 R4：上一次真正下发成功的朝向；-1 = 尚未下发。复核后目标没变就不再重复下发。 */
  private lastSentOrientation: number = -1;
  /** task-207 R4-robust：PORTRAIT 校验重试定时器；-1 = 当前没有待执行的校验。 */
  private orientRetryTimer: number = -1;
  /** task-207 R4-robust：本次形态变化已经重试过几次（上限 ORIENT_RETRY_MAX = 4）。 */
  private orientRetryCount: number = 0;
  /** 小屏（手表）点开始后自动滚到矩阵，省掉一次手动滑动。 */
  private scroller: Scroller = new Scroller();
  private leftScroller: Scroller = new Scroller();
  private rightScroller: Scroller = new Scroller();
  /** task-223 D1：弹层内容自己的滚动器（遥控器上下键驱动）+ 打开弹层的页脚项（关闭后还焦点）。 */
  private dlgScroller: Scroller = new Scroller();
  private dlgOpener: string = 'about';
  /** task-263：手表按钮行顶边（滚动内容坐标系，vp）。由 actionRow 的 onAreaChange 实测，
   *  只用于夹紧运行期自动滚动量；-1 表示尚未测到。 */
  private actionRowTop: number = -1;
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
    this.applyOrientation();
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
      // task-216：导出按钮在 canExportDiag() 为假时是禁用的。对禁用节点 requestFocus 会静默失败，
      // 于是 focusKey 已前进到 'diag'、真实焦点却停在「诊断模式」：遥控器要多按一次方向键才动，
      // 白色焦点框还会画到一个禁用按钮上（5561 实测）。只把「当前启用」的项放进环。
      if (this.canExportDiag()) {
        list.push('diag');
      }
      // task-223 D1：页脚四个入口也进环 —— 电视没有触摸，只能靠遥控器打开弹层。
      list.push('about');
      list.push('license');
      list.push('privacy');
      list.push('feedback');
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
    if (key === 'about') {
      return 'btn_about';
    }
    if (key === 'license') {
      return 'btn_license';
    }
    if (key === 'privacy') {
      return 'btn_privacy';
    }
    if (key === 'feedback') {
      return 'btn_feedback';
    }
    if (key === 'dlgclose') {
      return 'btn_dlg_close';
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

  /** task-216：状态切换后把真实焦点拉回环内（原实现只在按键时 requestFocus）。 */
  private tvSyncFocus(): void {
    if (!this.tvMode) {
      return;
    }
    const order: string[] = this.tvFocusOrder();
    if (order.indexOf(this.focusKey) < 0) {
      this.focusKey = order[0];
    }
    this.tvApplyFocus();
  }

  /** 状态提交后再落焦：同一 tick 里 .enabled() 尚未生效，requestFocus 会打到刚被禁用的节点上。 */
  private tvScheduleSyncFocus(): void {
    if (!this.tvMode) {
      return;
    }
    setTimeout(() => {
      this.tvSyncFocus();
    }, 60);
  }

  /**
   * task-223 D1：电视上打开弹层后把焦点送进「关闭」。与 tvScheduleSyncFocus() 同一套路：状态提交后
   * 60 ms 再落焦，否则同一 tick 里弹层节点还没挂上，requestFocus 会打到遮罩后面的按钮上。
   */
  private tvOpenDlg(id: number, opener: string): void {
    if (id === 2 || id === 4) {
      this.showFullLicense = false;
    }
    this.dlgOpener = opener;
    this.focusKey = 'dlgclose';
    this.aboutDlg = id;
    setTimeout(() => {
      if (this.aboutDlg <= 0) {
        return;
      }
      try {
        this.getUIContext().getFocusController().requestFocus('btn_dlg_close');
      } catch (error) {
      }
    }, 60);
  }

  /** task-223 D1：关闭弹层并把焦点还给打开它的页脚项；非电视走原来的关闭逻辑。 */
  private tvCloseDlg(): void {
    if (this.aboutDlg <= 0) {
      return;
    }
    this.aboutDlg = 0;
    this.showFullLicense = false;
    if (!this.tvMode) {
      return;
    }
    this.focusKey = this.dlgOpener;
    setTimeout(() => {
      this.tvSyncFocus();
    }, 60);
  }

  /**
   * task-223 D1：弹层打开时的遥控器按键。OK / 返回 = 关闭，上 / 下 = 滚动弹层内容，其余键吞掉，
   * 绝不落到遮罩后面的按钮上（只由根节点在 tvMode 且 aboutDlg > 0 时调用）。
   */
  private onTvDlgKey(code: number): void {
    if (code === 2054 || code === 2055 || code === 2016 || code === 23 || code === 2) {
      // task-227：焦点在「展开许可全文」上时，OK 是「展开」而不是「关闭」；返回键（2）仍然只关闭。
      if (code !== 2 && this.focusKey === 'dlgexpand' && this.tvCanExpand()) {
        this.showFullLicense = true;
        this.tvAfterExpand();
        return;
      }
      this.tvCloseDlg();
    } else if (code === 2013) {
      this.dlgScroller.scrollBy(0, 120);
    } else if (code === 2012) {
      this.dlgScroller.scrollBy(0, -120);
    } else if (code === 2015 || code === 2014) {
      // task-227：左右键在「展开许可全文」与「关闭」之间切换焦点（只在可展开时）；上下键继续滚内容，互不冲突。
      if (this.tvCanExpand()) {
        this.focusKey = this.focusKey === 'dlgexpand' ? 'dlgclose' : 'dlgexpand';
        this.tvApplyDlgFocus();
      }
    }
  }

  /** task-227：电视上「展开许可全文」是否存在（仅开源许可弹层、且尚未展开时）。 */
  private tvCanExpand(): boolean {
    return this.tvMode && this.aboutDlg === 2 && !this.showFullLicense;
  }

  /** task-227：把焦点落到弹层内的「展开许可全文」或「关闭」。 */
  private tvApplyDlgFocus(): void {
    if (!this.tvMode) {
      return;
    }
    try {
      this.getUIContext().getFocusController()
        .requestFocus(this.focusKey === 'dlgexpand' ? 'btn_dlg_expand' : 'btn_dlg_close');
    } catch (error) {
    }
  }

  /** task-227：展开后「展开许可全文」按钮消失，焦点回到「关闭」，避免弹层内焦点悬空。 */
  private tvAfterExpand(): void {
    if (!this.tvMode) {
      return;
    }
    this.focusKey = 'dlgclose';
    setTimeout(() => {
      if (this.aboutDlg <= 0) {
        return;
      }
      try {
        this.getUIContext().getFocusController().requestFocus('btn_dlg_close');
      } catch (error) {
      }
    }, 60);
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
    this.tvEnsureFocusVisible();
  }

  /**
   * 车机（3402x1620 px @432 = 1260x600 vp）左列内容 619.56 vp > 视口 544 vp，页脚四项落在首屏之外。
   * requestFocus 只搬真实焦点，不会让外层 Scroll 滚到该节点（实测：焦点走到页脚时画面零像素变化，
   * 焦点环被画在可视区外，观感等同于「焦点消失」）。电视 720 vp 高时页脚在首屏内，不受影响。
   * 仅在焦点进入页脚四项时把左列滚到底，不改其它键位的滚动位置。
   */
  private tvEnsureFocusVisible(): void {
    if (!this.tvMode) {
      return;
    }
    const key: string = this.focusKey;
    if (key === 'about' || key === 'license' || key === 'privacy' || key === 'feedback') {
      try {
        this.leftScroller.scrollEdge(Edge.Bottom);
      } catch (error) {
      }
    }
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
    } else if (this.focusKey === 'about') {
      this.tvOpenDlg(1, 'about');
    } else if (this.focusKey === 'license') {
      this.tvOpenDlg(2, 'license');
    } else if (this.focusKey === 'privacy') {
      this.tvOpenDlg(3, 'privacy');
    } else if (this.focusKey === 'feedback') {
      this.tvOpenDlg(4, 'feedback');
    } else if (this.focusKey === 'diag') {
      if (this.canExportDiag()) {
        this.exportDiag().catch((error: BusinessError) => {
          this.savedMessage = '保存失败：' + error.message;
        });
      } else {
        this.savedMessage = '开启诊断模式并跑完一轮测试后可导出报告';
      }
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
    this.applyOrientation();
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
        this.navBarHeight = px2vp(area.bottomRect.height) + this.carDockHeight(win);
        // task-241：手机（手势导航）上 TYPE_SYSTEM 的 bottomRect 恒为 0，导航条只由
        // TYPE_NAVIGATION_INDICATOR 暴露（nova 12 Ultra 实测 27.85 vp）。这里把真实高度量出来，
        // 交给 navIndicatorPad() 只补单列版式；宽屏版式的 padding 保持原样。
        this.navIndicatorHeight = this.readNavIndicator(win);
        console.info('[CL] inset top=' + this.statusBarHeight + ' bottom=' + this.navBarHeight +
          ' navInd=' + this.navIndicatorHeight);
        // 车机取证：逐类型枚举避让区（TYPE_SYSTEM / CUTOUT / NAVIGATION_INDICATOR / SYSTEM_GESTURE），
        // 用来判断状态栏与 Dock 到底属于哪一类、为什么 TYPE_SYSTEM 的 bottomRect 恒为 0。
        const types: window.AvoidAreaType[] = [window.AvoidAreaType.TYPE_SYSTEM, window.AvoidAreaType.TYPE_CUTOUT,
          window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR, window.AvoidAreaType.TYPE_SYSTEM_GESTURE];
        let line: string = '[CL] avoid';
        for (let i = 0; i < types.length; i++) {
          const av: window.AvoidArea = win.getWindowAvoidArea(types[i]);
          line += ' t' + types[i] + '=[T' + px2vp(av.topRect.height).toFixed(2) + ' B' + px2vp(av.bottomRect.height).toFixed(2) +
            ' L' + px2vp(av.leftRect.width).toFixed(2) + ' R' + px2vp(av.rightRect.width).toFixed(2) + ']';
        }
        console.info(line);
      }).catch((error: BusinessError) => {
        console.warn('[CL] getWindowAvoidArea failed: ' + error.message);
      });
    } catch (error) {
    }
  }

  /**
   * 视口尺寸提交：折叠⇄展开 / 旋转 / 分屏都从这里写 viewWidth / viewHeight。
   * 带显式 animateTo，尺寸变化才有过渡（模拟器无动画，只能代码层核对：hilog 实测
   * 'shape change' 两条记录相隔 1.4 s，说明宿主 resize 只是一次离散跳变，帧数是 0，
   * 观感上的"过渡"完全由这里补的 220 ms 布局动画提供）。initial 时不加动画，
   * 否则冷启动会从 viewWidth 初值 360 缓慢撑到真实宽度。
   */
  private commitViewport(width: number, height: number, animate: boolean): void {
    // task-208：换版式前先记住"当前是哪一套"，换树后立刻用残影补一次交叉淡化。
    const prevWide: boolean = this.isWide();
    const prevStacked: boolean = this.exportStacked();
    const apply = (): void => {
      this.viewWidth = width;
      if (!Number.isNaN(height) && height > 0) {
        this.viewHeight = height;
      }
    };
    // 1.0.1211：宿主把窗口一步缩到位（悬浮窗 / 分屏收窄），而 220 ms 过渡期间的旧宽度
    // 仍大于新视口，会连续几十帧呈现「内容比窗体宽 + 横向滚动条」。变窄直接落位；
    // 变宽 / 旋转仍有过渡（内容比视口窄，不会溢出）。
    if (!animate || (!Number.isNaN(width) && width < this.viewWidth - 0.5)) {
      apply();
    } else {
      try {
        this.getUIContext().animateTo({ duration: 220, curve: Curve.FastOutSlowIn }, apply);
      } catch (error) {
        apply();
      }
    }
    // task-208：版式真的换了才补过渡（残影动画单独走，不与上面 220 ms 的尺寸动画合并）。
    if (this.isWide() !== prevWide) {
      this.startPageFade(prevWide, animate);
    }
    if (this.exportStacked() !== prevStacked) {
      this.startBtnFade(prevStacked, animate);
    }
  }

  /**
   * task-208：单列↔双列的交叉淡化。原来靠分支根节点上的 .transition() 补过渡，实测在当前触发
   * 方式下（viewWidth 一次写入 + 整页重排）合成不出过渡帧：30 次跨越全部是单帧硬切。改为显式
   * 动画——换树仍在同一帧完成，但旧版式先作为不透明残影叠在新版式上，再用 animateTo 把残影的
   * opacity 从 1 降到 0，于是过渡期间的每一帧都能同时看到新旧两套版式。
   */
  private startPageFade(prevWide: boolean, animate: boolean): void {
    if (!animate) {
      this.pageGhostOn = false;
      this.pageGhostAlpha = 0;
      return;
    }
    // task-224：淡出进行中再次跨断点时不能把 alpha 弹回 1（会看到残影闪一下不透明）。
    const resuming: boolean = this.pageGhostOn && this.pageGhostAlpha > 0 && this.pageGhostAlpha < 1;
    const from: number = resuming ? this.pageGhostAlpha : 1;
    if (this.pageFadeTimer !== -1) {
      clearInterval(this.pageFadeTimer);
      this.pageFadeTimer = -1;
    }
    this.pageGhostWide = prevWide;
    this.pageGhostAlpha = from;
    this.pageGhostOn = true;
    if (resuming) {
      console.info('[CL] fade page reenter prev=' + (prevWide ? 1 : 0) + ' from=' + from.toFixed(3) +
        ' w=' + this.viewWidth.toFixed(2));
    } else {
      console.info('[CL] fade page start prev=' + (prevWide ? 1 : 0) + ' w=' + this.viewWidth.toFixed(2));
    }
    // 关键：残影必须先以 opacity=1 真实渲染一帧，再启动动画。若在同一帧里"新建节点 + animateTo"，
    // ArkUI 会把新建节点的终值当成初值，opacity 直接落到 0，等于没有过渡（实测就是这样）。
    const start: number = Date.now();
    this.pageFadeTimer = setInterval(() => {
      const el: number = Date.now() - start;
      if (el >= this.fadeMs) {
        clearInterval(this.pageFadeTimer);
        this.pageFadeTimer = -1;
        this.pageGhostOn = false;
        this.pageGhostAlpha = 0;
        console.info('[CL] fade page done elapsed=' + (Date.now() - start) + ' ms');
        return;
      }
      const p: number = el / this.fadeMs;
      const k: number = 1 - (1 - p) * (1 - p);
      // 从本次的起点 alpha 衰减（重入时 ≠ 1），保证 alpha 单调下降、不反弹。
      this.pageGhostAlpha = from * (1 - k);
    }, 8);
  }

  /** task-208：导出按钮 堆叠↔并排 的交叉淡化，机制同 startPageFade。 */
  private startBtnFade(prevStacked: boolean, animate: boolean): void {
    if (!animate) {
      this.btnGhostOn = false;
      this.btnGhostAlpha = 0;
      return;
    }
    if (this.btnFadeTimer !== -1) {
      clearInterval(this.btnFadeTimer);
      this.btnFadeTimer = -1;
    }
    // task-224：同 startPageFade —— 重入时从当前 alpha 续降，不反弹到 1。
    const bresuming: boolean = this.btnGhostOn && this.btnGhostAlpha > 0 && this.btnGhostAlpha < 1;
    const bfrom: number = bresuming ? this.btnGhostAlpha : 1;
    this.btnGhostStacked = prevStacked;
    this.btnGhostAlpha = bfrom;
    this.btnGhostOn = true;
    if (bresuming) {
      console.info('[CL] fade btn reenter prev=' + (prevStacked ? 1 : 0) + ' from=' + bfrom.toFixed(3));
    } else {
      console.info('[CL] fade btn start prev=' + (prevStacked ? 1 : 0));
    }
    const bstart: number = Date.now();
    this.btnFadeTimer = setInterval(() => {
      const el: number = Date.now() - bstart;
      if (el >= this.fadeMs) {
        clearInterval(this.btnFadeTimer);
        this.btnFadeTimer = -1;
        this.btnGhostOn = false;
        this.btnGhostAlpha = 0;
        console.info('[CL] fade btn done elapsed=' + (Date.now() - bstart) + ' ms');
        return;
      }
      const p: number = el / this.fadeMs;
      const k: number = 1 - (1 - p) * (1 - p);
      this.btnGhostAlpha = bfrom * (1 - k);
    }, 8);
  }

  aboutToDisappear(): void {
    if (this.resizeTimer !== -1) {
      clearTimeout(this.resizeTimer);
      this.resizeTimer = -1;
    }
    if (this.orientTimer !== -1) {
      clearTimeout(this.orientTimer);
      this.orientTimer = -1;
    }
    // task-211：淡出中途销毁页面时，setInterval 会继续写已销毁组件的 @State，必须在这里停掉。
    if (this.pageFadeTimer !== -1) {
      clearInterval(this.pageFadeTimer);
      this.pageFadeTimer = -1;
    }
    if (this.btnFadeTimer !== -1) {
      clearInterval(this.btnFadeTimer);
      this.btnFadeTimer = -1;
    }
    // task-207 R4-robust：页面销毁时一并停掉方向校验重试链。
    this.clearOrientationRetry();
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

  /**
   * task-223 D1：电视上弹层打开时，返回键由页面自己消费（只关弹层、不退应用）。
   * 实测返回键在页面 onKeyEvent 之前就被系统当成「返回」处理（直接退回系统界面），
   * 必须走 onBackPress。非电视恒返回 false，系统默认返回行为一行未变。
   */
  onBackPress(): boolean {
    if (this.tvMode && this.aboutDlg > 0) {
      this.tvCloseDlg();
      return true;
    }
    return false;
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
    // task-270：一轮 = 每个有序对 1 遍，分母回到 n*(n-1)（4 线程 = 12）。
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
    return this.viewWidth >= WIDE_BREAKPOINT_VP;
  }

  /** 小屏（圆形手表 466 vp 及其它 <600 vp 设备）：压缩标题与卡片内边距。 */
  private isCompact(): boolean {
    return this.viewWidth < 600 && sysDeviceInfo.deviceType === 'wearable';
  }

  /**
   * 启动 / 回前台时的朝向策略：按「物理屏幕尺寸」判形态（此刻窗口尺寸还没稳定）。
   * 手机（物理短边 < 600 vp）锁竖屏，平板 / 折叠展开 / 2in1 / PC 跟随传感器横竖屏都行，
   * 电视 / 车机锁横屏。
   * 1.0.1213：折叠⇄展开会重建窗口，本函数不会重跑，改由 onAreaChange 触发的
   * scheduleOrientationRefresh() 按「当前窗口尺寸」重判，见 viewportOrientation()。
   */
  private preferredOrientation(): window.Orientation {
    if (this.tvMode) {
      return window.Orientation.LANDSCAPE;
    }
    return this.isPhoneSized() ? window.Orientation.PORTRAIT : window.Orientation.AUTO_ROTATION;
  }

  /** 物理短边 < 600 vp 视为手机形态（与当前旋转角度无关：宽高取 min）。 */
  private isPhoneSized(): boolean {
    try {
      const info = display.getDefaultDisplaySync();
      const shortSide: number = Math.min(px2vp(info.width), px2vp(info.height));
      return shortSide < PHONE_SHORT_SIDE_VP;
    } catch (error) {
      return this.viewWidth < PHONE_SHORT_SIDE_VP;
    }
  }

  /**
   * 按「当前窗口尺寸」判定形态：TripleFold 折到 single 后窗口短边只剩 350 vp，
   * 展开态是 712 / 776 vp —— 形态变化只体现在窗口尺寸上，判定也只依赖它，
   * 所以手机 / 折叠屏 / 平板 / 电脑形态共用同一条规则。
   * 短边取 min(宽, 高)：旋转只交换宽高、不改变短边，不会出现「横过来就解锁、
   * 转回竖屏又自锁」的来回抖动（旧注释担心的正是只按 viewWidth 判断）。
   */
  private viewportOrientation(): window.Orientation {
    if (this.tvMode) {
      return window.Orientation.LANDSCAPE;
    }
    const width: number = Number.isNaN(this.viewWidth) ? 0 : this.viewWidth;
    const height: number = Number.isNaN(this.viewHeight) ? 0 : this.viewHeight;
    if (width <= 0 || height <= 0) {
      return this.preferredOrientation();
    }
    return Math.min(width, height) < PHONE_SHORT_SIDE_VP ?
      window.Orientation.PORTRAIT : window.Orientation.AUTO_ROTATION;
  }

  /** 2in1 / PC 自由窗口：系统不允许应用改方向，下发只会失败，直接跳过（连错误日志都不产生）。 */
  private isFreeformDesktop(): boolean {
    try {
      return sysDeviceInfo.deviceType === '2in1';
    } catch (error) {
      return false;
    }
  }

  /** task-224：平板档（独占一档边距，与手机 / 2in1 区分）。 */
  private isTablet(): boolean {
    try {
      return sysDeviceInfo.deviceType === 'tablet';
    } catch (error) {
      return false;
    }
  }

  /**
   * task-224：页面上边距（不含系统 inset）。phone 18 / 2in1 20 / tablet 20 / tv·car 24；
   * wearable 沿用 compact 旧值（圆表 26、方表 14）。2in1 从 18 抬到 20 = +2 vp，
   * 正好卡在「窄档纵向余量为 0 时上边距最多 +2 vp」的约束上。
   */
  private pagePaddingTop(): number {
    if (this.isRoundWatch()) {
      // task-237：圆表滚动视口铺满整块圆屏，首屏内容靠这段上留白送进安全圆。
      return this.roundTopPad();
    }
    if (this.isCompact()) {
      return this.roundScreen ? 26 : 14;
    }
    if (this.tvMode) {
      return this.isCar() ? 12 : 24;
    }
    if (this.isFreeformDesktop() || this.isTablet()) {
      return 20;
    }
    return 18;
  }

  /** task-224：页面下边距（不含系统 inset）。phone / 2in1 / tablet 30、tv·car 32、wearable 旧值。 */
  private pagePaddingBottom(): number {
    if (this.isRoundWatch()) {
      // task-237：末屏内容靠这段下留白送进安全圆。
      return this.roundBottomPad();
    }
    if (this.isCompact()) {
      return this.roundScreen ? 30 : 18;
    }
    return this.tvMode ? (this.isCar() ? 4 : 32) : 30;
  }

  /** task-224：tv / car / 2in1 的 inset 恒为 0（电视没有通知栏），显式不叠加，保证「上 24 / 下 32」可复现。 */
  private pageInsetApplies(): boolean {
    return (this.isCar() || !this.tvMode) && !this.isFreeformDesktop();
  }

  /** 车机形态（deviceType === 'car'）。 */
  /**
   * tvMode 字号放大倍率：电视 1.3（10 英尺观看）；车机 1.0。
   * 车机 3402x1620 px @432 dpi = 1260x600 vp，扣掉状态栏 47.78 + Dock 47.78 只剩约 470 vp；
   * 按 1.3 实测（本机基线包）：左列内容 577.6 vp / 右列 493.6 vp，都放不进安全区，图例紧贴 Dock。
   * 车机改用基准字号，保留 tv 焦点版式与遥控器路径。
   */
  private tvBoost(): number {
    if (!this.tvMode) {
      return 1;
    }
    return this.isCar() ? 1 : 1.3;
  }

  private isCar(): boolean {
    try {
      return sysDeviceInfo.deviceType === 'car';
    } catch (error) {
      return false;
    }
  }

  /**
   * 车机底部常驻系统工具条（ToolBar 窗口 [0,1490,3401,129] = 129 px @432 dpi = 47.78 vp）。
   * 它不属于 avoidArea：车机上 getWindowAvoidArea(TYPE_SYSTEM).bottomRect.height 恒为 0
   * （[CL] inset top=47.78 bottom=0 实测），所以 pageInsetApplies() 的「上 24 / 下 32」拿不到它。
   * 电视没有这条工具条（那里 0 正确），故只在 car 上给可滚动内容补 48 vp 底部留白：
   * 左列滚到底时页脚四项与焦点环就落在 1490 px 之上，不再被工具条压住。
   */
  private carBottomChrome(): number {
    return this.isCar() ? 48 : 0;
  }

  /**
   * 车机 Dock 的真实避让高度：实测属于 TYPE_NAVIGATION_INDICATOR（bottom 48.15 vp），
   * 而旧实现只读 TYPE_SYSTEM，它的 bottomRect 在车机上恒为 0 —— 这就是 Dock 压住内容的根因。
   * 读不到时退回 48 vp（= Dock 窗口 129 px / 2.7）。非 car 恒 0，不影响电视/手机。
   */
  private carDockHeight(win: window.Window): number {
    if (!this.isCar()) {
      return 0;
    }
    try {
      const nav: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const h: number = px2vp(nav.bottomRect.height);
      return h > 0 ? h : 48;
    } catch (error) {
      return 48;
    }
  }

  /** task-241：读取导航条（手势条）真实高度，不做 car 门控；读不到返回 0。 */
  private readNavIndicator(win: window.Window): number {
    try {
      const nav: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const h: number = px2vp(nav.bottomRect.height);
      return h > 0 ? h : 0;
    } catch (error) {
      return 0;
    }
  }

  /**
   * task-241：单列版式的导航条兜底留白。
   * 手机上 getWindowAvoidArea(TYPE_SYSTEM).bottomRect 恒为 0（[CL] inset bottom=0 实测），
   * 于是 pageInsetApplies() 声明要做的「导航条避让」在手机分支从来没生效过：底部只有 30 vp
   * 的 pagePaddingBottom()，而手势条实占 27.85 vp，滚到底时余量只剩 2.15 vp，页脚会贴进
   * 手势条的可触区。这里只在「需要 inset + TYPE_SYSTEM 没给出底部避让」时补上真实高度，
   * 且只作用于单列版式（宽屏版式已验收，不动）。
   */
  private navIndicatorPad(): number {
    if (!this.pageInsetApplies() || this.navBarHeight > 0) {
      return 0;
    }
    return this.navIndicatorHeight;
  }

  /** 窗口尺寸稳定后再判定一次方向；旋转 / 折叠过程里会连发 shape change，过渡帧里下发会被宿主打断。 */
  private scheduleOrientationRefresh(): void {
    // task-207 R4-robust：每次新的形态变化都作废上一轮的校验重试链，旧定时器不许在新形态下误发。
    this.clearOrientationRetry();
    if (this.orientTimer !== -1) {
      clearTimeout(this.orientTimer);
      this.orientTimer = -1;
    }
    this.orientTimer = setTimeout(() => {
      this.orientTimer = -1;
      this.logLayoutMetrics();
      // task-202 R4：形状变化可能同时改变窗口状态（全屏 ↔ 悬浮 / 分屏），强制复核一次。
      this.orientRecheck = true;
      this.applyOrientation(this.viewportOrientation());
    }, ORIENT_SETTLE_MS);
  }

  /**
   * 窗口稳定后打一行渲染实际使用的布局度量，供跨断点连续性取证（不是事后估算）。
   * 1.0.1214（复审 F2）：默认静默——只有用户打开「诊断模式」时才输出，发布配置里不再有常驻日志。
   * 自证：默认（诊断模式关闭）改窗口尺寸，hilog 里没有任何 [CL] metrics 行；打开后同一操作立即出现。
   */
  private logLayoutMetrics(): void {
    if (!this.diagMode) {
      return;
    }
    console.info('[CL] metrics w=' + this.viewWidth.toFixed(2) + ' h=' + this.viewHeight.toFixed(2) +
      ' wide=' + (this.isWide() ? 1 : 0) + ' wt=' + (this.isWideTall() ? 1 : 0) +
      ' pad=' + this.pagePaddingH() +
      ' content=' + this.pageContentWidth().toFixed(2) + ' cardPad=' + this.cardPaddingH() +
      ' title=' + this.titleFontSize() + ' left=' + this.wideLeftWidth().toFixed(2) +
      ' leftMax=' + this.wideLeftMax().toFixed(1) +
      ' mCard=' + this.matrixContentWidth().toFixed(2) + ' cell=' + this.matrixCellWidth() +
      ' matTot=' + this.matrixTotalWidth().toFixed(2) +
      ' fSect=' + this.bodyFont(12, 12.5).toFixed(2) + ' fInfo=' + this.bodyFont(13, 13.5).toFixed(2) +
      ' fSub=' + this.bodyFont(11.5, 12.5).toFixed(2) + ' fVer=' + this.bodyFont(11, 11.5).toFixed(2) +
      ' fCap=' + this.bodyFont(12, 13).toFixed(2) + ' fHint=' + this.bodyFont(11.5, 12.5).toFixed(2) +
      ' fFoot=' + this.bodyFont(12, 13).toFixed(2) + ' fExport=' + this.exportFont().toFixed(2) +
      ' stack=' + (this.exportStacked() ? 1 : 0));
  }

  /**
   * 下发朝向偏好；失败只记日志，不影响页面。
   * 同一个目标不重复下发：旋转动画里窗口会连着报几次尺寸，重复 setPreferredOrientation
   * 会让宿主重启旋转动画，观感就是横竖来回抖。
   */
  private applyOrientation(target?: window.Orientation): void {
    if (this.isFreeformDesktop()) {
      // 电脑形态：不调用系统接口，也不产生任何错误日志。
      if (this.lastOrientation !== -2) {
        this.lastOrientation = -2;
        console.info('[CL] orientation=skip(2in1)');
      }
      return;
    }
    const want: window.Orientation = target !== undefined ? target : this.preferredOrientation();
    const recheck: boolean = this.orientRecheck;
    this.orientRecheck = false;
    // task-207 R4-robust：去重的前提是「窗口实际朝向已经符合目标」。审计 A2（single + 左旋）里
    // 窗口被系统转成横屏、目标仍是 PORTRAIT，旧逻辑在这里直接 return，日志里一条 orientation 行都没有。
    if (want === this.lastOrientation && !recheck && !this.orientationMismatch(want)) {
      return;
    }
    this.lastOrientation = want;
    // AUTO_ROTATION 路径不做任何校验；新一轮判定先停掉上一轮的校验链。
    this.clearOrientationRetry();
    try {
      window.getLastWindow(getContext(this)).then((win: window.Window) => {
        let send: window.Orientation = want;
        try {
          const status: window.WindowStatusType = win.getWindowStatus();
          // task-202 R4：只有全屏 / 最大化窗口才允许锁竖屏。悬浮窗、分屏的短边本来就 < 600 vp，
          // 旧逻辑会把它们当手机锁成竖屏；这里改下发 AUTO_ROTATION，顺带清掉上一次全屏留下的
          // PORTRAIT 残留。其余状态（UNDEFINED / MINIMIZE）保持旧行为。
          // task-224：模拟器悬浮窗 / 分屏态实测 getWindowStatus() 仍报 FULL_SCREEN，只看状态会
          // 继续锁竖屏并让校验链空转，所以再加一条「窗口 rect 明显小于屏幕即视为非全屏」的几何判据。
          if (want === window.Orientation.PORTRAIT && (status === window.WindowStatusType.FLOATING ||
            status === window.WindowStatusType.SPLIT_SCREEN || !this.windowCoversScreen(win))) {
            send = window.Orientation.AUTO_ROTATION;
            console.info('[CL] winStatus=' + status.toString() + ' geo=' + this.windowGeometryText(win) +
              ' unlock(PORTRAIT->AUTO_ROTATION)');
          }
        } catch (statusError) {
          // 取不到窗口状态（老 SDK / 接口抛 801 / 1300002）：退回旧行为，只 warn。
          console.warn('[CL] getWindowStatus failed: ' + (statusError as BusinessError).message);
        }
        // task-207 R4-robust：去重只在「窗口实际朝向已经符合目标」时生效。窗口是横屏时下发 PORTRAIT
        // 必须真的发出去，否则就复现审计 A2：系统把窗口转成横屏后应用一个请求都没发。
        if (send === this.lastSentOrientation && !this.orientationMismatch(send)) {
          return;
        }
        win.setPreferredOrientation(send).then(() => {
          this.lastSentOrientation = send;
          console.info('[CL] orientation=' + send);
          // task-207 R4-robust：只有 PORTRAIT 需要校验重试；AUTO_ROTATION 路径绝不校验。
          if (send === window.Orientation.PORTRAIT) {
            this.armOrientationRetry();
          }
        }).catch((error: BusinessError) => {
          this.lastOrientation = -1;
          console.warn('[CL] setPreferredOrientation failed: ' + error.message);
        });
      }).catch((error: BusinessError) => {
        this.lastOrientation = -1;
        console.warn('[CL] getLastWindow failed in applyOrientation: ' + error.message);
      });
    } catch (error) {
      this.lastOrientation = -1;
    }
  }

  /**
   * task-207 R4-robust：窗口实际朝向是否与目标不符。旋转只交换宽高，inset / 状态栏不影响判定；
   * 取不到尺寸时按「相符」处理（宁可不发，也不在冷启动第一帧乱发）。
   */
  private orientationMismatch(target: window.Orientation): boolean {
    const w: number = Number.isNaN(this.viewWidth) ? 0 : this.viewWidth;
    const h: number = Number.isNaN(this.viewHeight) ? 0 : this.viewHeight;
    if (w <= 0 || h <= 0) {
      return false;
    }
    if (target === window.Orientation.PORTRAIT) {
      return w > h;
    }
    if (target === window.Orientation.LANDSCAPE) {
      return h > w;
    }
    return false;
  }

  /**
   * task-224：窗口是否铺满屏幕（几何判据）。模拟器 5555 的悬浮窗 / 分屏态里 getWindowStatus()
   * 仍返回 FULL_SCREEN，PORTRAIT 校验链于是空转（orientation retry n=1..3）。
   * 宽必须几乎铺满（全屏窗口左右不留边）；高允许被状态栏扣掉（5555 全屏实测 2120 / 2232 = 0.95）。
   * 取不到几何时按「全屏」处理，退回旧行为（只信 getWindowStatus）。
   */
  private windowCoversScreen(win: window.Window): boolean {
    try {
      const rect: window.Rect = win.getWindowProperties().windowRect;
      const screen: display.Display = display.getDefaultDisplaySync();
      const sw: number = Number(screen.width);
      const sh: number = Number(screen.height);
      if (!(sw > 0) || !(sh > 0) || !(rect.width > 0) || !(rect.height > 0)) {
        return true;
      }
      return rect.width / sw >= 0.94 && rect.height / sh >= 0.84;
    } catch (error) {
      return true;
    }
  }

  /** task-224：窗口 rect 与屏幕 rect 压成一行日志，便于核对「是否真的小于屏幕」。 */
  private windowGeometryText(win: window.Window): string {
    try {
      const rect: window.Rect = win.getWindowProperties().windowRect;
      const screen: display.Display = display.getDefaultDisplaySync();
      return rect.width + 'x' + rect.height + '@' + rect.left + ',' + rect.top + '/' +
        screen.width + 'x' + screen.height;
    } catch (error) {
      return 'n/a';
    }
  }

  /** task-207 R4-robust：停掉校验重试链（新的形态变化 / 页面销毁 / 目标换成 AUTO_ROTATION 时调用）。 */
  private clearOrientationRetry(): void {
    if (this.orientRetryTimer !== -1) {
      clearTimeout(this.orientRetryTimer);
      this.orientRetryTimer = -1;
    }
    this.orientRetryCount = 0;
  }

  /**
   * task-207 R4-robust：PORTRAIT 下发成功后按 +450 / +1200 / +2500 ms（外加一次兜底）读窗口尺寸校验。
   * 只有「仍横屏 + getWindowStatus() 是 FULL_SCREEN / MAXIMIZE」才重发 PORTRAIT，单次形态变化最多 4 次。
   */
  private armOrientationRetry(): void {
    if (this.isFreeformDesktop() || this.orientRetryCount >= ORIENT_RETRY_MAX) {
      return;
    }
    if (this.orientRetryTimer !== -1) {
      clearTimeout(this.orientRetryTimer);
      this.orientRetryTimer = -1;
    }
    const gap: number = ORIENT_RETRY_GAPS[Math.min(this.orientRetryCount, ORIENT_RETRY_GAPS.length - 1)];
    this.orientRetryTimer = setTimeout(() => {
      this.orientRetryTimer = -1;
      this.checkOrientationRetry();
    }, gap);
  }

  /**
   * task-207 R4-robust：一次校验。窗口已经转成竖屏 → 校验成功，链结束；状态变成悬浮 / 分屏 → 立刻停；
   * 只有「仍横屏 + 全屏 / 最大化」才重发 PORTRAIT 并排下一次校验。异常只 warn，不抛。
   */
  private checkOrientationRetry(): void {
    try {
      if (this.isFreeformDesktop() || this.orientRetryCount >= ORIENT_RETRY_MAX) {
        return;
      }
      if (!this.orientationMismatch(window.Orientation.PORTRAIT)) {
        return;
      }
      window.getLastWindow(getContext(this)).then((win: window.Window) => {
        let status: window.WindowStatusType = window.WindowStatusType.UNDEFINED;
        try {
          status = win.getWindowStatus();
        } catch (statusError) {
          console.warn('[CL] getWindowStatus failed in retry: ' + (statusError as BusinessError).message);
          return;
        }
        // 悬浮窗 / 分屏 / 最小化一律不锁竖屏，也不重试；FULL_SCREEN 但窗口几何明显小于屏幕
        // （模拟器悬浮 / 分屏态实测仍报 FULL_SCREEN）同样不重试，否则空转到 ORIENT_RETRY_MAX。
        if ((status !== window.WindowStatusType.FULL_SCREEN &&
          status !== window.WindowStatusType.MAXIMIZE) || !this.windowCoversScreen(win)) {
          console.info('[CL] orientation retry stop status=' + status.toString() +
            ' geo=' + this.windowGeometryText(win));
          return;
        }
        if (!this.orientationMismatch(window.Orientation.PORTRAIT)) {
          return;
        }
        this.orientRetryCount++;
        console.info('[CL] orientation retry n=' + this.orientRetryCount + ' w=' + this.viewWidth.toFixed(2) +
          ' h=' + this.viewHeight.toFixed(2));
        win.setPreferredOrientation(window.Orientation.PORTRAIT).then(() => {
          this.lastSentOrientation = window.Orientation.PORTRAIT;
          this.armOrientationRetry();
        }).catch((error: BusinessError) => {
          console.warn('[CL] orientation retry failed: ' + error.message);
        });
      }).catch((error: BusinessError) => {
        console.warn('[CL] getLastWindow failed in retry: ' + error.message);
      });
    } catch (error) {
      console.warn('[CL] orientation retry error');
    }
  }

  /** 圆形表盘需要更大的左右留白，方形表盘可以贴着边框排布。 */
  private isRoundWatch(): boolean {
    return this.isCompact() && this.roundScreen;
  }

  /** task-237：圆表安全半径（vp）= 0.9 × 丝径。466 px = 233 vp → 116.5 × 0.9 = 104.85 vp。
   *  它取代了 task-232 的「0.9 安全圆内接正方形」：那个 146 vp 方框虽然安全，却把内容锁在屏幕
   *  正中的小方格里、上下各空出一大片。现在滚动视口回到整块 233×233 圆屏，宽度按每个区块所在
   *  纵向位置的弦宽单独算（roundBandWidth），圆的每一段都被内容吃满。
   */
  private roundRadius(): number {
    return Math.min(this.viewWidth, this.viewHeight) * 0.45;
  }

  /** task-237：圆表滚动内容上留白。首屏第一行文字从这里开始，才不会落进圆顶的窄帽里。
   *  233 vp × 0.215 = 50 vp，该处弦宽 162 vp，与标题带 156 vp 对齐。 */
  private roundTopPad(): number {
    return Math.round(Math.min(this.viewWidth, this.viewHeight) * 0.215);
  }

  /** task-237：圆表滚动内容下留白。末屏页脚在圆底安全弦之前结束（233 × 0.24 = 56 vp）。 */
  private roundBottomPad(): number {
    return Math.round(Math.min(this.viewWidth, this.viewHeight) * 0.24);
  }

  /**
   * task-237：给定区块在滚动视口里的上下边（vp），返回四角能落进 0.9 安全圆的最大宽度。
   * half = √(R² − dy²)，dy 取区块离圆心最远的那条边；两端各留 3 vp，圆弧不会蹭到字。
   * 于是越靠中间的区块越宽（圆心处可到 2R ≈ 209 vp），越靠上下越窄 —— 这就是圆屏的形状。
   */
  private roundBandWidth(top: number, bottom: number): number {
    const d: number = Math.min(this.viewWidth, this.viewHeight);
    const r: number = this.roundRadius();
    if (d <= 0 || r <= 0) {
      return 150;
    }
    const cy: number = d / 2;
    const dy: number = Math.max(Math.abs(top - cy), Math.abs(bottom - cy));
    if (dy >= r) {
      return 120;
    }
    return Math.max(120, Math.floor(Math.sqrt(r * r - dy * dy) * 2 - 6));
  }

  /** 圆表各区块所在的纵向带（相对视口顶部的 vp），带高由区块自身高度决定；
   *  各带宽按弦宽反推。首屏实测 5555：标题带 50~84、按钮带 92~136、进度带 150~158、
   *  状态行 160~176、矩阵卡从 182 起。 */
  private roundHeaderWidth(): number {
    const top: number = this.roundTopPad();
    return this.roundBandWidth(top, top + 34);
  }

  private roundActionWidth(): number {
    const top: number = this.roundTopPad() + 42;
    return this.roundBandWidth(top, top + 44);
  }

  private roundProgressWidth(): number {
    const top: number = this.roundTopPad() + 100;
    return this.roundBandWidth(top, top + 8);
  }

  private roundStatusWidth(): number {
    const top: number = this.roundTopPad() + 110;
    return this.roundBandWidth(top, top + 16);
  }

  private roundMatrixWidth(): number {
    const d: number = Math.min(this.viewWidth, this.viewHeight);
    // 矩阵卡 160 vp = 卡内边距 8×2 + 行表头 17 + 4×31 + 3×1（内容宽 144）。
    // 31 vp 格子时表头行与四行的四角最大 104.5 vp = 99.7% 安全半径，整块 16 格居中即可全在圆内；
    // 32 vp（卡 164）时最外列的表头角会到 102%（贴着圆弧），故取 31。
    return Math.max(150, Math.round(d * 0.687));
  }

  private roundInfoWidth(): number {
    return Math.round(Math.min(this.viewWidth, this.viewHeight) * 0.755);
  }

  private roundExportWidth(): number {
    return Math.round(Math.min(this.viewWidth, this.viewHeight) * 0.755);
  }

  private roundFooterWidth(): number {
    return Math.round(Math.min(this.viewWidth, this.viewHeight) * 0.69);
  }

  /** task-237：圆表弹层卡片 = 安全圆的内接正方形（146×146，四角 103.2 vp < 104.85），
   *  正文区在卡片里独立滚动，标题与关闭键固定。 */
  private roundDlgWidth(): number {
    return Math.floor(this.roundRadius() * 1.4142) - 2;
  }

  private roundDlgHeight(): number {
    return Math.floor(this.roundRadius() * 1.4142) - 2;
  }

  /** task-237：弹层卡片宽。紧凑档占满安全区：圆表用内接正方形 146 vp，
   *  方屏用 窗口宽 - 16 vp（5557 = 224 vp；原 min(560, 240-48) = 192 vp）。 */
  private dlgCardWidth(): number {
    if (this.isRoundWatch()) {
      return this.roundDlgWidth();
    }
    if (this.isCompact()) {
      return Math.max(160, this.viewWidth - 16);
    }
    return Math.min(560, this.viewWidth - 48);
  }

  /** task-237：弹层卡片最大高度。紧凑档 = 安全区高度：圆表 146 vp、方屏 窗口高 - 16 vp
   *  （5557 = 188 vp；原 min(560, 204-120) = 84 vp，正文必然被裁）。 */
  private dlgCardMaxHeight(): number {
    if (this.isRoundWatch()) {
      return this.roundDlgHeight();
    }
    if (this.isCompact()) {
      return Math.max(140, this.viewHeight - 16);
    }
    return Math.min(560, this.viewHeight > 0 ? this.viewHeight - 120 : 560);
  }

  /** task-237：弹层正文滚动区高 = 卡片高 - 固定件（上下内边距 20 + 标题 ~16 + 关闭键 32 + 间距 16）。 */
  private dlgBodyMaxHeight(): number {
    if (this.isCompact()) {
      // 圆表固定件 = 上下内边距 16 + 标题 14 + 两处间距 12 + 关闭键 30 = 72；方屏 = 24 + 16 + 16 + 32 = 88。
      return Math.max(48, this.dlgCardMaxHeight() - (this.isRoundWatch() ? 72 : 88));
    }
    return Math.max(120, this.dlgCardMaxHeight() - (this.tvMode ? 150 : 132));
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
      // 车机 1260x600 vp @ 扣掉状态栏/Dock 只剩 ~470 vp：按钮从 48 收到 42，三行共省 18 vp。
      return this.isCar() ? 42 : 48;
    }
    return this.roundScreen ? 44 : 40;
  }

  // ---------------------------------------------------------------- 间距系统
  // 1.0.1212：页面留白 / 卡片内边距 / 卡片间距 / 圆角全部由「窗口宽度」派生，
  // 四档窗口（5555 双列 939 vp、5557 单列 707 vp、两台机器的悬浮窗 465 / 346 vp）
  // 共用同一条曲线。改前这四项是常量（24 / 16 / 12 / 14），同一份 UI 在 939 vp
  // 里留白占 2.55%、在 346 vp 悬浮窗里占 4.62%，切换窗口时整页像被「撑大」。
  // 字号与按钮高度不参与缩放：它们受可读性与触控下限约束，见 titleFontSize()。

  /**
   * task-224：左右贴边距的下限 / 上限按设备类型分档（公式仍是窗口宽的 2.6%）：
   *   phone（含 TripleFold / 折叠）= 18~24、2in1 = 20~32、tablet = 16~28、
   *   tv / car = 10~24（1280 vp 宽屏实测左 74 / 右 82 vp，已在 SMPTE title-safe 内，不动）、
   *   wearable 走 watchPadding()（isCompact 分支，不经过这里）。
   * 抬下限的原因：窄档 350.61 vp 旧的 round(clamp(9.12,10,24)) = 10 vp，比上边距 18 还窄；
   * 640 vp 只有 16.84 vp。840（viewWidth 判据）与 1180 限宽断点都落在 2.6% 的线性段
   * （> 769 vp 时公式值就 ≥ 20），只有 2in1 档 > 923 vp 的部分上限从 24 抬到 32 会让内容略窄。
   * task-235（MatePad Pro 13，2880×1920 px @2.0 = 1440×960 vp）实测：贴边距 1440 vp→28、
   *   960 vp（竖屏）→25、716 vp（分屏逻辑视口）→19、504 vp（悬浮窗逻辑视口）→16，与
   *   round(clamp(宽×2.6%, 16, 28)) 四档逐位吻合；1180 限宽下左右各留 158 vp（= 130 居中
   *   余量 + 28 贴边），内容列 1124 vp 居中、16 格矩阵 86 vp 正方形，故上限 28 与 1180 保持。
   */
  private pagePaddingMin(): number {
    if (this.tvMode) {
      return 10;
    }
    if (this.isFreeformDesktop()) {
      return 20;
    }
    if (this.isTablet()) {
      return 16;
    }
    return 18;
  }

  private pagePaddingMax(): number {
    if (this.tvMode) {
      return 24;
    }
    if (this.isFreeformDesktop()) {
      return 32;
    }
    if (this.isTablet()) {
      return 28;
    }
    return 24;
  }

  /** 页面左右贴边距（按给定窗口宽）：窗口宽的 2.6%，clamp 到本机型的档位区间。 */
  private pagePaddingFor(width: number): number {
    return Math.round(this.clampNumber(width * 0.026, this.pagePaddingMin(), this.pagePaddingMax()));
  }

  /** 页面左右贴边距：窗口宽的 2.6%，clamp 10~24 vp（939 vp 仍是 24，输出不变）。 */
  private pagePaddingH(): number {
    if (this.isCompact()) {
      return this.watchPadding();
    }
    return this.pagePaddingFor(this.viewWidth);
  }

  /** 页面内容宽（vp）：单列 = min(窗口宽, 620/视口) - 2*贴边；宽屏 = min(窗口宽, 1180) - 2*贴边。 */
  private pageContentWidth(): number {
    if (this.isCompact()) {
      return this.compactMatrixWidth();
    }
    const pageMax: number = this.isWide() ? 1180 : (this.viewWidth >= 600 ? this.viewWidth : 620);
    return Math.max(120, Math.min(this.viewWidth, pageMax) - 2 * this.pagePaddingH());
  }

  /** 卡片内边距：页面内容宽的 1.8%，clamp 8~16。两张卡片共用同一个值（改前同屏 16 / 12、16 / 8 两套）。 */
  private cardPaddingH(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 8 : 10;
    }
    return Math.round(this.clampNumber(this.pageContentWidth() * 0.018, 8, this.isCar() ? 8 : 16));
  }

  /** 卡片之间的纵向间距：与内边距同一条曲线，下限 10 vp。 */
  private sectionGap(): number {
    if (this.isCompact()) {
      return 10;
    }
    return Math.max(this.isCar() ? 3 : 10, Math.round(this.cardPaddingH() * (this.isCar() ? 0.5 : 1)));
  }

  /** 卡片圆角：页面内容宽的 1.6%，clamp 10~16 vp（939 vp 仍是 14，375 vp 悬浮窗降到 10）。 */
  private cardRadius(): number {
    if (this.isCompact()) {
      return 10;
    }
    return Math.round(this.clampNumber(this.pageContentWidth() * 0.016, 10, 16));
  }

  /** 标题字号：窗口宽的 3.82%，clamp 19~27（平板 28.5）。939 / 707 vp 仍等于改前的 27，悬浮窗降到 19。 */
  private titleFontSize(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 16 : 17;
    }
    // 1.0.1213：去掉 isWideTall() 的 27 / 28.5 分档——它在 840 vp 处让标题字号跳 5.5%
    // （PC 拖窗口跨断点可见）。统一成一条 0.0382*窗口宽、clamp 19~28.5 的连续曲线。
    // task-216：TV（1280x720 vp / 3x 密度 / 10 英尺观看）按 1.3 倍放大：28.5 -> 37 vp。
    const tvBoost: number = this.tvBoost();
    const t: number = this.clampNumber(this.viewWidth * 0.0382, 19, 28.5) * tvBoost;
    return Math.round((this.isCar() ? Math.min(t, 26) : t) * 2) / 2;
  }

  /** 副标题字号：窗口宽的 1.84%，clamp 12~13（平板 14）。 */
  private subtitleFontSize(): number {
    if (this.isCompact()) {
      // task-237：紧凑档副标题统一 10.5 vp（方屏原 9.5，240×204 上偏小）。
      return 10.5;
    }
    // 同上：13 / 14 分档在 840 vp 处跳 7.7%，统一成 clamp 12~14。
    const tvBoost: number = this.tvBoost();
    return Math.round(this.clampNumber(this.viewWidth * 0.0184, 12, 14) * tvBoost * 2) / 2;
  }

  /**
   * 正文字号：单列基准 base → 宽屏 wide，按窗口几何连续过渡，不取整（1.0.1216 起）。
   * 1.0.1214（复审 F1）：替换 isWideTall() 的「宽 && 高 >= 700」硬分档——TripleFold 从 712 vp（double）
   * 展开到 1107 vp（triple）时整档跳 0.5~1 vp；而 MateBook 内容高 696.68 vp < 700，isWideTall() 恒为
   * false，这条台阶在 task-200 的 19 宽度扫描里根本没被测到。
   * 两个连续因子：宽度 tw = clamp((viewWidth-600)/240, 0, 1)（区间与 bridgeCell() 相同），
   * 高度 th = clamp((viewHeight-500)/300, 0, 1)。tw*th 在 840 vp 宽 / 800 vp 高以上等于 1，于是
   * 1280x800 平板与 TripleFold triple（1107x776）逐项等于旧「宽且高」档；600 vp 以下等于旧基准档；
   * 中间态按比例插值，任何一侧跨档都不再整档跳。「宽但矮」窗口（如 844x696.68）只拿到 th≈0.66，
   * 字号比旧档高 0.5 vp（旧档被 isWideTall() 挡在基准值），这是 1.0.1214 的可见变化，已逐项列入报告。
   * tvMode（TV / 车机）保持基准密度，与旧 !tvMode 判定一致。
   */
  private bodyFont(base: number, wide: number): number {
    if (this.tvMode) {
      // task-216：TV 仍保持「不按窗口插值」的基准节奏，但整体放大 1.3 倍。1280x720 vp 的电视上
      // 12 vp 正文 = 2160 px 屏高的 1.67%，3 m 观看约 15 arcmin，低于 20~24 arcmin 舒适下限；
      // 放大后 15.6 vp ≈ 2.17% 屏高、约 20 arcmin。
      return base * 1.3;
    }
    const tw: number = this.clampNumber(
      (this.viewWidth - PHONE_SHORT_SIDE_VP) / (WIDE_BREAKPOINT_VP - PHONE_SHORT_SIDE_VP), 0, 1);
    const th: number = this.clampNumber((this.viewHeight - 500) / 300, 0, 1);
    // 1.0.1216（task-202 R1）：去掉 0.5 vp 量化。量化会在 600~840 vp 之间留下 +0.5 vp 的台阶
    // （MateBook 实测 783 vp 处 12.0→12.5，约 4.2%），839.9 与 840.0 两侧字体也对不齐。
    // 这里直接返回连续值，取证由 logLayoutMetrics() 按 2 位小数打印。
    return base + (wide - base) * tw * th;
  }

  /** 方形表盘可用宽度更大，矩阵可以按实际宽度铺开。 */
  private compactMatrixWidth(): number {
    if (this.isRoundWatch()) {
      // task-237：矩阵卡宽度按圆屏中带定，卡内容宽 = 卡宽 - 2×卡内边距。
      return this.roundMatrixWidth() - 2 * this.matrixCardPadding();
    }
    return this.roundScreen ? 130 : 196;
  }

  private matrixLabelWidth(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 17 : 24;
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
    if (this.isRoundWatch()) {
      return 1;
    }
    if (this.n >= 10) {
      return 0;
    }
    return this.n >= 9 ? 1 : 2;
  }

  // ---------------------------------------------------------------- 矩阵几何
  // 1.0.1210：格子几何全部由「矩阵卡内容宽」推导，不再按 isWide / isWideTall 分档写死像素。
  // 旧代码在 939 vp 横屏给 56x56、在 707 vp 竖屏给 56x48、在 345 vp 手机给 46x26——
  // 同一份 UI 出现正方形与长方形两种延迟格（用户实测反馈）。现在唯一的规则是：
  //   格子边长 = 卡片内容宽 x matrixCellRatio()，并保证「表头 + n 列 + 间距」一定放得下。
  // 边长是 viewWidth 的连续函数：折叠 / 旋转 / 分屏 / 悬浮窗过程中格子随卡片等比缩放，
  // 没有 600 / 840 档位跳变；宽屏再用行高预算封顶，避免高瘦窗口里格子撑破首屏。

  /** 格子边长 / 卡片内容宽。0.125 时 4 线程矩阵约占卡片内容宽的 48%，与正文同级。 */
  private matrixCellRatio(): number {
    // task-216：TV 用 0.15（4 线程格子 85 -> 102 vp）。电视首屏上下留白充足，
    // 放大后矩阵卡整体约 518 vp，仍在右列 620 vp 的 Scroll 内。
    return this.tvMode ? 0.15 : 0.125;
  }

  /** 矩阵卡左右 padding：matrixCard() 必须用同一个表达式，否则内容宽算错、居中会出现偏差。 */
  private matrixCardPadding(): number {
    if (this.isCompact()) {
      return this.roundScreen ? 8 : 10;
    }
    return this.cardPaddingH();
  }

  /** 单列页面左右贴边距：build() 单列分支 padding left/right 的同一表达式。 */
  private narrowPagePadding(): number {
    if (this.isRoundWatch()) {
      return 0;
    }
    if (this.isCompact()) {
      return this.watchPadding();
    }
    // n >= 9（12 列以上）仍退回 10 vp：13 列要在 707 vp 里放下，比例留白会把格子压到读不出。
    return this.n >= 9 ? 10 : this.pagePaddingH();
  }

  /**
   * 矩阵卡内容宽（vp）。三种形态各按真实布局链推导，全部是 viewWidth 的函数：
   *   宽屏 = 页面内容宽 - 左列 - 24 - 2*卡padding（task-224：原 (24+8) 的 8 已删，宽屏左右对称）
   *   窄屏 = 页面内容宽 - 2*卡padding
   * 没有常量兜底（旧实现宽屏硬编码 640、窄屏硬编码 332），分屏 / 悬浮窗改宽度时这里跟着变。
   */
  private matrixContentWidth(): number {
    if (this.isCompact()) {
      return this.compactMatrixWidth();
    }
    const pageWidth: number = this.pageContentWidth();
    if (!this.isWide()) {
      return Math.max(120, pageWidth - 2 * this.matrixCardPadding());
    }
    return this.matrixContentWidthFor(pageWidth);
  }

  /** 页面内容宽（按给定窗口宽，双列档几何）：min(窗口宽, 1180) - 2*贴边。只用于跨断点尺寸对齐。 */
  private pageContentWidthFor(width: number): number {
    return Math.max(120, Math.min(width, 1180) - 2 * this.pagePaddingFor(width));
  }

  /** 卡片内边距（按给定页面内容宽）：1.8%，clamp 8~16 vp。 */
  private cardPaddingFor(pageWidth: number): number {
    return Math.round(this.clampNumber(pageWidth * 0.018, 8, 16));
  }

  /** 双列档矩阵卡内容宽（按给定页面内容宽）；渲染仍走 matrixContentWidth()，这里只做断点对齐的预演。 */
  private matrixContentWidthFor(pageWidth: number): number {
    // task-224：右边距 8 已去掉（宽屏左右对称），这里同步不再扣 8。
    const column: number = pageWidth - this.wideLeftWidthFor(pageWidth) - 24;
    return Math.max(120, column - 2 * this.cardPaddingFor(pageWidth));
  }

  /** 宽屏单行高度预算：视口高扣掉状态栏 / 导航条 / 页头 / 卡片头尾后按 n 等分。窄屏页面可滚动，不封顶。 */
  private wideRowBudget(): number {
    const chrome: number = this.statusBarHeight + this.navBarHeight + 206;
    const budget: number = Math.floor((this.viewHeight - chrome) / Math.max(1, this.n)) - 3;
    return this.clampNumber(budget, 24, 180);
  }

  /** 矩阵本体总宽：行表头 + n 列 + 列间距。 */
  private matrixTotalWidth(): number {
    const count: number = Math.max(1, this.n);
    return this.matrixLabelWidth() + count * this.matrixCellWidth() + (count - 1) * this.matrixCellGap();
  }

  /** 矩阵水平居中；矩阵比内容宽还宽（n>=9 需要横向滚动）时退化为左对齐，避免左侧被裁掉。 */
  private matrixAlign(): FlexAlign {
    if (this.isCompact()) {
      return FlexAlign.Start;
    }
    return this.matrixTotalWidth() <= this.matrixContentWidth() + 0.5 ? FlexAlign.Center : FlexAlign.Start;
  }

  /** 格子边长（正方形）：比例目标 / 列数放不下 / 行高预算，三者取小。 */
  private matrixCellWidth(): number {
    if (this.isCompact()) {
      const compactAvailable: number = this.compactMatrixWidth();
      const compactComputed: number = Math.floor(
        (compactAvailable - this.matrixLabelWidth() - (this.n - 1) * this.matrixCellGap()) / Math.max(1, this.n));
      // task-237：圆表上限从 30 抬到 34 —— 卡内容宽 148 vp 时算出 32 vp 格子。
      return this.roundScreen ? Math.max(20, Math.min(34, compactComputed)) : Math.max(24, Math.min(38, compactComputed));
    }
    const count: number = Math.max(1, this.n);
    const content: number = this.matrixContentWidth();
    const ideal: number = Math.round(content * this.matrixCellRatio());
    const fit: number = Math.floor(
      (content - this.matrixLabelWidth() - (count - 1) * this.matrixCellGap()) / count);
    const rowBudget: number = this.isWide() ? this.wideRowBudget() : 240;
    let cell: number = Math.min(ideal, fit, rowBudget);
    if (this.tightTall()) {
      // 1.0.1211：600-839 vp 单列档（Mate X7 展开竖屏 737 vp）格子曾达 85 vp，4 行把「复制 CSV /
      // 另存一份」挤出首屏，封顶 66 vp。
      cell = Math.min(cell, 66);
    }
    // 1.0.1213：单列档的格子从 600 vp 起线性收向「双列档在 840 vp 处的边长」。
    // 不改这一行的话，跨断点时矩阵卡宽度减半会让格子瞬掉 45%（MateBook 实测 95 -> 51 vp）。
    // 只在单列档收拢：双列档的格子本来就是矩阵卡内容的 12.5%，随窗口继续长大。
    if (!this.isWide()) {
      cell = this.bridgeCell(cell);
    }
    return this.clampNumber(cell, 18, 140);
  }

  /** 单列档在断点处要对齐的格子边长 = 双列布局在 840 vp、当前 n / 视口高度下的边长。 */
  private boundaryCellWidth(): number {
    return this.matrixCellWidthFor(WIDE_BREAKPOINT_VP);
  }

  /**
   * 单列档（600~840 vp）把格子边长线性收向双列档在断点处的边长。
   * 双列断点两侧格子尺寸因此连续：600 vp 处是单列自然值，840 vp 处正好等于双列值。
   * 600 vp 以上才有意义（手机 350 vp 不受影响），840 vp 之后走宽屏分支，不再经过这里。
   */
  private bridgeCell(natural: number): number {
    const target: number = this.boundaryCellWidth();
    // 1.0.1216（task-202 R8）：两段式桥接。
    //  - tightTall() 为真（窗口高 >= 700 vp，matrixCellWidth() 里的 66 vp 封顶生效）：起点上移到
    //    700 vp + 平方缓入，t=(w-700)/140、权重 t²。段落实测 712.35 vp 由 58.51 回到 65.88（≈封顶 66），
    //    839 vp 处 50.69，与 840 vp 的双列值 50.00 只差 0.69 vp，断点仍连续。
    //  - 其余（如 MateBook 696.68 vp 高，66 封顶不生效，自然格子 89~96 vp）：保留 600 vp 起点线性桥接。
    //    这一段自然值远大于断点值，改成缓入会把 760~820 vp 的格子抬高 13~21 vp、矩阵卡高约 +70 vp，
    //    「复制 CSV / 诊断模式」被挤出首屏，与 R8 自己的验收硬约束冲突，故保留线性。
    const capped: boolean = this.tightTall();
    const start: number = capped ? 700 : PHONE_SHORT_SIDE_VP;
    const span: number = WIDE_BREAKPOINT_VP - start;
    const t: number = this.clampNumber((this.viewWidth - start) / span, 0, 1);
    const weight: number = capped ? t * t : t;
    return natural + (target - natural) * weight;
  }

  /** 格子边长（按给定窗口宽，双列档几何）：与 matrixCellWidth() 的宽屏分支同一算式。 */
  private matrixCellWidthFor(width: number): number {
    const count: number = Math.max(1, this.n);
    const pageWidth: number = this.pageContentWidthFor(width);
    const content: number = this.matrixContentWidthFor(pageWidth);
    const ideal: number = Math.round(content * this.matrixCellRatio());
    const fit: number = Math.floor(
      (content - this.matrixLabelWidth() - (count - 1) * this.matrixCellGap()) / count);
    return this.clampNumber(Math.min(ideal, fit, this.wideRowBudget()), 18, 140);
  }

  // ---------------------------------------------------------------- 宽屏密度
  // 平板 / 2in1 的可用高度远大于手机：2880x1920（密度 2）有 960 vp 可排布，而改前
  // 4~6 线程格子固定 56 vp、正文字号 11.5~13 vp，内容只到 585 vp，下面 40% 是纯背景。
  // 下面这些 helper 是宽屏密度分支的常量；窄屏 / 手表 / TV，以及「宽但矮」
  // （横屏手机，viewHeight < 640）走的仍是原来的常量，输出逐像素不变。
  // tvMode（TV / 车机）自带遥控器焦点版式，即使 4K 大屏也不放大，保持原密度。
  // 1.0.1214：正文字号改走 bodyFont()，本函数定义未改，现在只由 logLayoutMetrics() 的诊断行引用。
  private isWideTall(): boolean {
    // 640 对 939x664 vp 的展开横屏只剩 24 vp 余量，形态切换的过渡帧一旦高度
    // 瞬时低于 640 就会翻成单列（用户可见的抖动）。抬到 700，让 664 走稳定单列、
    // 1280x800 平板仍为 true，行为不变。
    return this.isWide() && this.viewHeight >= 700 && !this.tvMode;
  }

  /**
   * 展开竖屏折叠机 / 大屏竖屏（600~839 vp 宽且 >= 700 vp 高，实测 Mate X7 707x773）：
   * 单列时「设备信息 + 开始测试 + 矩阵卡」就把首屏占满，导出按钮行贴在屏幕底边
   * （实测 y=2296~2416，屏幕高 2416），按钮下方的说明小字完全落在首屏之外。
   * 这里只在这个档位收紧纵向节奏，让导出按钮和它的说明回到首屏；双列断点
   * task-242（Mate X8 foldable @500dpi）：open 748.8×775.68 vp / close 362.24×782.08 vp 实测，
   *   形态 name 是 close/open（不是 single/double），deviceType 仍是 phone，两态都 <840 走单列；
   *   cell 65.15 / 39 vp 正方形、exportStacked=0（内容宽 710.80 / 326.24 ≥ 312）、四键并排
   *   350.4 / 158.1 vp 文字完整；inset top=38.72 bottom=0；open 态导出四键 y=719.7~767.7（诊断两键
   *   滚动后 601.6~649.6），滚到底页脚 731.2~745.9 < 屏高 775.68，均可达、无横向越界。
   * （isWide >= 840）、页面贴边距、矩阵格子宽高一律不动。
   */
  private tightTall(): boolean {
    return !this.isWide() && !this.isCompact() && this.viewWidth >= 600 && this.viewHeight >= 700;
  }

  /** 纵向间距：tightTall() 档位用紧凑值，其余设备逐像素保持原值。 */
  private vGap(base: number, tight: number): number {
    return this.tightTall() ? tight : base;
  }

  private clampNumber(value: number, min: number, max: number): number {
    return Math.max(min, Math.min(max, value));
  }

  /**
   * 宽屏左列最大宽度：矮屏 440，高屏放宽到 480 让两列更均衡。
   * 1.0.1214：改成窗口高 600→700 vp 的连续过渡（旧 isWideTall() 分档在 700 vp 处一步跳 40 vp）。
   * 注：pageContentWidth() 对宽屏封顶 1180 vp，左列上限 = (1180-2*24)*0.34 = 384.88 vp < 440，
   * 本上限在当前几何下取不到（实测 1200 / 1280 vp 窗口左列均为 384.88），改动是为消除分档本身。
   */
  private wideLeftMax(): number {
    const t: number = this.clampNumber((this.viewHeight - 600) / 100, 0, 1);
    return 440 + 40 * t;
  }

  /**
   * 宽屏左列宽度：页面内容宽的 34%，上限 wideLeftMax()（页内容宽封顶 1180 vp 时该上限不可达）。
   * 1.0.1213：改前是「max(340, floor((页面宽 - 24) / 3))」，840~1100 vp 之间左列被 340 钉死，
   * 窗口变宽时只有右列（矩阵卡）在长，两栏比例从 42%:58% 一路漂到 31%:69%。
   * 1.0.1216（task-202 R2）：取消 336 vp 下限，840~1642 vp 全域按 34% 分配；左列窄到放不下
   * 并排的两个诊断按钮时由 exportStacked() 改纵向堆叠，不再靠下限保证「诊断模式 · 已关闭」不截断。
   */
  private wideLeftWidthFor(pageWidth: number): number {
    // 1.0.1216（task-202 R2）：去掉 336 vp 下限，840~1642 vp 全域左列 = 页面内容宽 * 0.34。
    // 旧式 clamp(pageWidth * 0.34, 336, max) 在 840~1036 vp 之间把左列钉死，窗口变宽时只有右列
    // 矩阵卡在长，两栏比例从 42%:58% 漂到 34%:66%。左列窄到放不下并排按钮时由 exportStacked()
    // 改成纵向堆叠，不再靠 336 vp 下限保证「诊断模式 · 已关闭」不被截断。
    return this.clampNumber(pageWidth * 0.34, 0, this.wideLeftMax());
  }

  /** 宽屏左列目标宽度：见 wideLeftWidthFor()。 */
  private wideLeftWidth(): number {
    return this.wideLeftWidthFor(this.pageContentWidth());
  }

  /**
   * 格子高度 = 格子宽度。旧实现按形态给了三套高度（56 / clamp(宽*0.85,38,50) / 26），
   * 于是同一个 UI 在 939 vp 是正方形、在 707 vp 和 345 vp 都成了长方形。
   */
  private matrixCellHeight(): number {
    if (this.isCompact()) {
      // task-233：方屏手表（儿童表 wearablekid，480x408 px @320 = 240x204 vp）此前这里写死 26 vp，
      // 而宽度由 matrixCellWidth() 按「卡片内容宽/列数」算并封顶 38 vp —— 实测 16 格全是 38x26 vp 的长方形，
      // 与 1.0.1210 起承诺的「格子是正方形」不变量冲突。方屏改为边长 = 宽，恢复正方形。
      // 圆表仍返回 22 vp：圆屏可视区更窄，本任务没有该设备，未验证边长 30 vp 时 4 行是否仍完整，按最小影响保留旧值。
      // task-232：圆表本任务实测 466x466 圆屏，格子 27 vp 时 4 行在 146 vp 安全方框内完整，故圆表同样回到「边长 = 宽」。
      return this.matrixCellWidth();
    }
    return this.matrixCellWidth();
  }

  /**
   * 格子字号随边长缩放：手机 / 平板 / 2in1 共用同一套公式，两种形态视觉密度一致。
   * 1.0.1212：下限 9 -> 12 vp（表头 8.5 -> 10）。346 vp 悬浮窗里格子 39 vp 时旧公式算到 7.8、
   * 被 9 兜住，数字比正文（12~13 vp）小一档，窗口越小越难读；可读下限优先于等比缩放。
   */
  private matrixFontSize(): number {
    if (this.isRoundWatch()) {
      // task-232：圆表格子 27 vp，5 个字符（"123.4"）的墨迹宽约 2.48×字号，封顶 10 vp 才不截断。
      return Math.min(11.5, Math.round(this.matrixCellWidth() * 0.37 * 10) / 10);
    }
    if (this.isCompact()) {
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
      return this.n >= 6 ? 11 : 11.5;
    }
    return this.clampNumber(this.matrixCellWidth() * 0.20, 12, 18) * this.tvBoost();
  }

  private matrixHeaderFontSize(): number {
    if (this.isRoundWatch()) {
      return 10;
    }
    if (this.isCompact()) {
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
    return this.clampNumber(this.matrixCellWidth() * 0.18, 10, 13.5) * this.tvBoost();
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
    // task-270：与 finishTest 的「一轮」口径一致（每个有序对 1 遍）。
    this.totalPairs = this.n * (this.n - 1);
    this.caption = '实时原始值 · ns/op';
    this.statusText = '准备中…';
    this.hasResult = false;
    this.diagRoundDone = false;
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
    this.tvScheduleSyncFocus();
    this.startFramePump();
    if (this.isCompact()) {
      // 手表一屏放不下：点开始后自动把矩阵滚进视野。
      // task-263：滚动量必须保证「开始/停止」按钮行整行仍留在视口内——圆表视口只有 233 vp，
      // 旧版固定滚 210 vp 会把整行顶出屏幕，用户点不到「停止」（命中落到 Scroll 上）。
      // 现在按实测的按钮行顶边夹紧，见 compactScrollOffset()。
      const matrixOffset: number = this.compactScrollOffset();
      setTimeout(() => {
        try {
          this.scroller.scrollTo({ xOffset: 0, yOffset: matrixOffset, animation: { duration: 300 } });
        } catch (error) {
        }
      }, 80);
    }
  }

  /**
   * task-263：手表运行期自动滚动量（vp）。约束是滚动后「开始/停止」按钮行必须整行可见。
   *   圆表：滚动视口 233×233 但屏幕是圆的，按钮行宽 197 vp（roundActionWidth），
   *         整行落进圆内要求其顶边在视口中的 y ≥ 54 vp（弦宽 197 vp 的解）；
   *         实测按钮行顶边在内容坐标系 93.5 vp ⇒ 安全滚动量 ≈ 39 vp。
   *   方表：矩形屏只需在顶边留 6 vp 余量，实测顶边 58.5 vp ⇒ ≈ 52 vp。
   * 顶边取自 actionRow 的 onAreaChange；测不到时退回上面实测确认的安全常量。
   */
  private compactScrollOffset(): number {
    const round: boolean = this.roundScreen;
    const safeTop: number = round ? 54 : 6;
    const fallback: number = round ? 39 : 52;
    const wanted: number = round ? 210 : 170;
    const top: number = this.actionRowTop;
    if (!(top > safeTop)) {
      return fallback;
    }
    return Math.max(0, Math.min(wanted, top - safeTop));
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
            rowLabel + '-' + columnLabel + ' ' + this.fmtUi(result.latency) +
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
    // task-270：一轮 = 每个有序对 1 遍，totalPairs 与 n*(n-1) 同口径；完成行
    // 只报线程对数，不再写「每对 2 遍」。
    let summary: string = '完成 · ' + this.n * (this.n - 1) + ' 个线程对';
    if (naPairs > 0) {
      summary += ' · ' + naPairs + ' 个 N/A（绑核失败）';
    }
    this.statusText = summary + ' · 用时 ' + elapsed + ' s';
    this.qualityText = this.qualityHint();
    this.lastCsv = benchCsv();
    this.lastCsvName = 'thread_latencies_' + this.timestamp() + '.csv';
    if (this.lastCsv.length > 0) {
      this.hasResult = true;
      this.savedMessage = this.isCar() ? '结果已生成，点「另存一份」保存（可存到「下载」）'
        : '结果已生成，尚未保存 · 点「另存一份」选择保存位置（可存到「下载」）';
    }
    // 只有诊断模式下完整跑完的一轮，才解锁「导出诊断报告」。
    this.diagRoundDone = this.hasResult && this.diagMode;
    // task-216：跑完后 btn_start 由禁用翻回启用，原焦点已经丢了，这里补一次落焦。
    this.tvScheduleSyncFocus();
  }

  private abortTest(): void {
    this.stopTimer();
    this.running = false;
    this.caption = '已停止 · 部分结果';
    this.diagRoundDone = false;
    const naPairs: number = this.countNaPairs();
    if (naPairs > 0) {
      this.statusText = '已停止 · 已完成 ' + this.donePairs + '/' + this.totalPairs +
        ' 次测量 · ' + naPairs + ' 个 N/A';
    } else {
      this.statusText = '已停止 · 已完成 ' + this.donePairs + '/' + this.totalPairs +
        ' 次测量';
    }
    // task-223 D3（唯一与 tvMode 无关的改动）：按 finishTest() 的口径重算 CSV，让中止后已经测到的
    // 部分结果能导出；diagRoundDone 保持 false —— 诊断报告仍要求完整跑完一轮。
    if (this.donePairs > 0) {
      this.lastCsv = benchCsv();
      this.lastCsvName = 'thread_latencies_' + this.timestamp() + '.csv';
      if (this.lastCsv.length > 0) {
        this.hasResult = true;
        this.savedMessage = '已停止 · 部分结果可导出';
      } else {
        this.savedMessage = ' ';
      }
    } else {
      this.savedMessage = ' ';
    }
    this.tvScheduleSyncFocus();
  }

  private failTest(error: string): void {
    this.stopTimer();
    this.running = false;
    this.diagRoundDone = false;
    this.caption = '结果矩阵 · ns/op';
    this.statusText = '测试失败：' + (error.length > 0 ? error : '原生错误');
    this.savedMessage = ' ';
    this.tvScheduleSyncFocus();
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

  /** 导出诊断报告：诊断模式开启且已跑完一轮才可用；DocumentViewPicker 自选位置，单文件 JSON。 */
  private async exportDiag(): Promise<void> {
    if (!this.canExportDiag()) {
      this.savedMessage = this.diagExportHint().length > 0
        ? this.diagExportHint() : '开启诊断模式并跑完一轮测试后可导出报告';
      return;
    }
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
      // 导出前自校验：拼装后的字符串必须仍是一个配平的 JSON 对象，否则宁可不写文件。
      if (!this.isBalancedJsonObject(json)) {
        this.savedMessage = '报告生成失败，请重跑';
        return;
      }
      const options = new picker.DocumentSaveOptions();
      options.newFileNames = ['CoherencyLatency_diag_' + this.diagStamp() + '.json'];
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
      this.savedMessage = '诊断报告已保存到：' + this.readableSavedPath(uris[0]);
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

  /** 反馈邮件模板：固定话术，附件即诊断报告，不需要用户手填任何字段。 */
  private mailTemplate(): string {
    return '【CoherencyLatency 诊断报告】\n' +
      '附件是本机导出的诊断报告（JSON），已包含设备与环境信息、线程延迟矩阵、重复性、同核对照、负载采样与绑核自检结果。\n' +
      '请协助分析。';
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
      // task-270：平均 / 最小 / 最大同样是最终结果，先量化到 0.25 再存。
      this.statMin = this.quantizeNs(min);
      this.statMax = this.quantizeNs(max);
      this.statAverage = this.quantizeNs(sum / count);
    }
  }

  /**
   * task-270：最终结果量化到 0.25 ns，与原生侧 cl_quant_ns() 同一口径。
   * 只在 v >= 0 时量化；NaN / 负占位原样返回，调用方的占位分支（x / · / N/A）不受影响。
   */
  private quantizeNs(value: number): number {
    if (!Number.isFinite(value) || value < 0) {
      return value;
    }
    return Math.floor(value * 4 + 0.5) / 4;
  }

  /**
   * task-36: numeric UI value = quantize to 0.25 ns, then round to 1 decimal.
   * Used by both the cell/stat text and the heat-map color; exports never go through here.
   */
  private uiValue(value: number): number {
    return Math.round(this.quantizeNs(value) * 10) / 10;
  }

  /**
   * task-270：UI 显示口径 —— 在量化值上再四舍五入到 1 位小数，整数不带 .0。
   * 50 -> 50、50.25 -> 50.3、50.5 -> 50.5、50.75 -> 50.8。
   * 导出（CSV / 诊断报告）不经这里：两处都是原生 format_ns_final() 产出的原文，
   * App 只做透传（lastCsv = benchCsv()、json = benchDiagReport()），所以导出只可能
   * 出现 50 / 50.25 / 50.5 / 50.75 四种形态。
   */
  private fmtUi(value: number): string {
    const rounded: number = this.uiValue(value);
    return rounded === Math.round(rounded) ? rounded.toFixed(0) : rounded.toFixed(1);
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

  /**
   * 焦点环配色：只有车机改用「浅色主题深色环」，深色主题仍是白环。
   * task-240：isCar() 为假时直接返回 #FFFFFF —— 与车机补丁之前 btn_start / btn_stop /
   * 诊断模式 / 导出诊断报告 / 复制 CSV / 另存一份 上硬编码的 '#FFFFFF' 逐字相同，
   * 保证电视（以及手机 / 平板 / 2in1 / 手表）的取值与打补丁前完全一致。
   */
  private tvRingColor(): string {
    if (!this.isCar()) {
      return '#FFFFFF';
    }
    return this.darkMode ? '#FFFFFF' : '#0F172A';
  }

  private tvRingMetric(): ColorMetrics {
    return ColorMetrics.numeric(this.darkMode ? 0xFFFFFFFF : 0xFF0F172A);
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
    return this.fmtUi(value);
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
    // task-36: heat-map color must use the same twice-quantized UI values as the cell text.
    return this.heatColor(this.uiValue(value), this.uiValue(this.minimum()), this.uiValue(this.maximum()));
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
      .fontSize(this.bodyFont(12, 12.5))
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
        .fontSize(this.isCompact() ? 11.5 : this.bodyFont(13, 13.5))
        .fontColor(this.textSecondary())
        .fontFamily('monospace')
        .textAlign(TextAlign.Start)
        .width('100%')
      if (this.physicalCount > 0) {
        Text('物理核 ' + this.physicalCount + ' 个' + (this.hasSmt ?
          ' · 同核超线程：' + this.smtText : ''))
          .fontSize(this.isCompact() ? 10 : this.bodyFont(11.5, 12.5))
          .fontColor(this.textSecondary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.n < this.logicalCores) {
        Text('可稳定绑定 ' + this.n + ' 个线程，另有 ' +
          (this.logicalCores - this.n) + ' 个线程未纳入矩阵（系统限制）')
          .fontSize(this.isCompact() ? 10 : this.bodyFont(11.5, 12.5))
          .fontColor(this.textTertiary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.hasSmt) {
        Text('测量对象：' + this.coreLabel() + ' 共 ' + this.n + ' 个逻辑线程；同核两个线程之间的延迟通常约 25 ns（22–28 ns）')
          .fontSize(this.isCompact() ? 10 : this.bodyFont(11.5, 12.5))
          .fontColor(this.textTertiary())
          .textAlign(TextAlign.Start)
          .margin({ top: 6 })
          .width('100%')
      }
      Text('固定参数：' + this.n + ' 个逻辑线程 · 1,000,000 次 · 3 轮 · Bounce')
        .fontSize(this.isCompact() ? 10 : this.bodyFont(11.5, 12.5))
        .fontColor(this.textTertiary())
        .textAlign(TextAlign.Start)
        .margin({ top: 6 })
        .width('100%')
      Text(this.versionText)
        .fontSize(this.isCompact() ? 9.5 : this.bodyFont(11, 11.5))
        .fontColor(this.textTertiary())
        .textAlign(TextAlign.Start)
        .margin({ top: 4 })
        .width('100%')
    }
    .alignItems(HorizontalAlign.Start)
    .padding(this.isCompact() ? (this.roundScreen ? 10 : 12) : this.cardPaddingH())
    .width(this.isRoundWatch() ? this.roundInfoWidth() : '100%')
    .backgroundColor(this.cardColor())
    .borderRadius(this.cardRadius())
    .margin({ top: this.isCompact() ? 10 : this.sectionGap() })
  }

  @Builder
  private matrixCard() {
    Column() {
      Row() {
        Text(this.isCompact() ? '最终结果 · ns/op' : this.caption)
          .fontSize(this.isCompact() ? 10.5 : this.bodyFont(12, 13))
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
      .margin({ bottom: this.vGap(10, 6) })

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
        .justifyContent(this.matrixAlign())
      }
      .scrollable(ScrollDirection.Horizontal)
      // task-232：圆表格子已收进 130 vp 卡内容宽（4×27 + 表头 17 + 3），不存在横向溢出；
      // 关掉这层内嵌横向滚动，避免表冠/滚轮的滚动事件被它吃掉、页面滚不到页脚。
      .enableScrollInteraction(!this.isRoundWatch())
      .scrollBar(BarState.Off)
      .width('100%')

      Row() {
        if (!this.isCompact()) {
          Text('低').fontSize(this.tvMode ? 13.65 : 10.5).fontColor(this.textTertiary())
          Row()
            .width(72)
            .height(6)
            .borderRadius(3)
            .linearGradient({
              angle: 90,
              colors: [['#12B76A', 0.0], ['#F79009', 0.5], ['#F04438', 1.0]]
            })
            .margin({ left: 6, right: 6 })
          Text('高').fontSize(this.tvMode ? 13.65 : 10.5).fontColor(this.textTertiary())
          Blank()
        }
        Text(this.isCompact() ?
          ('平均 ' + this.fmtUi(this.average()) + ' · 最大 ' + this.fmtUi(this.maximum()) + ' ns') :
          ('平均 ' + this.fmtUi(this.average()) + ' · 最小 ' + this.fmtUi(this.minimum()) +
            ' · 最大 ' + this.fmtUi(this.maximum()) + ' ns'))
          .fontSize(this.isCompact() ? 9.5 : (this.tvMode ? 13.65 : 10.5))
          .fontColor(this.textSecondary())
      }
      .width('100%')
      .margin({ top: this.vGap(10, 6) })

      if (this.countNaPairs() > 0) {
        Text('N/A = 该线程对未能精确绑定到指定逻辑线程')
          .fontSize(this.tvMode ? 14.3 : 11)
          .fontColor(this.textTertiary())
          .margin({ top: 6 })
          .width('100%')
      }
      if (this.hasSmt) {
        Text('带 * 的线程互为同核超线程（' + this.smtText + '）；这些格子通常约 25 ns（22–28 ns）')
          .fontSize(this.tvMode ? 14.3 : 11)
          .fontColor(this.textTertiary())
          .margin({ top: 6 })
          .width('100%')
      }
    }
    .alignItems(HorizontalAlign.Start)
    .padding(this.matrixCardPadding())
    // task-237：圆表矩阵卡按中带定宽（164 vp），16 格 32×32 vp 全部正方形、整块可见。
    .width(this.isRoundWatch() ? this.roundMatrixWidth() : '100%')
    .backgroundColor(this.cardColor())
    .borderRadius(this.cardRadius())
    .margin({ top: this.isCompact() ? 10 : this.sectionGap() })
  }


  // -------------------------------------------------------------------------
  // 响应式页面骨架：单屏/双屏单列，三屏/平板/2in1 双列
  // -------------------------------------------------------------------------

  @Builder
  private pageHeader() {
    Text('CoherencyLatency')
      .fontSize(this.titleFontSize())
      .fontWeight(FontWeight.Bold)
      .fontColor(this.textPrimary())
      .textAlign(this.isCompact() ? TextAlign.Center : TextAlign.Start)
      .width(this.isRoundWatch() ? this.roundHeaderWidth() : '100%')
    Text(this.isCompact() && this.roundScreen ? '缓存一致性延迟测试' : '缓存一致性延迟测试 · HarmonyOS 原生版')
      .fontSize(this.subtitleFontSize())
      .fontColor(this.textSecondary())
      .textAlign(this.isCompact() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: 2 })
      .width(this.isRoundWatch() ? this.roundHeaderWidth() : '100%')
  }

  @Builder
  private actionSection() {
    Row() {
      Button(this.running ? '测试中…' : '开始测试')
        .fontSize(this.isCompact() ? (this.isRoundWatch() ? 12.5 : 14) : (this.tvMode ? 19.5 : 15))
        .fontWeight(FontWeight.Bold)
        .fontColor('#FFFFFF')
        .backgroundColor(this.accentColor())
        .borderRadius(12)
        .height(this.btnHeight())
        .layoutWeight(this.isCompact() ? 3 : 2)
        .id('btn_start')
        .border({ width: this.tvMode && this.focusKey === 'start' ? 3 : 0, color: this.tvRingColor() })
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
        .fontSize(this.isCompact() ? (this.isRoundWatch() ? 12.5 : 13) : (this.tvMode ? 19.5 : 15))
        .padding(this.isCompact() ? { left: 2, right: 2 } : { left: 16, right: 16 })
        .fontWeight(FontWeight.Bold)
        .fontColor(this.textPrimary())
        .backgroundColor(this.stopColor())
        .borderRadius(12)
        .border({ width: this.tvMode && this.focusKey === 'stop' ? 3 : 1, color: this.tvMode && this.focusKey === 'stop' ? this.tvRingColor() : this.lineColor() })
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
    // task-237：圆表按钮行落在最宽的中带（92~136 vp，弦宽 197 vp）。
    .width(this.isRoundWatch() ? this.roundActionWidth() : '100%')
    .margin({ top: this.isCompact() ? 10 : this.sectionGap() })
    // task-263：只记录按钮行顶边，供手表夹紧运行期滚动量；非手表直接返回，不改任何排版。
    .onAreaChange((oldValue: Area, newValue: Area) => {
      if (!this.isCompact()) {
        return;
      }
      try {
        // 页面已滚动时 globalPosition 会变小，取最大值即可稳定拿到未滚动时的顶边。
        if (this.scroller.currentOffset().yOffset > 0.5) {
          return;
        }
      } catch (error) {
      }
      const top: number = Number(newValue.globalPosition.y);
      if (!Number.isNaN(top) && top > this.actionRowTop) {
        this.actionRowTop = top;
      }
    })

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
    .width(this.isRoundWatch() ? this.roundProgressWidth() : '100%')
    .margin({ top: this.isRoundWatch() ? 12 : this.vGap(18, 12) })

    Text(this.statusText)
      .fontSize(this.isRoundWatch() ? 10.5 : (this.isCompact() ? 11 : 12.5))
      .fontColor(this.textSecondary())
      .textAlign(this.isRoundWatch() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: this.isRoundWatch() ? 4 : (this.isCompact() ? 6 : 8) })
      .width(this.isRoundWatch() ? this.roundStatusWidth() : '100%')

    if (this.qualityText.length > 0) {
      Text('⚠ ' + this.qualityText)
        .fontSize(11.5)
        .fontColor(this.warnColor())
        .textAlign(this.isRoundWatch() ? TextAlign.Center : TextAlign.Start)
        .margin({ top: 6 })
        .width(this.isRoundWatch() ? this.roundStatusWidth() : '100%')
    }

    if (this.tvMode) {
      Text('遥控器：方向键移动焦点 · OK 键确认')
        .fontSize(11.5)
        .fontColor(this.textTertiary())
        .margin({ top: 4 })
        .width('100%')
    }
  }

  /**
   * 导出区按钮字号：15 vp 起，随左列宽在 336→360 vp 之间连续过渡到 17 vp，不取整。
   * 1.0.1214：旧实现是 wideLeftWidth() >= 360 ? 17 : 15 的硬分档——左列跨 360 vp 时字号跳 13%
   * （TripleFold 展开到 1107 vp 时左列 360.22 vp，正好踩在台阶上）。改成连续曲线后，同样宽的左列仍然
   * 取 17 vp，336 vp 左列（939 vp 窗口）仍是 15 vp。
   * 1.0.1216（task-202 R1/R2）：去掉 0.5 vp 量化；R2 取消 336 vp 下限后左列可窄到 271 vp，
   * 并排放不下时由 exportStacked() 纵向堆叠，字号保持 15 vp 不再下调。
   * 1.0.1215：再乘高度因子 clamp((viewHeight-700)/100,0,1)，MateBook（696.68 vp，低于 700）左列 384.88
   * 仍取 15 vp，与旧版完全一致；否则 2in1 上导出按钮会比旧版大（超出「典型形态 ±0.5」硬约束）。
   * 实测（旧/新）：phone 15/15、triple-double 15/15、triple 17/16.5、平板 17/17、MateBook 15/15。
   */
  private exportFont(): number {
    if (this.isRoundWatch()) {
      // task-232：146 vp 内容宽，「诊断模式 · 已关闭」墨迹 103 vp + 两侧 12 vp 内边距 = 127 vp。
      return 13;
    }
    const tw: number = this.clampNumber((this.wideLeftWidth() - 336) / 24, 0, 1);
    const th: number = this.clampNumber((this.viewHeight - 700) / 100, 0, 1);
    // 1.0.1216（task-202 R1）：同 bodyFont()，去掉 0.5 vp 量化，导出按钮字号随窗口连续变化。
    // task-216：TV 只放大 1.15 倍。左列 385 vp / 两键并排时每键 192 vp，「诊断模式 · 已关闭」9 个字
    // 在 19.5 vp 下墨迹 175 vp、加内边距 207 vp 会被截断（5561 实测）；17.25 vp 时 155 vp 可以放下。
    return (15 + 2 * tw * th) * (this.tvMode ? 1.15 : 1);
  }

  /**
   * task-202 R2：宽屏左列窄到放不下并排的两个诊断按钮时改纵向堆叠。
   * 左列下限 336 vp 取消后，840~989 vp 窗口的左列只有 271~320 vp，两键并排时每键 130~155 vp；
   * 「诊断模式 · 已关闭」实测墨迹宽 118.95 vp（15 vp 字号）+ 两侧 16 vp 内边距 = 151 vp，放不下
   * （task-199 在 297 vp 左列已实测截断）。堆叠后每键占满左列、字号不变，左列高度只多 48+10 vp，
   * 仍在左列 Scroll 的首屏内。
   */
  private exportStacked(): boolean {
    // task-219：单列也有同一个下限。320 vp 内容宽只有 300 vp，两键并排每键 150 vp，而
    // 「诊断模式 · 已关闭」墨迹 118.95 vp（15 vp 字号）+ 两侧 16 vp 内边距 = 150.95 vp，
    // 差 1 vp 放不下 → 省略号截断（实测 _t219/crop_diag320.png）。并排每键 ≥ 151 vp 需内容宽
    // ≥ 312 vp，故单列内容宽 < 312 vp 时同样纵向堆叠（每键占满内容宽，字号不变）。
    // 350.61 vp（5555 single，内容 330.61）与 640 vp（内容 620）都不触发，版式逐位不变。
    if (this.isWide()) {
      return this.wideLeftWidth() < 320;
    }
    return this.pageContentWidth() < 312;
  }

  /** 导出诊断报告的唯一解锁条件：诊断模式开启 + 已跑完一轮 + 本轮结果有效 + 当前不在测量。 */
  private canExportDiag(): boolean {
    return this.diagMode && this.diagRoundDone && this.hasResult && !this.running;
  }

  /** 导出按钮下方的说明小字；返回空串表示不显示。 */
  private diagExportHint(): string {
    if (!this.diagMode) {
      return '开启诊断模式并跑完一轮测试后可导出报告';
    }
    if (this.running) {
      return '诊断测试进行中，跑完这一轮即可导出报告';
    }
    if (!this.diagRoundDone) {
      return '诊断模式已开启，请点「开始测试」跑完一轮';
    }
    return '';
  }

  private pad2(value: number): string {
    return value < 10 ? '0' + value.toString() : value.toString();
  }

  /** 报告文件名时间戳：yyyyMMdd_HHmm（到分钟即可，避免同分钟重名）。 */
  private diagStamp(): string {
    const now: Date = new Date();
    return now.getFullYear().toString() + this.pad2(now.getMonth() + 1) + this.pad2(now.getDate()) +
      '_' + this.pad2(now.getHours()) + this.pad2(now.getMinutes());
  }

  /**
   * task-202 R2：「诊断模式 · 已关闭」/「导出诊断报告」。同一个组件定义，由 stacked 决定方向：
   * 堆叠时 width('100%') 占满左列，并排时 layoutWeight(1) 平分（layoutWeight 优先于 width，
   * 与旧版逐位一致）。字号始终用 exportFont()，不再靠 336 vp 左列下限保证不截断。
   */
  @Builder
  private diagModeButton(stacked: boolean) {
    Button(this.diagMode ? '诊断模式 · 已开启' : '诊断模式 · 已关闭')
      .fontSize(this.exportFont())
      .fontWeight(FontWeight.Bold)
      .fontColor(this.diagMode ? '#FFFFFF' : this.accentDark())
      .backgroundColor(this.diagMode ? this.accentColor() : this.cardColor())
      .borderRadius(12)
      .border({
        width: this.tvMode && this.focusKey === 'diagmode' ? 3 : (this.diagMode ? 0 : 1),
        color: this.tvMode && this.focusKey === 'diagmode' ? this.tvRingColor() : this.accentBorder()
      })
      .height(this.btnHeight())
      .layoutWeight(stacked ? 0 : 1)
      .width('100%')
      // task-224：窄档内容宽只有 314.6 vp（350.61 vp 窗口 - 2×18），并排两键每键 152.3 vp，
      // 「诊断模式 · 已关闭」墨迹 118.95 vp + 两侧 16 vp = 150.95 vp 只剩 0.35 vp 余量 → 内边距降到 12 vp。
      .padding({ left: this.isWide() ? 16 : 12, right: this.isWide() ? 16 : 12 })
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
  }

  @Builder
  private diagExportButton(stacked: boolean) {
    Button('导出诊断报告')
      .fontSize(this.exportFont())
      .fontWeight(FontWeight.Bold)
      .fontColor(this.accentDark())
      .backgroundColor(this.cardColor())
      .borderRadius(12)
      .border({ width: this.tvMode && this.focusKey === 'diag' ? 3 : 1, color: this.tvMode && this.focusKey === 'diag' ? this.tvRingColor() : this.accentBorder() })
      .height(this.btnHeight())
      .layoutWeight(stacked ? 0 : 1)
      .width('100%')
      .padding({ left: this.isWide() ? 16 : 12, right: this.isWide() ? 16 : 12 })
      // task-224：并排时不再靠 margin 让间距（Row.space 负责），两键严格等宽。
      .margin({ top: stacked ? 10 : 0 })
      .id('btn_diag')
      .focusable(this.tvMode)
      .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
      .onFocus(() => { this.focusKey = 'diag'; })
      .enabled(this.canExportDiag())
      .opacity(this.canExportDiag() ? 1 : 0.45)
      .onClick(() => {
        this.exportDiag().catch((error: BusinessError) => {
          this.savedMessage = '保存失败：' + error.message;
        });
      })
  }

  /** task-237：导出两键共用一份组件定义；stacked=true 是圆表纵向堆叠（layoutWeight 0），
   *  false 是并排等宽（Row + space 10，两键 layoutWeight(1) 严格平分）。 */
  @Builder
  private exportCsvButton(stacked: boolean) {
    Button('复制 CSV')
      .fontSize(this.exportFont())
      .fontWeight(FontWeight.Bold)
      .fontColor(this.accentColor())
      .backgroundColor(this.cardColor())
      .borderRadius(12)
      .border({ width: this.tvMode && this.focusKey === 'csv' ? 3 : 1, color: this.tvMode && this.focusKey === 'csv' ? this.tvRingColor() : this.accentBorder() })
      .height(this.btnHeight())
      .layoutWeight(stacked ? 0 : 1)
      .width('100%')
      .id('btn_csv')
      .focusable(this.tvMode)
      .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
      .onFocus(() => { this.focusKey = 'csv'; })
      .enabled(this.hasResult && !this.running)
      .opacity(this.hasResult && !this.running ? 1 : 0.5)
      .onClick(() => {
        this.copyCsv();
      })
  }

  @Builder
  private exportSaveButton(stacked: boolean) {
    Button('另存一份')
      .fontSize(this.exportFont())
      .fontWeight(FontWeight.Bold)
      .fontColor(this.accentDark())
      .backgroundColor(this.cardColor())
      .borderRadius(12)
      .border({ width: this.tvMode && this.focusKey === 'save' ? 3 : 1, color: this.tvMode && this.focusKey === 'save' ? this.tvRingColor() : this.accentBorder() })
      .height(this.btnHeight())
      .layoutWeight(stacked ? 0 : 1)
      .width('100%')
      .margin({ top: stacked ? 10 : 0 })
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

  @Builder
  private exportSection() {
    // task-224：两键等宽。原来第二键靠 margin-left 10 vp 让出间距，导致「另存一份」比
    //「复制 CSV」窄 10 vp；窄档下诊断两键同理（第二键少 10 vp 可用宽度）。改用 Row.space。
    // task-232：圆表 146 vp 内容宽放不下并排两键（各 68 vp，「复制 CSV」墨迹 60 vp 会被截成「复…」），
    // 圆表改纵向堆叠，每键占满内容宽。非圆表仍是 Row + space 10，逐位不变。
    // task-237：非圆表必须保持 task-224 的等宽行为 —— Row({space:10}) + 两键 layoutWeight(1)。
    // 合并树（task-232）把它改成 Flex + 第二键 margin，实测平板 191/181 vp、5557 同样 +5/−5；
    // 这里改回来，只有圆表才纵向堆叠（圆屏中带弦宽放不下并排两键）。
    if (this.isRoundWatch()) {
      Column() {
        this.exportCsvButton(true)
        this.exportSaveButton(true)
      }
      .width(this.roundExportWidth())
      .margin({ top: 12 })
    } else {
      Row({ space: 10 }) {
        this.exportCsvButton(false)
        this.exportSaveButton(false)
      }
      .width('100%')
      .margin({ top: this.vGap(12, 8) })
    }

    // task-208：换排布时旧排布作为残影叠在新排布之上淡出（见 startBtnFade）。
    Stack() {
      this.exportBtnBase()
      if (this.btnGhostOn) {
        Column() {
          this.exportBtnGhost()
        }
        .width('100%')
        .opacity(this.btnGhostAlpha)
        // task-211：残影层只是视觉覆盖，点击必须穿透到实时版式。
        .hitTestBehavior(HitTestMode.None)
      }
    }
    .width(this.isRoundWatch() ? this.roundExportWidth() : '100%')
    .alignContent(Alignment.Top)
    .margin({ top: 10 })

    Text(this.diagExportHint().length > 0
      ? this.diagExportHint()
      : '报告已就绪：点「导出诊断报告」，把 JSON 文件发到 ddyibb@163.com 即可。')
      .fontSize(this.bodyFont(11.5, 12.5))
      .fontColor(this.textTertiary())
      .textAlign(this.isRoundWatch() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: 6 })
      .width(this.isRoundWatch() ? this.roundExportWidth() : '100%')

    Text(this.savedMessage)
      .fontSize(this.bodyFont(11.5, 12.5))
      .fontColor(this.textTertiary())
      .textAlign(this.isRoundWatch() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: 6 })
      .width(this.isRoundWatch() ? this.roundExportWidth() : '100%')

    Text('数值是每次原子操作的往返延迟，越低越好。导出后可导入表格软件。')
      .fontSize(this.bodyFont(11.5, 12.5))
      .fontColor(this.textTertiary())
      .textAlign(this.isRoundWatch() ? TextAlign.Center : TextAlign.Start)
      .margin({ top: 18 })
      .width(this.isRoundWatch() ? this.roundExportWidth() : '100%')
      // 车机 600 vp 高：这句说明性小字占 2 行 + 18 vp 上边距，去掉后页脚四项才能进首屏。
      .visibility(this.isCar() ? Visibility.None : Visibility.Visible)
  }

  /** task-237：圆表页脚四项，每项单行不折字；非圆表仍是原来的一行 Flex（NoWrap）。 */
  @Builder
  private footerItem(label: string, itemId: string, dlg: number) {
    Text(label)
      .fontSize(this.bodyFont(12, 13))
      .fontColor(this.textSecondary())
      .id(itemId)
      .maxLines(1)
      .focusable(this.tvMode)
      .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
      .onFocus(() => {
        if (this.tvMode) {
          this.focusKey = itemId;
        }
      })
      .onClick(() => {
        if (dlg === 2 || dlg === 4) {
          this.showFullLicense = false;
        }
        this.aboutDlg = dlg;
      })
  }

  @Builder
  private footerSection() {
    if (this.isCompact()) {
      // task-237：紧凑档（圆表 233×233 与儿童表 240×204）页脚改 2×2，四项各自单行显示。
      // 改前一行放不下：5557 实测 204 vp 内容需要 ~240 vp，Flex 把它们折成「关/于」「问题反/馈」。
      Column({ space: 6 }) {
        Row({ space: 8 }) {
          this.footerItem('关于', 'btn_about', 1)
          Text('·').fontSize(12).fontColor(this.textTertiary())
          this.footerItem('开源许可', 'btn_license', 2)
        }
        .width('100%')
        .justifyContent(FlexAlign.Center)
        Row({ space: 8 }) {
          this.footerItem('隐私说明', 'btn_privacy', 3)
          Text('·').fontSize(12).fontColor(this.textTertiary())
          this.footerItem('问题反馈', 'btn_feedback', 4)
        }
        .width('100%')
        .justifyContent(FlexAlign.Center)
      }
      .width(this.isRoundWatch() ? this.roundFooterWidth() : '100%')
      .margin({ top: 10 })
    } else {
      Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
      Text('关于')
        .fontSize(this.bodyFont(12, 13))
        .fontColor(this.textSecondary())
        .id('btn_about')
        .focusable(this.tvMode)
        .border({ width: this.tvMode && this.isCar() && this.focusKey === 'about' ? 2 : 0, color: this.tvRingColor(), radius: 4 }) // task-240：2 vp 焦点环仅车机
        .onFocus(() => {
          if (this.tvMode) {
            this.focusKey = 'about';
          }
        })
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onClick(() => {
          this.aboutDlg = 1;
        })
      Text('·').fontSize(this.bodyFont(12, 13)).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('开源许可')
        .fontSize(this.bodyFont(12, 13))
        .fontColor(this.textSecondary())
        .id('btn_license')
        .focusable(this.tvMode)
        .border({ width: this.tvMode && this.isCar() && this.focusKey === 'license' ? 2 : 0, color: this.tvRingColor(), radius: 4 }) // task-240：2 vp 焦点环仅车机
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onFocus(() => {
          if (this.tvMode) {
            this.focusKey = 'license';
          }
        })
        .onClick(() => {
          this.showFullLicense = false;
          this.aboutDlg = 2;
        })
      Text('·').fontSize(this.bodyFont(12, 13)).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('隐私说明')
        .fontSize(this.bodyFont(12, 13))
        .fontColor(this.textSecondary())
        .id('btn_privacy')
        .focusable(this.tvMode)
        .border({ width: this.tvMode && this.isCar() && this.focusKey === 'privacy' ? 2 : 0, color: this.tvRingColor(), radius: 4 }) // task-240：2 vp 焦点环仅车机
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onFocus(() => {
          if (this.tvMode) {
            this.focusKey = 'privacy';
          }
        })
        .onClick(() => {
          this.aboutDlg = 3;
        })
      Text('·').fontSize(this.bodyFont(12, 13)).fontColor(this.textTertiary()).margin({ left: 6, right: 6 })
      Text('问题反馈')
        .fontSize(this.bodyFont(12, 13))
        .fontColor(this.textSecondary())
        .id('btn_feedback')
        .focusable(this.tvMode)
        .border({ width: this.tvMode && this.isCar() && this.focusKey === 'feedback' ? 2 : 0, color: this.tvRingColor(), radius: 4 }) // task-240：2 vp 焦点环仅车机
        .onFocus(() => {
          if (this.tvMode) {
            this.focusKey = 'feedback';
          }
        })
        .focusBox({ strokeWidth: LengthMetrics.vp(2), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(2) })
        .onClick(() => {
          this.showFullLicense = false;
          this.aboutDlg = 4;
        })
      }
      .width('100%')
      .margin({ top: 10 })
    }
  }

  /** 问题反馈正文：步骤说明 + 可复制邮箱 + 直接导出 + 可复制邮件模板，复用现有覆盖层与 exportDiag。 */
  @Builder
  private feedbackBody() {
    Column() {
      Text('开启诊断模式 → 跑一轮测试 → 点「导出诊断报告」→ 把文件发到 ddyibb@163.com。全程不用手动填写任何内容。')
        .fontSize(this.tvMode ? 16.25 : 12.5)
        .fontColor(this.textPrimary())
        .lineHeight(this.tvMode ? 26 : 20)
        .width('100%')

      Row() {
        Text(FEEDBACK_EMAIL)
          .id('txt_mail')
          .fontSize(this.tvMode ? 16.9 : 13)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.accentDark())
          .copyOption(CopyOptions.LocalDevice)
          .layoutWeight(1)
        Button('复制邮箱')
          .id('btn_copy_mail')
          .fontSize(this.tvMode ? 16.25 : 12.5)
          .height(this.tvMode ? 44 : 34)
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
        .fontSize(this.tvMode ? 18.2 : 14)
        .fontWeight(FontWeight.Medium)
        .width('100%')
        .height(this.tvMode ? 48 : 42)
        .margin({ top: 12 })
        .enabled(this.canExportDiag())
        .opacity(this.canExportDiag() ? 1 : 0.45)
        .onClick(() => {
          this.exportDiag().catch((error: BusinessError) => {
            this.savedMessage = '保存失败：' + error.message;
          });
        })

      Text('邮件模板（长按可选中复制，或点下面的按钮）')
        .fontSize(this.tvMode ? 15.6 : 12)
        .fontColor(this.textTertiary())
        .margin({ top: 14 })
        .width('100%')

      Text(this.mailTemplate())
        .id('txt_mail_template')
        .fontSize(this.tvMode ? 16.25 : 12.5)
        .fontColor(this.textPrimary())
        .lineHeight(this.tvMode ? 26 : 20)
        .copyOption(CopyOptions.LocalDevice)
        .width('100%')
        .padding(10)
        .backgroundColor(this.darkMode ? '#1F2329' : '#F7F8FA')
        .borderRadius(8)
        .margin({ top: 6 })

      Button('复制模板')
        .id('btn_copy_template')
        .fontSize(this.tvMode ? 16.25 : 12.5)
        .height(this.tvMode ? 46 : 36)
        .margin({ top: 8 })
        .onClick(() => {
          this.copyText(this.mailTemplate(), '模板已复制');
        })

      Text('隐私：本应用不联网、不会自动上传。报告只在你点导出时写到你自选的位置，发不发、发给谁由你决定。')
        .fontSize(this.tvMode ? 15.6 : 12)
        .fontColor(this.textTertiary())
        .lineHeight(this.tvMode ? 23 : 18)
        .margin({ top: 14 })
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
          .fontSize(this.tvMode ? 20.8 : (this.isCompact() ? (this.isRoundWatch() ? 12 : 13) : 16))
          .fontWeight(FontWeight.Bold)
          .fontColor(this.textPrimary())
          .width('100%')
        Scroll(this.dlgScroller) {
          Column() {
            if (this.aboutDlg === 4) {
              this.feedbackBody()
            } else {
              Text(this.aboutDlg === 2 && !this.showFullLicense ?
                this.aboutBody().split('\n\n').slice(0, 1).join('\n\n') + '\n\n' +
                'Copyright (c) 2021 CapFrameX\n\n' +
                '本应用基于 MicroBenchX（MIT 许可）修改，许可全文见下。' : this.aboutBody())
                .fontSize(this.tvMode ? 16.25 : 12.5)
                .fontColor(this.textPrimary())
                // task-237：圆表正文区只有 74 vp，行高 20 → 18 才放得下 4 行。
                .lineHeight(this.tvMode ? 26 : (this.isRoundWatch() ? 18 : 20))
                .copyOption(CopyOptions.LocalDevice)
                .width('100%')
              if (this.aboutDlg === 2 && !this.showFullLicense) {
                Button('展开许可全文')
                  .fontSize(this.tvMode ? 16.9 : 13)
                  .height(36)
                  .margin({ top: 12 })
                  // task-227：电视遥控器可达。仅 tvMode 下可聚焦、画焦点框；非电视 focusable=false，
                  // 既不进焦点环也不画框（该按钮此前没有任何焦点样式，所以非电视画面逐像素不变）。
                  .id('btn_dlg_expand')
                  .focusable(this.tvMode)
                  .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
                  .onFocus(() => {
                    if (this.tvMode) {
                      this.focusKey = 'dlgexpand';
                    }
                  })
                  .onClick(() => {
                    this.showFullLicense = true;
                    this.tvAfterExpand();
                  })
              }
            }
          }
          .alignItems(HorizontalAlign.Start)
          .width('100%')
        }
        .align(Alignment.Top)
        .width('100%')
        // task-237：紧凑档正文区高 = 卡片高 - 固定件（内边距 + 标题 + 关闭键 + 间距），溢出交给
        // 这层 Scroll。5557 之前卡片被 min(560, 204-120)=84 vp 压死，「许可全…」就裁在这里。
        .constraintSize({ maxHeight: this.dlgBodyMaxHeight() })
        .margin({ top: this.isCompact() ? (this.isRoundWatch() ? 6 : 8) : 12 })
        .scrollBar(BarState.Auto)
        Button('关闭')
          .fontSize(this.tvMode ? 18.2 : (this.isCompact() ? 13 : 14))
          .width('100%')
          .height(this.tvMode ? 48 : (this.isCompact() ? (this.isRoundWatch() ? 30 : 32) : 42))
          .margin({ top: this.isCompact() ? (this.isRoundWatch() ? 6 : 8) : 12 })
          .id('btn_dlg_close')
          .focusable(this.tvMode)
          .defaultFocus(this.tvMode)
          .focusBox({ strokeWidth: LengthMetrics.vp(3), strokeColor: ColorMetrics.numeric(0xFFFFFFFF), margin: LengthMetrics.vp(4) })
          .onFocus(() => {
            if (this.tvMode) {
              this.focusKey = 'dlgclose';
            }
          })
          .onClick(() => {
            this.tvCloseDlg();
          })
      }
      .alignItems(HorizontalAlign.Start)
      .padding(this.isCompact() ? (this.isRoundWatch() ? 8 : 12) : 20)
      .width(this.dlgCardWidth())
      .constraintSize({ maxHeight: this.dlgCardMaxHeight() })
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
    // task-237：圆表各区块按弦宽定宽后居中排布，不再左对齐。
    .alignItems(this.isRoundWatch() ? HorizontalAlign.Center : HorizontalAlign.Start)
  }

  @Builder
  private wideBody() {
    // 左列固定、右列独立滚动：形态切换时左列按钮不会跟着矩阵一起上下跳。
    Row() {
      Scroll(this.leftScroller) {
        Column() {
          this.infoCard()
          this.actionSection()
          this.exportSection()
          this.footerSection()
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
      }
      .width(this.wideLeftWidth())
      .height('100%')
      .align(Alignment.Top)
      .scrollBar(BarState.Off)

      Scroll(this.rightScroller) {
        Column() {
          this.matrixCard()
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
      }
      .layoutWeight(1)
      .height('100%')
      // task-224：宽屏左右必须对称。原右边距 8 让右卡右缘比左卡左缘多离窗口边 8 vp
      // （电视实测左 74 / 右 82、PC 1100 vp 左 24 / 右 32）。归 0 后两侧都等于页面贴边。
      .margin({ left: 24, right: 0 })
      .align(Alignment.Top)
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .layoutWeight(1)
    .alignItems(VerticalAlign.Top)
  }

  /** task-208：双列版式的一层（alpha 供交叉淡化用）。 */
  @Builder
  private widePageLayer() {
    // 双列：页面整体不滚动，交给 wideBody 内部左右两个 Scroll。
    Row() {
      Column() {
        this.pageHeader()
        this.wideBody()
      }
      .alignItems(HorizontalAlign.Start)
      .width('100%')
      .height('100%')
      .padding({
        left: this.pagePaddingH(),
        right: this.pagePaddingH(),
        top: this.pagePaddingTop() + (this.pageInsetApplies() ? this.statusBarHeight : 0),
        bottom: this.pagePaddingBottom() + (this.pageInsetApplies() ? this.navBarHeight : 0)
      })
      .constraintSize({ maxWidth: 1180 })
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor(this.bgColor())
  }

  /** task-208：单列版式的一层（alpha 供交叉淡化用）。 */
  @Builder
  private narrowPageLayer() {
    Row() {
      Scroll(this.scroller) {
        Column() {
          this.pageHeader()
          this.narrowBody()
        }
        // task-237：圆表各区块自己按弦宽定宽并居中，内容列不再左对齐。
        .alignItems(this.isRoundWatch() ? HorizontalAlign.Center : HorizontalAlign.Start)
        .width('100%')
        .constraintSize({ minHeight: '100%' })
        .padding({
          left: this.narrowPagePadding(),
          right: this.narrowPagePadding(),
          top: this.pagePaddingTop() + (this.pageInsetApplies() ? this.statusBarHeight : 0),
          bottom: this.pagePaddingBottom() + (this.pageInsetApplies() ? this.navBarHeight : 0) + this.navIndicatorPad()
        })
      }
      // task-237：圆表滚动视口回到整块圆屏（233×233）。task-232 曾把它收成 146×146 的内接正方形，
      // 安全但把内容锁死在屏幕正中、上下大片空白；现在宽度交给各区块的弦宽（roundBandWidth），
      // 首尾两组内容由上下留白（roundTopPad / roundBottomPad）送进可见圆内。
      .width('100%')
      .height('100%')
      // 600~839 vp（展开竖屏折叠机/小平板）原来被 maxWidth 620 截住，多出来的宽度
      // 被 Row 居中平分到左右，滚动条离内容很远（用户实测 707 vp）。改为跟随视口，
      // 只保留 padding 的 16 vp 边距，滚动条贴屏幕右缘。
      .constraintSize({ maxWidth: this.isCompact() ? 620 : (this.viewWidth >= 600 ? this.viewWidth : 620) })
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor(this.bgColor())
  }

  /** task-208：导出区按钮的当前排布。@Builder 的参数是按值传递、不随状态刷新的，所以这里直接读状态。 */
  @Builder
  private exportBtnBase() {
    if (this.exportStacked()) {
      // task-202 R2：宽屏左列 < 320 vp 时两键纵向堆叠（并排会把「诊断模式 · 已关闭」截断）。
      Column() {
        this.diagModeButton(true)
        this.diagExportButton(true)
      }
      .width('100%')
    } else {
      Row({ space: 10 }) {
        this.diagModeButton(false)
        this.diagExportButton(false)
      }
      .width('100%')
    }
  }

  /** task-208：导出区按钮的上一版排布（残影层用），同样直接读状态。 */
  @Builder
  private exportBtnGhost() {
    if (this.btnGhostStacked) {
      Column() {
        this.diagModeButton(true)
        this.diagExportButton(true)
      }
      .width('100%')
    } else {
      Row({ space: 10 }) {
        this.diagModeButton(false)
        this.diagExportButton(false)
      }
      .width('100%')
    }
  }

  build() {
    Stack() {
      if (this.isWide()) {
        this.widePageLayer()
      } else {
        this.narrowPageLayer()
      }
      // task-208：旧版式残影（透明度由 startPageFade 用 animateTo 从 1 降到 0）。
      if (this.pageGhostOn) {
        // 残影的 opacity 必须挂在真实容器上：@Builder 的参数是按值传递的，参数变化不会刷新其内部 UI，
        // 直接把 alpha 传进去会看到"残影不透明地呆到动画结束"（实测如此）。
        Column() {
          if (this.pageGhostWide) {
            this.widePageLayer()
          } else {
            this.narrowPageLayer()
          }
        }
        .width('100%')
        .height('100%')
        .opacity(this.pageGhostAlpha)
        // task-211：残影层不可交互（同上）。
        .hitTestBehavior(HitTestMode.None)
      }

      if (this.aboutDlg > 0) {
        this.aboutOverlay()
      }
    }
    .width('100%')
    .height('100%')
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
    .backgroundColor(this.bgColor())
    // 视口比内容窄时只裁剪，不让超宽内容把 Scroll 撑出横向滚动条（悬浮窗收窄实测）。
    .clip(true)
    .onKeyEvent((event: KeyEvent) => {
      if (this.tvMode && event.type === KeyType.Down) {
        // task-223 D1：弹层打开时遥控器只作用于弹层，绝不操作遮罩后面的按钮（仍由 tvMode 门控）。
        if (this.aboutDlg > 0) {
          this.onTvDlgKey(event.keyCode);
          return;
        }
        this.onTvKey(event.keyCode);
      }
    })
    .onAreaChange((oldValue: Area, newValue: Area) => {
      const width: number = Number(newValue.width);
      const height: number = Number(newValue.height);
      const prevWidth: number = Number(oldValue.width);
      const prevHeight: number = Number(oldValue.height);
      // 折叠⇄展开、旋转都是「宽高同一帧一起变」。改前只把宽度压 150 ms 防抖、高度
      // 立即写，过渡帧就会拿「新高度 + 旧宽度」排版：先按旧列宽画一帧，150 ms 后再
      // 跳到新列宽，观感就是单双列抖动 + 内容瞬移。宽高同时变时宽度也立即生效；
      // 只有单参数变化（软键盘、分屏拖拽）才继续走 150 ms 防抖。
      const bothChanged: boolean = !Number.isNaN(width) && !Number.isNaN(prevWidth) &&
        Math.abs(width - prevWidth) > 8 && !Number.isNaN(height) && !Number.isNaN(prevHeight) &&
        Math.abs(height - prevHeight) > 8;
      if (!Number.isNaN(width) && width > 0) {
        this.pendingWidth = width;
        if (this.resizeTimer !== -1) {
          clearTimeout(this.resizeTimer);
          this.resizeTimer = -1;
        }
        const firstLayout: boolean = Number.isNaN(prevWidth) || prevWidth <= 0;
        if (bothChanged || firstLayout) {
          // 冷启动首帧 oldValue 宽高是 0，直接落位不播动画，否则会从 viewWidth 初值 360 慢慢撑开。
          this.commitViewport(width, height, !firstLayout);
          this.applyWindowInsets();
          console.info('[CL] shape change w=' + width + ' h=' + height);
        } else {
          this.resizeTimer = setTimeout(() => {
            this.commitViewport(this.pendingWidth, height, true);
            this.resizeTimer = -1;
            // 横竖切换后状态栏 / 手势条高度会变，只在 onPageShow 读一次会留错位。
            this.applyWindowInsets();
          }, 150);
        }
        // 折叠⇄展开 / 旋转 / 拖窗口最后都落在这里：窗口稳定后再判定一次方向（2in1 内部跳过）。
        this.scheduleOrientationRefresh();
      } else if (!Number.isNaN(height) && height > 0) {
        this.viewHeight = height;
      }
    })
  }
}
