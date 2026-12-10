import { AbilityConstant, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { BusinessError } from '@kit.BasicServicesKit';

const DOMAIN: number = 0x0000;
const TAG: string = 'CoherencyLatency';
/** 系统颜色模式（0 深色 / 1 浅色 / -1 未设置），Index.ets 通过 @StorageLink 订阅后即时重渲染。 */
const COLOR_MODE_KEY: string = 'clColorMode';

export default class EntryAbility extends UIAbility {
  /** 主窗口在 onWindowStageCreate 中保存，供配置变更时刷新系统栏配色。 */
  private mainWindow: window.Window | null = null;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(DOMAIN, TAG, '%{public}s', 'Ability onCreate');
    // 页面首帧创建前先写一份，避免启动瞬间用到错误的深浅色。
    AppStorage.setOrCreate<number>(COLOR_MODE_KEY, this.context.config.colorMode as number);
  }

  onConfigurationUpdate(newConfig: Configuration): void {
    // 前台切换系统深浅色时必须有这一跳，否则 @StorageLink 收不到通知，页面要切走再回来才刷新。
    const mode: number = newConfig.colorMode as number;
    hilog.info(DOMAIN, TAG, 'configuration update, colorMode=%{public}d', mode);
    AppStorage.setOrCreate<number>(COLOR_MODE_KEY, mode);
    this.applySystemBar(mode);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    this.mainWindow = windowStage.getMainWindowSync();
    this.setupImmersiveWindow();
    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, TAG, 'loadContent failed: %{public}s', JSON.stringify(err) ?? '');
        return;
      }
      hilog.info(DOMAIN, TAG, '%{public}s', 'content loaded');
    });
  }

  /** 沉浸式：窗口铺满整屏，状态栏/导航栏交给页面背景，不再由系统画不透明白条。 */
  private setupImmersiveWindow(): void {
    const win: window.Window | null = this.mainWindow;
    if (win === null) {
      return;
    }
    win.setWindowLayoutFullScreen(true).then(() => {
      this.applySystemBar(this.context.config.colorMode as number);
    }).catch((error: BusinessError) => {
      hilog.error(DOMAIN, TAG, 'setWindowLayoutFullScreen failed: %{public}s', error.message);
    });
  }

  /** 状态栏透明 + 前景色随明暗；导航栏同理，手势条区域直接显示页面背景。 */
  private applySystemBar(colorMode: number): void {
    const win: window.Window | null = this.mainWindow;
    if (win === null) {
      return;
    }
    const isDark: boolean = colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    const contentColor: string = isDark ? '#FFFFFF' : '#000000';
    win.setWindowSystemBarProperties({
      statusBarColor: '#00000000',
      statusBarContentColor: contentColor,
      navigationBarColor: '#00000000',
      navigationBarContentColor: contentColor
    }).catch((error: BusinessError) => {
      hilog.error(DOMAIN, TAG, 'setWindowSystemBarProperties failed: %{public}s', error.message);
    });
  }

  onWindowStageDestroy(): void {
    hilog.info(DOMAIN, TAG, '%{public}s', 'Ability onWindowStageDestroy');
  }

  onDestroy(): void {
    hilog.info(DOMAIN, TAG, '%{public}s', 'Ability onDestroy');
  }
}
