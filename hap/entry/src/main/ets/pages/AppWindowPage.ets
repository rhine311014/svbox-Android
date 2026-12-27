import { common, Want } from '@kit.AbilityKit';
import { getAppBundleName } from '../common/UserDirHelper';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import native, { DisplayStats, RuntimeStatus } from 'libentry.so';
import {
  AndroidAppItem,
  AppWindowPref,
  appWindowPrefs,
  computeAdaptiveDpi,
  computeDpiForSize,
  findPresetByKey,
  getCachedIconsDir,
  loadCachedAppList,
  ResolutionPresetItem
} from '../common/AppWindowPrefs';
import {
  CtrlVKeyTracker,
  pasteFromCtrlV,
  pasteHostClipboardToAndroid,
  pollSharedWmEvents,
  registerAppOrientationHandler,
  clearVisibleWindowCrossAppHandler,
  setVisibleWindowCrossAppHandler,
  registerSystemBarHandler,
  unregisterAppOrientationHandler,
  unregisterSystemBarHandler
} from '../common/InputBridgeHelper';
import { hostImeManager } from '../common/HostImeController';
import { supportsPcKeymap } from '../common/DeviceProfile';
import {
  applyKeymapToNative,
  KeymapProfile,
  keymapStore
} from '../common/KeymapStore';
import {
  KeymapEditorOverlay,
  KeymapHintLayer,
  MacroAutomationOverlay
} from '../components/KeymapOverlay';
import { DeviceInstance, instanceManager } from '../model/InstanceModel';
import { daemonClient, DaemonRuntimeStatus, daemonXComponentId } from '../common/DaemonClient';
import { getDeviceFormFactor, isPcDevice, isPhoneStandaloneOnlyMode } from '../common/DeviceProfile';
import { image } from '@kit.ImageKit';
import { suAccess } from '../common/SuAccess';
import { isResidentEnabled, parkWindow, unparkWindow } from '../common/ResidentAndroid';
import { backgroundKeepAlive } from '../common/BackgroundKeepAlive';
import { getAppLang, tr } from '../common/I18n';
import {
  applyMissionIconAndQuickBar,
  argbToHex,
  getAbilityWindow,
  getSlotWindow,
  isColorDark,
  mapAndroidOrientationToOhos,
  registerSlotWindow,
  snapWindowToStageAspect,
  updateDecorButtonTheme,
  WindowSnapResult
} from '../common/WindowHelper';

const TAG: string = 'SvboxAppPage';

interface WmBasicReply {
  ok?: boolean;
  displayId?: number;
  rc?: number;
  error?: string;
}

interface WmTaskBrief {
  packageName?: string;
}

interface WmTasksReply {
  ok?: boolean;
  tasks?: WmTaskBrief[];
}

@Entry({ useSharedStorage: true })
@Component
struct AppWindowPage {
  @LocalStorageProp('instanceId') instanceId: string = 'inst_0';
  @LocalStorageProp('winToken') winToken: string = '';
  @LocalStorageProp('androidPkg') androidPkg: string = '';
  @LocalStorageProp('androidComp') androidComp: string = '';
  @LocalStorageProp('androidLabel') androidLabel: string = '';
  @LocalStorageLink('displaySlot') displaySlot: number = -1;
  @LocalStorageProp('moveTaskId') moveTaskId: number = -1;
  @LocalStorageProp('relaunchSeq') @Watch('onRelaunchSeq') relaunchSeq: number = 0;
  @LocalStorageProp('sandboxTempDir') sandboxTempDir: string = '';
  @LocalStorageProp('sandboxFilesDir') sandboxFilesDir: string = '';
  @LocalStorageProp('safeTopVp') @Watch('onHostInsetsChanged') safeTopVp: number = 0;
  @LocalStorageProp('safeBottomVp') @Watch('onHostInsetsChanged') safeBottomVp: number = 0;
  @LocalStorageProp('winStatusType') @Watch('onHostInsetsChanged') winStatusType: number = 0;
  @LocalStorageProp('winPxW') @Watch('onWindowSizeChanged') winPxW: number = 860;
  @LocalStorageProp('winPxH') @Watch('onWindowSizeChanged') winPxH: number = 1380;
  @LocalStorageProp('decorRightAvoidVp') decorRightAvoidVp: number = 136;
  @LocalStorageProp('iconSetupStarted') iconSetupStarted: boolean = false;
  @StorageProp('hostImeAttachedSlot') hostImeAttachedSlot: number = -1;
  @StorageProp('appLang') appLang: string = getAppLang();

  @State private winMode: string = 'adaptive';
  @State private presetKey: string = '720x1280';
  @State private curHz: number = 120;
  @State private dispW: number = 720;
  @State private dispH: number = 1080;
  @State private stageVpW: number = 0;
  @State private stageVpH: number = 0;
  @State private barVpW: number = 430;
  @State private stageReady: boolean = false;
  @State private ready: boolean = false;
  @State private splashVisible: boolean = true;
  @State private splashOpacity: number = 1.0;
  @State private launchError: boolean = false;
  @State private bannerText: string = '';
  @State private iconUri: string = '';
  @State private topBarHex: string = '#FFFFFF';
  @State private isDarkBar: boolean = false;
  @State private statusBarVisible: boolean = true;
  @State private keymapProfile: KeymapProfile = { pkg: '', enabled: false, showHints: true, items: [] };
  @State private showKeymapEditor: boolean = false;
  @State private showMacroPanel: boolean = false;

  private hasNativeBarAttrs: boolean = false;
  private lastSentInsetTopPx: number = -1;
  private lastSentInsetBotPx: number = -1;
  private cachedSafeTopVp: number = 0;
  private cachedSafeBottomVp: number = 0;
  private lastAppliedSystemBarVis: boolean = true;
  private sysBarEnableTimer: number = -1;
  private lastAppliedOhosOri: number = -1;

  private bootPollTimer: number = -1;
  private launchPollTimer: number = -1; // Quick checks until the app is launched
  private parkedNow: boolean = false;    // The Android app has exited, the window waits in the background
  private tickCount: number = 0;
  @State private rotateMask: boolean = false;
  // Background of the Android page: the rotation cover, and what shows beside the old picture.
  @State private pageColor: ResourceColor = $r('sys.color.background_primary');
  private pageColorKnown: boolean = false;
  private pageColorBusy: boolean = false; // Stays true once sampling failed: do not try again
  private readonly surfaceController: XComponentController = new XComponentController();
  private rotateMaskTimer: number = -1;
  private adaptiveScale: number = 1.0;
  private emptyChecks: number = 0;
  private exitCheckBusy: boolean = false;
  private readonly crossAppHandler: (pkg: string, comp: string, label: string, taskId: number) => void =
    (pkg: string, comp: string, label: string, taskId: number): void => {
      this.openCrossAppInNewWindow(pkg, comp, label, taskId);
    };
  private resizeDebounceTimer: number = -1;
  private lastAdaptiveResizeKickMs: number = 0;
  private compatSnapTimer: number = -1;
  private compatSnapInFlight: boolean = false;
  private compatIgnoreSnapUntilMs: number = 0;
  private compatLastSnapW: number = 0;
  private compatLastSnapH: number = 0;
  private resizeInFlight: boolean = false;
  private pendingResizeW: number = 0;
  private pendingResizeH: number = 0;
  private lastAppliedW: number = 0;
  private lastAppliedH: number = 0;
  private displayCreated: boolean = false;
  private displayStart: number = 0; // daemonClient.startCount() when the display was created
  private iconApplied: boolean = false;
  private lastSampledArgb: number = 0;
  private curAppMeta: AndroidAppItem | undefined = undefined;
  private ctrlVTracker: CtrlVKeyTracker = new CtrlVKeyTracker();
  private svboxPath: string = '';
  private androidDir: string = '';

  private lookupAppMeta(): AndroidAppItem | undefined {
    let cached: AndroidAppItem[] | undefined = AppStorage.get<AndroidAppItem[]>('androidApps');
    if (!cached || cached.length === 0) {
      const filesDir: string = this.sandboxFilesDir.length > 0
        ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
      const primary: DeviceInstance | undefined =
        instanceManager.getById(filesDir, 'inst_0') ?? instanceManager.getAll(filesDir)[0];
      cached = loadCachedAppList(filesDir, primary ? primary.dataSubdir : 'userdata14');
    }
    if (cached) {
      for (let i: number = 0; i < cached.length; i++) {
        if (cached[i].packageName === this.androidPkg) {
          return cached[i];
        }
      }
    }
    return undefined;
  }

  private computeAdaptiveTargetSize(): number[] {
    let physW: number = 860;
    let physH: number = 1300;
    // On PC, windowSizeChange updates winPxW/winPxH synchronously before ArkUI's onAreaChange
    // delivers the new stageVpW/stageVpH. Prefer winPxW/winPxH directly on PC so maximize,
    // restore, and live drag resizes never read a stale stageVpW/stageVpH.
    if (isPcDevice() && this.winPxW > 200 && this.winPxH > 260) {
      let topBarPx: number = 0;
      if (this.needsPcFallbackTopBar()) {
        try {
          topBarPx = Math.round(this.getUIContext().vp2px(38));
        } catch (_e) {
          topBarPx = 76;
        }
      }
      physW = this.winPxW;
      physH = Math.max(260, this.winPxH - topBarPx);
    } else if (this.stageVpW > 100 && this.stageVpH > 100) {
      try {
        const uiCtx = this.getUIContext();
        physW = Math.round(uiCtx.vp2px(this.stageVpW));
        physH = Math.round(uiCtx.vp2px(this.stageVpH));
      } catch (_e) {
        physW = Math.round(this.stageVpW * 2);
        physH = Math.round(this.stageVpH * 2);
      }
    } else if (this.winPxW > 200 && this.winPxH > 260) {
      physW = this.winPxW;
      physH = this.winPxH;
    }

    // Uniform scale down only if longer side exceeds 2400px, keeping 1:1 aspect ratio.
    // Off PC the soft keyboard shrinks the stage but not the window: scale by the window,
    // otherwise everything on screen changes size whenever the keyboard opens.
    const maxSide: number = isPcDevice()
      ? Math.max(physW, physH)
      : Math.max(physW, physH, this.winPxW, this.winPxH);
    const scale: number = maxSide > 2400 ? (2400 / maxSide) : 1.0;
    let targetW: number = Math.max(320, Math.round(physW * scale));
    let targetH: number = Math.max(320, Math.round(physH * scale));
    targetW = targetW - (targetW % 2);
    targetH = targetH - (targetH % 2);
    this.adaptiveScale = scale;
    return [targetW, targetH];
  }

  // On a phone, use the phone's own density so apps get their phone layout and normal text size.
  private adaptiveDpi(w: number, h: number): number {
    if (isPhoneStandaloneOnlyMode()) {
      try {
        const density: number = this.getUIContext().vp2px(1);
        if (density > 0.5) return Math.round(160 * density * this.adaptiveScale);
      } catch (_e) {
      }
    }
    return computeAdaptiveDpi(w, h);
  }

  private loadPrefs(): void {
    this.curAppMeta = this.lookupAppMeta();
    const globalHz: number = AppStorage.get<number>('refreshRate') ?? 120;
    const pref: AppWindowPref = appWindowPrefs.getPref(
      this.sandboxFilesDir, this.androidPkg, this.curAppMeta, globalHz
    );
    // On Tablet/Mobile Fusion mode, HarmonyOS window orientation itself follows the Android app's
    // requested orientation, so always fill the host window 100% edge-to-edge ('adaptive') with
    // zero pillarbox/letterbox black bars.
    this.winMode = isPcDevice() ? pref.mode : 'adaptive';
    this.presetKey = pref.presetKey;
    this.curHz = pref.refreshRate;
    if (this.winMode === 'adaptive') {
      const sz: number[] = this.computeAdaptiveTargetSize();
      this.dispW = sz[0];
      this.dispH = sz[1];
    } else {
      const p: ResolutionPresetItem = findPresetByKey(this.presetKey);
      this.dispW = p.w;
      this.dispH = p.h;
    }
    this.refreshIconUri();
  }

  private refreshIconUri(): void {
    const filesDir: string = this.sandboxFilesDir.length > 0
      ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
    const targetInst: DeviceInstance | undefined =
      instanceManager.getById(filesDir, this.instanceId) ??
      instanceManager.getById(filesDir, 'inst_0') ??
      instanceManager.getAll(filesDir)[0];
    const fallbackIconsDir: string = getCachedIconsDir(filesDir, targetInst ? targetInst.dataSubdir : 'userdata14');
    const runtimeIconsDir: string = native.daemonGetIconsDir(this.instanceId);
    const iconsDir: string = runtimeIconsDir.length > 0 ? runtimeIconsDir : fallbackIconsDir;
    if (iconsDir.length > 0 && this.androidPkg.length > 0) {
      this.iconUri = `file://${iconsDir}/${this.androidPkg}.png`;
      if (!this.iconApplied && !this.iconSetupStarted) {
        const win: window.Window | undefined = getSlotWindow(this.displaySlot);
        const ctx: common.UIAbilityContext | undefined =
          this.getUIContext().getHostContext() as common.UIAbilityContext;
        if (win && ctx) {
          this.iconApplied = true;
          const label: string = this.androidLabel.length > 0 ? this.androidLabel : this.androidPkg;
          applyMissionIconAndQuickBar(ctx, win, this.androidPkg, label, `${iconsDir}/${this.androidPkg}.png`);
        }
      }
    }
  }

  private persistPref(): void {
    appWindowPrefs.savePref(this.sandboxFilesDir, this.androidPkg, {
      mode: this.winMode,
      presetKey: this.presetKey,
      refreshRate: this.curHz,
      winW: this.winPxW > 200 ? this.winPxW : 860,
      winH: this.winPxH > 200 ? this.winPxH : 1380,
    });
  }

  private bindSlotHelpers(): void {
    if (this.displaySlot < 1) return;
    try {
      const win: window.Window | undefined = getSlotWindow(this.displaySlot) ?? getAbilityWindow(this.winToken);
      if (win) {
        registerSlotWindow(this.displaySlot, win);
        hostImeManager.registerWindow(this.displaySlot, win, this.needsPcFallbackTopBar() ? 38 : 0, this.instanceId);
      }
      native.setCtrlVHandler(this.displaySlot, (slot: number): void => {
        pasteFromCtrlV(slot, this.instanceId);
      });
      native.daemonSetRefreshRate(this.instanceId, this.displaySlot, this.curHz);
      registerSystemBarHandler(this.displaySlot, (
        lightStatusBar: boolean,
        statusBarVisible: boolean,
        lightNavBar: boolean,
        _navBarVisible: boolean
      ): void => {
        this.applyNativeSystemBarAttrs(lightStatusBar, statusBarVisible, lightNavBar);
      });
      registerAppOrientationHandler(this.displaySlot, (androidOri: number): void => {
        this.applyAppRequestedOrientation(androidOri);
      });
      if (supportsPcKeymap()) {
        const kmDir: string = this.sandboxFilesDir.length > 0
          ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
        this.keymapProfile = keymapStore.getProfile(kmDir, this.androidPkg);
        applyKeymapToNative(this.displaySlot, this.keymapProfile);
      }
    } catch (_e) {
    }
  }

  private needsPcFallbackTopBar(): boolean {
    if (!isPcDevice()) return false;
    if (this.statusBarVisible) return false;
    // In true OS fullscreen on PC, system decor buttons auto-hide so canvas can fill 100%
    if (this.winStatusType === window.WindowStatusType.FULL_SCREEN) return false;
    return true;
  }

  private applyAppRequestedOrientation(androidOri: number): void {
    if (isPcDevice()) return;
    // In Tablet Split-Screen or Floating Window, let HarmonyOS own window geometry freely
    if (this.winStatusType === window.WindowStatusType.FLOATING ||
        this.winStatusType === window.WindowStatusType.SPLIT_SCREEN) {
      return;
    }
    const targetOri: window.Orientation = mapAndroidOrientationToOhos(androidOri);
    if (targetOri === this.lastAppliedOhosOri) return;
    const win: window.Window | undefined = getSlotWindow(this.displaySlot) ?? getAbilityWindow(this.winToken);
    if (!win) return;
    this.lastAppliedOhosOri = targetOri;
    try {
      hilog.info(0x0000, TAG, 'Sync tablet orientation slot=%{public}d androidOri=%{public}d -> ohosOri=%{public}d',
        this.displaySlot, androidOri, targetOri);
      win.setPreferredOrientation(targetOri).catch(() => {});
    } catch (_e) {
    }
  }

  private applyNativeSystemBarAttrs(lightStatusBar: boolean, statusBarVisible: boolean, lightNavBar: boolean): void {
    this.hasNativeBarAttrs = true;
    const prevFallback: boolean = this.needsPcFallbackTopBar();
    const darkBg: boolean = !lightStatusBar;
    this.isDarkBar = darkBg;
    this.statusBarVisible = statusBarVisible;
    const nextFallback: boolean = this.needsPcFallbackTopBar();
    if (prevFallback !== nextFallback) {
      hostImeManager.updateTopBarVp(this.displaySlot, nextFallback ? 38 : 0, this.instanceId);
      if (this.winMode === 'adaptive') {
        // Keep SvboxStatusInsets window alive (do NOT send SET_INSETS 0 0!) so Android continues
        // reporting the app's true statusBars visibility without oscillating.
        this.scheduleAdaptiveResize();
      }
    }
    const win: window.Window | undefined = getSlotWindow(this.displaySlot);
    if (!win) return;
    updateDecorButtonTheme(win, darkBg);
    if (!isPcDevice()) {
      try {
        win.setWindowSystemBarProperties({
          statusBarColor: '#00000000',
          navigationBarColor: '#00000000',
          statusBarContentColor: lightStatusBar ? '#000000' : '#FFFFFF',
          navigationBarContentColor: lightNavBar ? '#000000' : '#FFFFFF',
        }).catch(() => {});
      } catch (_e) {
      }
      // Debounce system bar show/hide and skip redundant toggles so transient splash/activity
      // transitions never flicker HarmonyOS's status bar or 3-dot window handle.
      if (statusBarVisible !== this.lastAppliedSystemBarVis) {
        if (this.sysBarEnableTimer !== -1) {
          clearTimeout(this.sysBarEnableTimer);
          this.sysBarEnableTimer = -1;
        }
        const wantVis: boolean = statusBarVisible;
        this.sysBarEnableTimer = setTimeout(() => {
          this.sysBarEnableTimer = -1;
          if (wantVis === this.lastAppliedSystemBarVis) return;
          const w: window.Window | undefined = getSlotWindow(this.displaySlot) ?? getAbilityWindow(this.winToken);
          if (!w) return;
          this.lastAppliedSystemBarVis = wantVis;
          try {
            w.setWindowSystemBarEnable(wantVis ? ['status', 'navigation'] : []).catch(() => {});
          } catch (_e) {
          }
        }, 180);
      }
    }
  }

  private computeScaledGuestInsets(): number[] {
    let rawTopPx: number = 0;
    let rawBotPx: number = 0;
    let physH: number = this.winPxH > 200 ? this.winPxH : 1280;
    if (this.safeTopVp > 0) this.cachedSafeTopVp = this.safeTopVp;
    if (this.safeBottomVp > 0) this.cachedSafeBottomVp = this.safeBottomVp;
    try {
      const uiCtx = this.getUIContext();
      const surfVpH: number = this.winMode === 'adaptive' ? this.stageVpH : this.computeFitHeight();
      if (surfVpH > 100) {
        physH = Math.round(uiCtx.vp2px(surfVpH));
      }
      if (isPcDevice()) {
        // Always keep 38vp statusBar inset provider active on PC; when an app hides statusBars(),
        // Android itself collapses the inset to 0px while still reporting statusBarVisible=false.
        rawTopPx = Math.round(uiCtx.vp2px(38));
        rawBotPx = 0;
      } else {
        // Keep the last non-zero host safeTopVp alive on Tablet/Mobile even when HarmonyOS hides
        // its own status bar via setWindowSystemBarEnable([]); otherwise SET_INSETS 0 0 destroys
        // SvboxStatusInsets and causes Android to report statusBarVisible=true again (600ms flicker loop).
        const effTopVp: number = this.safeTopVp > 0 ? this.safeTopVp : this.cachedSafeTopVp;
        const effBotVp: number = this.safeBottomVp > 0 ? this.safeBottomVp : this.cachedSafeBottomVp;
        // A phone on its side has no status bar, so reserve no room for one. One pixel, not zero:
        // zero removes the window that tells us whether the app hides its status bar.
        const noHostBar: boolean = this.safeTopVp <= 0 && this.winPxW > this.winPxH &&
          getDeviceFormFactor() === 'phone';
        rawTopPx = noHostBar ? 1 : Math.round(uiCtx.vp2px(effTopVp));
        // The open keyboard already covers the host's bottom indicator area.
        // While the screen turns, window and stage briefly disagree; that is not a keyboard.
        const keyboardOpen: boolean = Math.abs(uiCtx.vp2px(this.stageVpW) - this.winPxW) < 8 &&
          this.winPxH - physH > 200;
        rawBotPx = keyboardOpen ? 0 : Math.round(uiCtx.vp2px(effBotVp));
      }
    } catch (_e) {
      const effTopVp: number = this.safeTopVp > 0 ? this.safeTopVp : this.cachedSafeTopVp;
      const effBotVp: number = this.safeBottomVp > 0 ? this.safeBottomVp : this.cachedSafeBottomVp;
      rawTopPx = isPcDevice() ? 72 : Math.round(effTopVp * 2);
      rawBotPx = isPcDevice() ? 0 : Math.round(effBotVp * 2);
    }
    const scaleY: number = (this.dispH > 0 && physH > 0) ? (this.dispH / physH) : 1.0;
    const topPx: number = Math.max(rawTopPx > 0 ? 1 : 0, Math.round(rawTopPx * scaleY));
    const botPx: number = Math.max(0, Math.round(rawBotPx * scaleY));
    return [topPx, botPx];
  }

  private syncHostInsetsToAndroid(force: boolean = false): void {
    if (!this.displayCreated || this.displaySlot < 1) return;
    const pair: number[] = this.computeScaledGuestInsets();
    const topPx: number = pair[0];
    const botPx: number = pair[1];
    if (!force && topPx === this.lastSentInsetTopPx && botPx === this.lastSentInsetBotPx) {
      return;
    }
    this.lastSentInsetTopPx = topPx;
    this.lastSentInsetBotPx = botPx;
    native.daemonWmRpcAsync(this.instanceId, `SET_INSETS ${this.displaySlot} ${topPx} ${botPx}`)
      .catch(() => {});
  }

  private onHostInsetsChanged(): void {
    this.syncHostInsetsToAndroid(false);
    if (this.winMode === 'adaptive') {
      this.scheduleAdaptiveResize();
    }
  }

  private pageVisible: boolean = false;

  aboutToAppear(): void {
    this.loadPrefs();
    this.bindSlotHelpers();

    // Direct cold-launch from HarmonyOS desktop shortcut:
    // silently start the Fusion daemon while showing a clean native-style app splash screen.
    this.startAndroidIfNeeded();
    this.bootPollTimer = setInterval(() => {
      this.tickStatus();
    }, 350);
    this.startLaunchPoll();
    this.tickStatus();
  }

  private startLaunchPoll(): void {
    if (this.launchPollTimer !== -1) return;
    this.launchPollTimer = setInterval(() => {
      if (this.displayCreated || this.launchError) {
        this.stopLaunchPoll();
      } else {
        this.tickStatus();
      }
    }, 80);
  }

  private stopLaunchPoll(): void {
    if (this.launchPollTimer !== -1) {
      clearInterval(this.launchPollTimer);
      this.launchPollTimer = -1;
    }
  }

  private startAndroidIfNeeded(): void {
    if (!daemonClient.isRunning(this.instanceId)) {
      this.bannerText = '';
      const tempDir: string = this.sandboxTempDir.length > 0
        ? this.sandboxTempDir
        : '/data/storage/el2/base/haps/entry/temp';
      const filesDir: string = this.sandboxFilesDir.length > 0
        ? this.sandboxFilesDir
        : '/data/storage/el2/base/haps/entry/files';
      const targetInst: DeviceInstance | undefined =
        instanceManager.getById(filesDir, this.instanceId) ??
        instanceManager.getById(filesDir, 'inst_0') ??
        instanceManager.getAll(filesDir)[0];
      if (targetInst) {
        daemonClient.startForInstance(targetInst, tempDir, this.svboxPath, this.androidDir, 'full')
          .then(() => {
            if (this.displaySlot < 1 && this.androidPkg.length > 0 && daemonClient.isRunning(this.instanceId)) {
              this.displaySlot = native.daemonAllocDisplaySlot(this.instanceId, this.androidPkg);
              this.bindSlotHelpers();
            }
          })
          .catch((e: Error) => {
            hilog.error(0x0000, TAG, 'startForInstance failed: %{public}s', String(e));
            this.launchError = true;
            this.bannerText = tr('启动融合模式失败，请重试', 'Failed to start Fusion Mode, please retry', this.appLang);
          });
      }
    } else if (this.displaySlot < 1 && this.androidPkg.length > 0) {
      this.displaySlot = native.daemonAllocDisplaySlot(this.instanceId, this.androidPkg);
      this.bindSlotHelpers();
    }
  }

  onPageShow(): void {
    this.pageVisible = true;
    if (this.parkedNow) this.reopenParked();
    setVisibleWindowCrossAppHandler(this.crossAppHandler);
  }

  onPageHide(): void {
    this.pageVisible = false;
    clearVisibleWindowCrossAppHandler(this.crossAppHandler);
  }

  // The HarmonyOS back gesture belongs to the Android app; without a running app it closes the window.
  onBackPress(): boolean {
    if (!this.ready || this.launchError || this.displaySlot < 1) return false;
    native.daemonWmRpcAsync(this.instanceId, `SEND_KEY ${this.displaySlot} 4`).catch(() => {});
    return true;
  }

  // Close the window once Android has no app left in it. Splash and login flows may swap tasks,
  // so two checks in a row must find it empty.
  private async closeIfAppExited(): Promise<void> {
    if (this.exitCheckBusy) return;
    this.exitCheckBusy = true;
    try {
      const raw: string = await native.daemonWmRpcAsync(this.instanceId, `GET_TASKS ${this.displaySlot}`);
      const rep: WmTasksReply = JSON.parse(raw) as WmTasksReply;
      const empty: boolean = rep.ok === true && rep.tasks !== undefined &&
        !rep.tasks.some((t: WmTaskBrief): boolean => (t.packageName ?? '').length > 0);
      this.emptyChecks = empty ? this.emptyChecks + 1 : 0;
      if (this.emptyChecks >= 2) {
        const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
        this.emptyChecks = 0;
        if (this.pageVisible && isResidentEnabled(this.sandboxFilesDir) && parkWindow(this.winToken)) {
          hilog.info(0x0000, TAG, 'Android app exited, window waits in background slot=%{public}d', this.displaySlot);
          this.parkedNow = true;
          this.splashOpacity = 1.0;
          this.splashVisible = true;
          ctx.moveAbilityToBackground().catch((e: Error) => {
            hilog.warn(0x0000, TAG, 'moveAbilityToBackground failed: %{public}s', String(e));
            ctx.terminateSelf().catch(() => {});
          });
          return;
        }
        hilog.info(0x0000, TAG, 'Android app exited, closing window slot=%{public}d', this.displaySlot);
        ctx.terminateSelf().catch(() => {});
      }
    } catch (_e) {
      this.emptyChecks = 0;
    } finally {
      this.exitCheckBusy = false;
    }
  }

  // Opened again from its icon or from the recent tasks: same window and display, only the app starts.
  private async reopenParked(): Promise<void> {
    this.parkedNow = false;
    unparkWindow(this.winToken);
    if (!daemonClient.isRunning(this.instanceId) || this.displayStart !== daemonClient.startCount()) {
      this.restartAfterAndroidStopped();
      return;
    }
    this.ready = false;
    if (await this.launchOrMoveIntoDisplay()) {
      await this.revealApp();
    }
  }

  // Android was stopped or killed while this window was kept: begin again as on a first launch.
  private restartAfterAndroidStopped(): void {
    hilog.warn(0x0000, TAG, 'Android is gone, restarting it for %{public}s', this.androidPkg);
    this.parkedNow = false;
    unparkWindow(this.winToken);
    this.ready = false;
    this.displayCreated = false;
    this.displaySlot = -1;
    this.moveTaskId = -1;
    this.lastSentInsetTopPx = -1;
    this.lastSentInsetBotPx = -1;
    this.splashOpacity = 1.0;
    this.splashVisible = true;
    this.startAndroidIfNeeded();
    this.startLaunchPoll();
  }

  aboutToDisappear(): void {
    this.stopLaunchPoll();
    if (this.rotateMaskTimer !== -1) {
      clearTimeout(this.rotateMaskTimer);
      this.rotateMaskTimer = -1;
    }
    clearVisibleWindowCrossAppHandler(this.crossAppHandler);
    if (this.bootPollTimer !== -1) {
      clearInterval(this.bootPollTimer);
      this.bootPollTimer = -1;
    }
    if (this.resizeDebounceTimer !== -1) {
      clearTimeout(this.resizeDebounceTimer);
      this.resizeDebounceTimer = -1;
    }
    if (this.compatSnapTimer !== -1) {
      clearTimeout(this.compatSnapTimer);
      this.compatSnapTimer = -1;
    }
    if (this.sysBarEnableTimer !== -1) {
      clearTimeout(this.sysBarEnableTimer);
      this.sysBarEnableTimer = -1;
    }
    try {
      this.ctrlVTracker.reset();
      if (this.displaySlot >= 1) {
        unregisterSystemBarHandler(this.displaySlot);
        unregisterAppOrientationHandler(this.displaySlot);
        native.clearCtrlVHandler(this.displaySlot);
        native.daemonSetKeymap(this.instanceId, this.displaySlot, false, '');
      }
    } catch (_e) {
    }
  }

  private applySampledTopColor(argb: number): void {
    if (argb === 0 || argb === this.lastSampledArgb) return;
    this.lastSampledArgb = argb;
    const hex: string = argbToHex(argb);
    const dark: boolean = isColorDark(argb);
    this.topBarHex = hex;
    if (!this.hasNativeBarAttrs && dark !== this.isDarkBar) {
      this.isDarkBar = dark;
      updateDecorButtonTheme(getSlotWindow(this.displaySlot), dark);
    }
  }

  private openCrossAppInNewWindow(pkg: string, comp: string, label: string, moveTaskId: number): void {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'AppWindowAbility',
        parameters: {
          'instanceId': this.instanceId,
          'androidPkg': pkg,
          'androidComp': comp,
          'androidLabel': label.length > 0 ? label : pkg,
          'moveTaskId': String(moveTaskId),
        },
      };
      ctx.startAbility(want).catch((err: Error) => {
        hilog.warn(0x0000, TAG, 'openCrossAppInNewWindow(%{public}s) failed: %{public}s', pkg, String(err));
      });
    } catch (_e) {
    }
  }

  private tickStatus(): void {
    this.tickCount++;
    if (!isPcDevice() && this.pageVisible && this.ready && !this.parkedNow && !this.launchError && this.tickCount % 2 === 0) {
      this.closeIfAppExited();
    }
    // Kept current ahead of a turn: a color set during the turn is faded in by the system's animation.
    if (!isPcDevice() && this.pageVisible && this.ready && !this.rotateMask && this.tickCount % 8 === 0) {
      this.samplePageColor();
    }
    try {
      const st: DaemonRuntimeStatus = daemonClient.getStatus(this.instanceId, false);
      if ((!st.running || this.displayStart !== daemonClient.startCount()) && this.displayCreated && this.pageVisible && !isPcDevice() &&
        isResidentEnabled(this.sandboxFilesDir)) {
        this.restartAfterAndroidStopped();
        return;
      }
      if (this.pageVisible) {
        suAccess.onStatus(this.instanceId, st.suPending, this.getUIContext());
        if (st.running) {
          backgroundKeepAlive.syncKeepAlive(this.getUIContext().getHostContext() as common.UIAbilityContext, 1);
        }
      }
      if (st.running && this.displaySlot < 1 && this.androidPkg.length > 0) {
        this.displaySlot = native.daemonAllocDisplaySlot(this.instanceId, this.androidPkg);
        this.bindSlotHelpers();
      }
      if (!this.displayCreated) {
        if (st.wmAgentReady && this.displaySlot >= 1 && (this.stageReady || this.winMode !== 'adaptive')) {
          if (this.winMode === 'adaptive') {
            const sz: number[] = this.computeAdaptiveTargetSize();
            this.dispW = sz[0];
            this.dispH = sz[1];
          }
          this.refreshIconUri();
          this.createAndLaunchDisplay();
        } else {
          this.bannerText = '';
        }
        return;
      }
      if (this.displaySlot >= 1) {
        try {
          const dStats: DisplayStats = native.getDisplayStats(this.displaySlot);
          if (dStats && dStats.topBarColor !== 0) {
            this.applySampledTopColor(dStats.topBarColor);
          }
        } catch (_ds) {
        }
      }
      pollSharedWmEvents(this.instanceId, (pkg: string, comp: string, label: string, taskId: number): void => {
        this.openCrossAppInNewWindow(pkg, comp, label, taskId);
      });
    } catch (_e) {
    }
  }

  private measureCompatChromePx(): number {
    // True edge-to-edge layout: XComponent fills 100% of the window with 0px chrome above it.
    return 0;
  }

  private applyWindowAspectPolicy(needUpdateRect: boolean): void {
    if (!isPcDevice()) return;
    const win: window.Window | undefined = getSlotWindow(this.displaySlot);
    if (!win) return;
    if (this.winMode === 'adaptive') {
      try {
        win.resetAspectRatio().catch(() => {});
      } catch (_e) {
      }
    } else {
      this.compatIgnoreSnapUntilMs = Date.now() + 280;
      snapWindowToStageAspect(
        win,
        this.dispW,
        this.dispH,
        0,
        0,
        needUpdateRect ? (this.dispW > this.dispH ? 1280 : 720) : undefined
      ).then((res: WindowSnapResult) => {
        if (res.width > 0 && res.height > 0) {
          this.compatLastSnapW = res.width;
          this.compatLastSnapH = res.height;
        }
      }).catch(() => {});
    }
  }

  private modePillLabel(): string {
    if (this.winMode === 'adaptive') return tr('支持·自由', 'Auto Fit', this.appLang);
    if (this.winMode === 'fixed_landscape') return tr('兼容·横屏', 'Compat · Land', this.appLang);
    return tr('兼容·竖屏', 'Compat · Port', this.appLang);
  }

  private async switchWindowMode(nextMode: string): Promise<void> {
    if (this.winMode === nextMode) return;
    const win: window.Window | undefined = getSlotWindow(this.displaySlot);
    this.winMode = nextMode;
    if (nextMode === 'adaptive') {
      this.applyWindowAspectPolicy(false);
      const sz: number[] = this.computeAdaptiveTargetSize();
      this.dispW = sz[0];
      this.dispH = sz[1];
      this.persistPref();
      if (this.ready && this.displaySlot >= 1) {
        this.queueAdaptiveResize(sz[0], sz[1]);
      }
      return;
    }

    const isLand: boolean = nextMode === 'fixed_landscape';
    const preset: ResolutionPresetItem = findPresetByKey(isLand ? '1280x720' : '720x1280');
    this.presetKey = preset.key;
    this.dispW = preset.w;
    this.dispH = preset.h;
    this.lastAppliedW = preset.w;
    this.lastAppliedH = preset.h;
    this.pendingResizeW = 0;
    this.pendingResizeH = 0;
    if (win && isPcDevice()) {
      this.compatIgnoreSnapUntilMs = Date.now() + 320;
      const res: WindowSnapResult = await snapWindowToStageAspect(
        win,
        preset.w,
        preset.h,
        0,
        0,
        isLand ? 1280 : 720
      );
      if (res.width > 0 && res.height > 0) {
        this.compatLastSnapW = res.width;
        this.compatLastSnapH = res.height;
      }
    }
    this.persistPref();
    if (this.ready && this.displaySlot >= 1) {
      const dpi: number = computeDpiForSize(preset.w, preset.h);
      try {
        await native.daemonWmRpcAsync(this.instanceId, `RESIZE_DISPLAY ${this.displaySlot} ${preset.w} ${preset.h} ${dpi}`);
        this.syncHostInsetsToAndroid(true);
      } catch (_e) {
      }
    }
  }

  private async handleToggleHostIme(): Promise<void> {
    if (!this.ready) return;
    await hostImeManager.toggleManualAttach(this.displaySlot, this.instanceId);
  }

  private async handlePasteClipboard(): Promise<void> {
    if (!this.ready) return;
    await pasteHostClipboardToAndroid(this.displaySlot, this.instanceId);
  }

  private availBarVp(): number {
    return Math.max(0, this.barVpW - Math.max(152, this.decorRightAvoidVp) - 18);
  }

  private showModePillInBar(): boolean {
    return this.availBarVp() >= 250;
  }

  private showImeInBar(): boolean {
    return this.availBarVp() >= 290;
  }

  private showKeymapInBar(): boolean {
    return supportsPcKeymap() && this.availBarVp() >= 330;
  }

  private showMacroInBar(): boolean {
    return supportsPcKeymap() && this.availBarVp() >= 366;
  }

  @Builder
  private modeMenuBuilder() {
    Menu() {
      MenuItem({
        content: this.winMode === 'adaptive'
          ? tr('✓ 支持模式（自由调整尺寸）', '✓ Adaptive (Free Resize)', this.appLang)
          : tr('支持模式（自由调整尺寸）', 'Adaptive (Free Resize)', this.appLang)
      })
        .onClick(() => { this.switchWindowMode('adaptive'); })
      MenuItem({
        content: this.winMode === 'fixed_portrait'
          ? tr('✓ 兼容模式 · 竖屏（等比缩放）', '✓ Compat · Portrait (Aspect Lock)', this.appLang)
          : tr('兼容模式 · 竖屏（等比缩放）', 'Compat · Portrait (Aspect Lock)', this.appLang)
      })
        .onClick(() => { this.switchWindowMode('fixed_portrait'); })
      MenuItem({
        content: this.winMode === 'fixed_landscape'
          ? tr('✓ 兼容模式 · 横屏（等比缩放）', '✓ Compat · Landscape (Aspect Lock)', this.appLang)
          : tr('兼容模式 · 横屏（等比缩放）', 'Compat · Landscape (Aspect Lock)', this.appLang)
      })
        .onClick(() => { this.switchWindowMode('fixed_landscape'); })
      MenuItem({
        content: this.hostImeAttachedSlot === this.displaySlot
          ? tr('关闭鸿蒙共享输入法', 'Disable Shared Input Method', this.appLang)
          : tr('手动唤起鸿蒙共享输入法', 'Enable Shared Input Method', this.appLang)
      })
        .enabled(this.ready)
        .onClick(() => { this.handleToggleHostIme(); })
      MenuItem({ content: tr('切换横竖屏', 'Toggle Orientation', this.appLang) })
        .onClick(() => { this.toggleOrientation(); })
      MenuItem({ content: tr('粘贴剪贴板到应用', 'Paste Clipboard to App', this.appLang) })
        .enabled(this.ready)
        .onClick(() => { this.handlePasteClipboard(); })
      if (supportsPcKeymap()) {
        MenuItem({
          content: this.showKeymapEditor
            ? tr('关闭键鼠映射编辑', 'Close Keymap Editor', this.appLang)
            : tr('键鼠映射布局...', 'Keymap Layout...', this.appLang)
        })
          .onClick(() => {
            this.showMacroPanel = false;
            this.showKeymapEditor = !this.showKeymapEditor;
          })
        MenuItem({
          content: this.showMacroPanel
            ? tr('关闭自动化宏面板', 'Close Macro Panel', this.appLang)
            : tr('自动化脚本 / 宏录制...', 'Automation / Macro...', this.appLang)
        })
          .onClick(() => {
            this.showKeymapEditor = false;
            this.showMacroPanel = !this.showMacroPanel;
          })
      }
    }
  }

  private async launchOrMoveIntoDisplay(): Promise<boolean> {
    const appTitle: string = this.androidLabel.length > 0 ? this.androidLabel : this.androidPkg;
    if (this.moveTaskId > 0) {
      this.bannerText = tr(
        `正在将「${appTitle}」移至独立窗口...`,
        `Moving "${appTitle}" to window...`,
        this.appLang
      );
      const mvJson: string = await native.daemonWmRpcAsync(
        this.instanceId,
        `MOVE_TASK ${this.moveTaskId} ${this.displaySlot} ${this.androidPkg}`
      );
      const mvRep: WmBasicReply = JSON.parse(mvJson) as WmBasicReply;
      if (mvRep.ok) {
        return true;
      }
      hilog.warn(0x0000, TAG, 'MOVE_TASK failed (%{public}s), falling back to LAUNCH_APP for %{public}s',
        mvRep.error ?? 'unknown', this.androidPkg);
    }
    this.bannerText = tr(
      `正在打开「${appTitle}」...`,
      `Opening "${appTitle}"...`,
      this.appLang
    );
    const compArg: string = this.androidComp.length > 0 ? ` ${this.androidComp}` : '';
    const launchJson: string = await native.daemonWmRpcAsync(
      this.instanceId,
      `LAUNCH_APP ${this.displaySlot} ${this.androidPkg}${compArg}`
    );
    const lRep: WmBasicReply = JSON.parse(launchJson) as WmBasicReply;
    if (!lRep.ok) {
      this.launchError = true;
      this.bannerText = tr(
        `无法启动「${appTitle}」，应用可能未安装或已退出`,
        `Unable to launch "${appTitle}". The app may not be installed or has exited`,
        this.appLang
      );
      hilog.error(0x0000, TAG, 'LAUNCH_APP failed pkg=%{public}s reply=%{public}s', this.androidPkg, launchJson);
      return false;
    }
    return true;
  }

  private async revealApp(): Promise<void> {
    // Wait for real non-black app frames (post-LAUNCH_APP) before fading out the splash screen
    try {
      await native.daemonWmRpcAsync(this.instanceId, `WAIT_FRAME ${this.displaySlot} 2200`);
    } catch (_wf) {
    }
    this.ready = true;
    this.launchError = false;
    this.bannerText = '';
    try {
      this.getUIContext().animateTo({
        duration: 160,
        curve: Curve.EaseOut,
        onFinish: () => {
          if (this.ready && !this.launchError) {
            this.splashVisible = false;
          }
        }
      }, () => {
        this.splashOpacity = 0.0;
      });
    } catch (_an) {
      this.splashOpacity = 0.0;
      this.splashVisible = false;
    }
  }

  private async createAndLaunchDisplay(): Promise<void> {
    if (this.displayCreated || this.displaySlot < 1) return;
    this.displayCreated = true;
    this.displayStart = daemonClient.startCount();
    this.launchError = false;
    const dpi: number = this.winMode === 'adaptive'
      ? this.adaptiveDpi(this.dispW, this.dispH)
      : computeDpiForSize(this.dispW, this.dispH);
    const appTitle: string = this.androidLabel.length > 0 ? this.androidLabel : this.androidPkg;
    this.bannerText = tr(`正在打开「${appTitle}」...`, `Opening "${appTitle}"...`, this.appLang);
    try {
      const createJson: string = await native.daemonWmRpcAsync(
        this.instanceId,
        `CREATE_DISPLAY ${this.displaySlot} ${this.dispW} ${this.dispH} ${dpi} ${this.curHz} ${this.androidPkg}`
      );
      const rep: WmBasicReply = JSON.parse(createJson) as WmBasicReply;
      if (!rep.ok) {
        this.displayCreated = false;
        this.launchError = true;
        this.bannerText = tr('窗口创建失败，请重试', 'Failed to create display, please retry', this.appLang);
        hilog.error(0x0000, TAG, 'CREATE_DISPLAY failed: %{public}s', rep.error ?? 'unknown');
        return;
      }

      // Inject HarmonyOS AvoidArea / immersive PC titlebar height as real Android WindowInsets
      // so Android apps extend their own background seamlessly edge-to-edge while dodging host controls.
      this.syncHostInsetsToAndroid(true);

      const launched: boolean = await this.launchOrMoveIntoDisplay();
      this.lastAppliedW = this.dispW;
      this.lastAppliedH = this.dispH;
      this.applyWindowAspectPolicy(false);
      native.daemonSetRefreshRate(this.instanceId, this.displaySlot, this.curHz);
      native.daemonSetDisplayVisible(this.instanceId, this.displaySlot, true);
      if (!launched) {
        return;
      }
      await this.revealApp();
      // If the host window was resized/maximized while CREATE_DISPLAY/WAIT_FRAME was in flight,
      // apply the latest adaptive target size immediately instead of leaving the initial size stuck.
      if (this.winMode === 'adaptive') {
        const latestSz: number[] = this.computeAdaptiveTargetSize();
        if (Math.abs(latestSz[0] - this.lastAppliedW) >= 4 || Math.abs(latestSz[1] - this.lastAppliedH) >= 4) {
          this.queueAdaptiveResize(latestSz[0], latestSz[1]);
        }
      }
    } catch (err) {
      this.displayCreated = false;
      this.launchError = true;
      this.bannerText = tr('应用启动异常，请重试', 'App launch error, please retry', this.appLang);
      hilog.error(0x0000, TAG, 'createAndLaunchDisplay failed: %{public}s', String(err));
    }
  }

  private async retryLaunch(): Promise<void> {
    if (this.displaySlot < 1) return;
    this.launchError = false;
    if (!this.displayCreated) {
      await this.createAndLaunchDisplay();
      return;
    }
    try {
      const launched: boolean = await this.launchOrMoveIntoDisplay();
      if (launched) {
        await this.revealApp();
      }
    } catch (err) {
      hilog.error(0x0000, TAG, 'retryLaunch failed: %{public}s', String(err));
      this.launchError = true;
      this.bannerText = tr('应用启动异常，请重试', 'App launch error, please retry', this.appLang);
    }
  }

  private onRelaunchSeq(): void {
    if (this.parkedNow || !this.ready || this.displayStart !== daemonClient.startCount() || this.displaySlot < 1) return;
    if (this.moveTaskId > 0) {
      native.daemonWmRpcAsync(this.instanceId, `MOVE_TASK ${this.moveTaskId} ${this.displaySlot} ${this.androidPkg}`)
        .then((raw: string) => {
          try {
            const rep: WmBasicReply = JSON.parse(raw) as WmBasicReply;
            if (!rep.ok) {
              native.daemonWmRpcAsync(this.instanceId, `FOCUS_DISPLAY ${this.displaySlot}`).catch(() => {});
            }
          } catch (_e) {
          }
        })
        .catch(() => {});
    } else {
      // Use LAUNCH_APP instead of bare FOCUS_DISPLAY: if the app's task is still alive on
      // displaySlot, SvboxWmAgent reuses & focuses it immediately; if the app exited/crashed
      // while the HarmonyOS window stayed open, LAUNCH_APP cleanly revives it.
      const compArg: string = this.androidComp.length > 0 ? ` ${this.androidComp}` : '';
      native.daemonWmRpcAsync(this.instanceId, `LAUNCH_APP ${this.displaySlot} ${this.androidPkg}${compArg}`)
        .catch(() => {
          native.daemonWmRpcAsync(this.instanceId, `FOCUS_DISPLAY ${this.displaySlot}`).catch(() => {});
        });
    }
  }

  // HarmonyOS turns the window at once, Android redraws a little later. Until then the old picture
  // would be stretched to the new shape, so cover it with a plain color.
  private maskIfRotating(w: number, h: number): void {
    if (isPcDevice() || !this.ready || this.launchError || this.winMode !== 'adaptive') return;
    if (w === h || (w > h) === (this.dispW > this.dispH)) return;
    if (!this.rotateMask) {
      if (!this.pageColorKnown) this.pageColor = this.isDarkBar ? '#000000' : '#FFFFFF';
      hilog.info(0x0000, TAG, 'rotate cover on slot=%{public}d color=%{public}s', this.displaySlot, String(this.pageColor));
    }
    this.rotateMask = true;
    if (this.rotateMaskTimer !== -1) clearTimeout(this.rotateMaskTimer);
    this.rotateMaskTimer = setTimeout(() => {
      this.rotateMaskTimer = -1;
      this.rotateMask = false;
      hilog.info(0x0000, TAG, 'rotate cover timed out slot=%{public}d', this.displaySlot);
    }, 1500);
  }

  // The most common color along the left edge of the picture still on screen, usually the page
  // background. The top bar alone may be dark above a white page, or the other way round.
  private async samplePageColor(): Promise<void> {
    if (this.pageColorBusy) return;
    this.pageColorBusy = true;
    try {
      const strip: image.PixelMap = await image.createPixelMapFromSurface(this.surfaceController.getXComponentSurfaceId(), {
        x: 4, y: 0, size: { width: 8, height: Math.max(16, this.lastAppliedH) }
      });
      const px: Uint8Array = new Uint8Array(strip.getPixelBytesNumber());
      const bgra: boolean = strip.getImageInfoSync().pixelFormat === image.PixelMapFormat.BGRA_8888;
      strip.readPixelsToBufferSync(px.buffer as ArrayBuffer);
      strip.release();
      const counts: Map<number, number> = new Map<number, number>();
      let best: number = -1;
      let bestCount: number = 0;
      for (let i: number = 0; i + 3 < px.length; i += 16) {
        const rgb: number = bgra
          ? (px[i + 2] << 16) | (px[i + 1] << 8) | px[i]
          : (px[i] << 16) | (px[i + 1] << 8) | px[i + 2];
        const n: number = (counts.get(rgb) ?? 0) + 1;
        counts.set(rgb, n);
        if (n > bestCount) {
          bestCount = n;
          best = rgb;
        }
      }
      // During a turn the color must stay as it is, or the system's animation fades it.
      if (best >= 0 && !this.rotateMask) {
        this.pageColor = `#${best.toString(16).padStart(6, '0')}`;
        this.pageColorKnown = true;
      }
      this.pageColorBusy = false;
    } catch (e) {
      hilog.warn(0x0000, TAG, 'samplePageColor: %{public}s', String(e));
    }
  }

  // Window, stage and Android display report a turn one after the other.
  private isShapeSettled(): boolean {
    const wide: boolean = this.lastAppliedW > this.lastAppliedH;
    return !this.resizeInFlight && (this.winPxW > this.winPxH) === wide && (this.stageVpW > this.stageVpH) === wide;
  }

  private async unmaskWhenDrawn(): Promise<void> {
    // Before all sizes agree, WAIT_FRAME would only see frames of the old shape.
    if (!this.rotateMask || !this.isShapeSettled()) return;
    try {
      await native.daemonWmRpcAsync(this.instanceId, `WAIT_FRAME ${this.displaySlot} 450`);
    } catch (_e) {
    }
    // Turned again meanwhile: the next resize removes the cover.
    if (!this.rotateMask || !this.isShapeSettled()) return;
    if (this.rotateMaskTimer !== -1) {
      clearTimeout(this.rotateMaskTimer);
      this.rotateMaskTimer = -1;
    }
    this.rotateMask = false;
    hilog.info(0x0000, TAG, 'rotate cover off slot=%{public}d', this.displaySlot);
  }

  private onWindowSizeChanged(): void {
    this.maskIfRotating(this.winPxW, this.winPxH);
    this.persistPref();
    if (this.winMode === 'adaptive') {
      this.scheduleAdaptiveResize();
      this.syncHostInsetsToAndroid(false);
    } else {
      this.scheduleCompatAspectSnap();
      this.syncHostInsetsToAndroid(false);
    }
  }

  private scheduleCompatAspectSnap(): void {
    if (!isPcDevice() || this.winMode === 'adaptive' || this.winPxW <= 100 || this.winPxH <= 100) return;
    if (Date.now() < this.compatIgnoreSnapUntilMs) return;
    if (Math.abs(this.winPxW - this.compatLastSnapW) <= 1 && Math.abs(this.winPxH - this.compatLastSnapH) <= 1) {
      return;
    }
    if (this.compatSnapTimer !== -1) {
      clearTimeout(this.compatSnapTimer);
    }
    this.compatSnapTimer = setTimeout(() => {
      this.compatSnapTimer = -1;
      this.runCompatAspectSnap();
    }, 90);
  }

  private async runCompatAspectSnap(): Promise<void> {
    if (!isPcDevice() || this.compatSnapInFlight || this.winMode === 'adaptive') return;
    const win: window.Window | undefined = getSlotWindow(this.displaySlot);
    if (!win) return;
    this.compatSnapInFlight = true;
    try {
      const res: WindowSnapResult = await snapWindowToStageAspect(
        win,
        this.dispW,
        this.dispH,
        0,
        0
      );
      if (res.width > 0 && res.height > 0) {
        this.compatLastSnapW = res.width;
        this.compatLastSnapH = res.height;
        if (res.resized) {
          this.compatIgnoreSnapUntilMs = Date.now() + 260;
        }
        this.syncHostInsetsToAndroid(false);
      }
    } catch (_e) {
    } finally {
      this.compatSnapInFlight = false;
    }
  }

  private scheduleAdaptiveResize(): void {
    if (!this.ready || this.winMode !== 'adaptive' || !this.stageReady) return;
    if (this.resizeDebounceTimer !== -1) {
      clearTimeout(this.resizeDebounceTimer);
      this.resizeDebounceTimer = -1;
    }
    // Leading throttle (35ms) + trailing flush (45ms):
    // Maximize/restore and the start of a window drag fire RESIZE_DISPLAY immediately instead of
    // swallowing all intermediate drag events behind a pure trailing debounce, while the short
    // trailing timer guarantees the final resting geometry is always synced.
    const now: number = Date.now();
    if (!this.resizeInFlight && (now - this.lastAdaptiveResizeKickMs) >= 35) {
      this.lastAdaptiveResizeKickMs = now;
      const szNow: number[] = this.computeAdaptiveTargetSize();
      this.queueAdaptiveResize(szNow[0], szNow[1]);
    }
    this.resizeDebounceTimer = setTimeout(() => {
      this.resizeDebounceTimer = -1;
      const sz: number[] = this.computeAdaptiveTargetSize();
      this.queueAdaptiveResize(sz[0], sz[1]);
    }, 45);
  }

  private queueAdaptiveResize(targetW: number, targetH: number): void {
    if (!this.ready || this.winMode !== 'adaptive' || this.displaySlot < 1) return;
    if (Math.abs(targetW - this.lastAppliedW) < 4 && Math.abs(targetH - this.lastAppliedH) < 4 && !this.resizeInFlight) {
      this.unmaskWhenDrawn();
      return;
    }
    this.pendingResizeW = targetW;
    this.pendingResizeH = targetH;
    if (this.resizeInFlight) {
      return;
    }
    this.drainAdaptiveResizeQueue();
  }

  private async drainAdaptiveResizeQueue(): Promise<void> {
    if (this.resizeInFlight) return;
    this.resizeInFlight = true;
    try {
      while (this.pendingResizeW > 0 && this.pendingResizeH > 0 && this.winMode === 'adaptive' && this.ready) {
        const w: number = this.pendingResizeW;
        const h: number = this.pendingResizeH;
        this.pendingResizeW = 0;
        this.pendingResizeH = 0;
        if (Math.abs(w - this.lastAppliedW) < 4 && Math.abs(h - this.lastAppliedH) < 4) {
          continue;
        }
        const dpi: number = this.adaptiveDpi(w, h);
        this.dispW = w;
        this.dispH = h;
        try {
          await native.daemonWmRpcAsync(this.instanceId, `RESIZE_DISPLAY ${this.displaySlot} ${w} ${h} ${dpi}`);
          this.lastAppliedW = w;
          this.lastAppliedH = h;
          this.syncHostInsetsToAndroid(true);
        } catch (_e) {
          break;
        }
      }
    } finally {
      this.resizeInFlight = false;
    }
    this.unmaskWhenDrawn();
  }

  private async toggleOrientation(): Promise<void> {
    const win: window.Window | undefined = getSlotWindow(this.displaySlot);
    const isLandscapeNow: boolean = this.dispW > this.dispH;
    if (this.winMode === 'adaptive') {
      const targetWinW: number = isLandscapeNow ? 860 : 1480;
      const targetWinH: number = isLandscapeNow ? 1380 : 940;
      if (win) {
        try {
          await win.resize(targetWinW, targetWinH);
        } catch (_e) {
        }
      }
      return;
    }

    // Compat mode: switch between fixed_portrait (720x1280) and fixed_landscape (1280x720)
    await this.switchWindowMode(isLandscapeNow ? 'fixed_portrait' : 'fixed_landscape');
  }

  private computeFitWidth(): number {
    if (!this.stageReady || this.stageVpW <= 0 || this.stageVpH <= 0) {
      return 120;
    }
    const padW: number = Math.max(120, this.stageVpW);
    const padH: number = Math.max(120, this.stageVpH);
    const aspect: number = this.dispW / Math.max(1, this.dispH);
    const stageAspect: number = padW / padH;
    if (Math.abs(stageAspect - aspect) / aspect < 0.015) {
      return padW;
    }
    if (stageAspect > aspect) {
      return Math.max(120, padH * aspect);
    }
    return padW;
  }

  private computeFitHeight(): number {
    if (!this.stageReady || this.stageVpW <= 0 || this.stageVpH <= 0) {
      return 120;
    }
    const padW: number = Math.max(120, this.stageVpW);
    const padH: number = Math.max(120, this.stageVpH);
    const aspect: number = this.dispW / Math.max(1, this.dispH);
    const stageAspect: number = padW / padH;
    if (Math.abs(stageAspect - aspect) / aspect < 0.015) {
      return padH;
    }
    if (stageAspect > aspect) {
      return padH;
    }
    return Math.max(120, padW / aspect);
  }

  private getOverlayW(): number {
    return this.winMode === 'adaptive' ? Math.max(120, this.stageVpW) : this.computeFitWidth();
  }

  private getOverlayH(): number {
    return this.winMode === 'adaptive' ? Math.max(120, this.stageVpH) : this.computeFitHeight();
  }

  private handleSaveKeymap(profile: KeymapProfile): void {
    const filesDir: string = this.sandboxFilesDir.length > 0
      ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
    this.keymapProfile = profile;
    this.showKeymapEditor = false;
    keymapStore.saveProfile(filesDir, profile);
    applyKeymapToNative(this.displaySlot, profile);
  }

  private titleInkColor(): string {
    return this.isDarkBar ? '#F3F4F6' : '#181C24';
  }

  private buttonHoverBg(): string {
    return this.isDarkBar ? '#1FFFFFFF' : '#14000000';
  }

  build() {
    Column() {
      // On PC floating/maximized windows, if an Android page explicitly hides statusBars()
      // (e.g. a fullscreen canvas or game), reserve the 38vp decor strip automatically so
      // the app's top-right toolbar never collides with HarmonyOS's native Min/Max/Close buttons.
      if (this.needsPcFallbackTopBar()) {
        Row({ space: 6 }) {
          Button({ type: ButtonType.Normal }) {
            SymbolGlyph($r('sys.symbol.chevron_left'))
              .fontSize(15)
              .fontColor([this.titleInkColor()])
          }
          .width(26)
          .height(26)
          .borderRadius(13)
          .backgroundColor(this.isDarkBar ? '#28FFFFFF' : '#18000000')
          .hoverEffect(HoverEffect.Highlight)
          .onClick(() => {
            if (this.ready) {
              native.daemonWmRpcAsync(this.instanceId, `SEND_KEY ${this.displaySlot} 4`).catch(() => {});
            }
          })

          Button({ type: ButtonType.Normal }) {
            SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
              .fontSize(14)
              .fontColor([this.titleInkColor()])
          }
          .width(26)
          .height(26)
          .borderRadius(13)
          .backgroundColor(this.isDarkBar ? '#28FFFFFF' : '#18000000')
          .hoverEffect(HoverEffect.Highlight)
          .bindMenu(this.modeMenuBuilder())

          Text(this.androidLabel.length > 0 ? this.androidLabel : this.androidPkg)
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.titleInkColor())
            .opacity(0.78)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
        }
        .width('100%')
        .height(38)
        .padding({ left: 8, right: Math.max(136, this.decorRightAvoidVp) })
        .backgroundColor(this.isDarkBar ? '#161920' : '#F5F6F8')
        .alignItems(VerticalAlign.Center)
      }

      // True Edge-to-Edge Full-Window Canvas:
      // Occupies 100% when statusBarVisible=true (Android extends its own background seamlessly
      // behind PC decor buttons / Pad status bar / bottom indicator via SET_INSETS).
      Stack({ alignContent: Alignment.Center }) {
        if (this.displaySlot >= 1) {
          XComponent({
            id: daemonXComponentId(this.instanceId, this.displaySlot),
            type: XComponentType.SURFACE,
            libraryname: 'entry',
            controller: this.surfaceController
          })
            .focusable(true)
            .defaultFocus(true)
            .onKeyPreIme((ev: KeyEvent): boolean => this.ctrlVTracker.handleKeyEvent(ev, this.displaySlot, this.instanceId))
            .width(this.winMode === 'adaptive' ? '100%' : this.computeFitWidth())
            .height(this.winMode === 'adaptive' ? '100%' : this.computeFitHeight())
            .renderFit(this.rotateMask ? RenderFit.RESIZE_CONTAIN : RenderFit.RESIZE_FILL)
            .backgroundColor(this.pageColor)
        }

        // PC-only minimal floating Back + More overlay inside the top-left 38vp immersive decor band
        if (isPcDevice() && this.statusBarVisible) {
          Row({ space: 4 }) {
            Button({ type: ButtonType.Normal }) {
              SymbolGlyph($r('sys.symbol.chevron_left'))
                .fontSize(15)
                .fontColor([this.titleInkColor()])
            }
            .width(26)
            .height(26)
            .borderRadius(13)
            .backgroundColor(this.isDarkBar ? '#28FFFFFF' : '#18000000')
            .hoverEffect(HoverEffect.Highlight)
            .onClick(() => {
              if (this.ready) {
                native.daemonWmRpcAsync(this.instanceId, `SEND_KEY ${this.displaySlot} 4`).catch(() => {});
              }
            })

            Button({ type: ButtonType.Normal }) {
              SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
                .fontSize(14)
                .fontColor([this.titleInkColor()])
            }
            .width(26)
            .height(26)
            .borderRadius(13)
            .backgroundColor(this.isDarkBar ? '#28FFFFFF' : '#18000000')
            .hoverEffect(HoverEffect.Highlight)
            .bindMenu(this.modeMenuBuilder())
          }
          .position({ x: 8, y: 6 })
          .alignItems(VerticalAlign.Center)
        }

        if (this.keymapProfile.enabled && this.keymapProfile.showHints &&
            !this.showKeymapEditor && this.keymapProfile.items.length > 0 && this.stageReady) {
          KeymapHintLayer({
            items: this.keymapProfile.items,
            viewW: this.getOverlayW(),
            viewH: this.getOverlayH(),
          })
        }

        if (this.showKeymapEditor && this.stageReady) {
          KeymapEditorOverlay({
            pkg: this.androidPkg,
            viewW: this.getOverlayW(),
            viewH: this.getOverlayH(),
            initialProfile: this.keymapProfile,
            onSave: (p: KeymapProfile) => { this.handleSaveKeymap(p); },
            onClose: () => { this.showKeymapEditor = false; },
          })
        }

        if (this.showMacroPanel && this.stageReady) {
          MacroAutomationOverlay({
            filesDir: this.sandboxFilesDir.length > 0
              ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files',
            pkg: this.androidPkg,
            displaySlot: this.displaySlot,
            viewW: this.getOverlayW(),
            viewH: this.getOverlayH(),
            onClose: () => { this.showMacroPanel = false; },
          })
        }

        if (this.rotateMask) {
          Column()
            .width('100%')
            .height('100%')
            .backgroundColor(this.pageColor)
            .hitTestBehavior(HitTestMode.None)
            .transition(TransitionEffect.asymmetric(
              TransitionEffect.IDENTITY,
              TransitionEffect.OPACITY.animation({ duration: 120 })
            ))
        }

        if (this.splashVisible || !this.ready || this.launchError) {
          Column({ space: 16 }) {
            if (this.iconUri.length > 0) {
              Image(this.iconUri)
                .width(72)
                .height(72)
                .borderRadius(18)
                .objectFit(ImageFit.Contain)
            } else {
              SymbolGlyph($r('sys.symbol.square_grid_2x2'))
                .fontSize(48)
                .fontColor([$r('sys.color.brand')])
            }
            Text(this.androidLabel.length > 0 ? this.androidLabel : this.androidPkg)
              .fontSize(16)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            if (!this.launchError) {
              LoadingProgress()
                .width(26)
                .height(26)
                .color($r('sys.color.brand'))
            } else {
              Text(this.bannerText.length > 0 ? this.bannerText : tr('应用启动失败', 'Failed to launch app', this.appLang))
                .fontSize(13)
                .fontColor($r('sys.color.font_secondary'))
                .textAlign(TextAlign.Center)
                .constraintSize({ maxWidth: 280 })
              Row({ space: 10 }) {
                Button(tr('重试', 'Retry', this.appLang), { type: ButtonType.Capsule })
                  .height(32)
                  .fontSize(13)
                  .fontColor($r('sys.color.font_on_primary'))
                  .backgroundColor($r('sys.color.brand'))
                  .onClick(() => { this.retryLaunch(); })
                Button(tr('关闭', 'Close', this.appLang), { type: ButtonType.Capsule })
                  .height(32)
                  .fontSize(13)
                  .fontColor($r('sys.color.font_primary'))
                  .backgroundColor($r('sys.color.comp_background_tertiary'))
                  .onClick(() => {
                    const ctx: common.UIAbilityContext =
                      this.getUIContext().getHostContext() as common.UIAbilityContext;
                    ctx.terminateSelf().catch(() => {});
                  })
              }
            }
          }
          .width('100%')
          .height('100%')
          .justifyContent(FlexAlign.Center)
          .alignItems(HorizontalAlign.Center)
          .backgroundColor($r('sys.color.background_primary'))
          .opacity(this.launchError ? 1.0 : this.splashOpacity)
          .hitTestBehavior(this.ready && !this.launchError ? HitTestMode.None : HitTestMode.Default)
        }
      }
      .width('100%')
      .layoutWeight(1)
      .backgroundColor($r('sys.color.background_primary'))
      .onAreaChange((_oldVal: Area, newVal: Area) => {
        const w: number = Number(newVal.width);
        const h: number = Number(newVal.height);
        if (w > 100 && h > 100) {
          const changed: boolean = Math.abs(w - this.stageVpW) >= 1 || Math.abs(h - this.stageVpH) >= 1;
          this.stageVpW = w;
          this.stageVpH = h;
          this.maskIfRotating(w, h);
          if (!this.stageReady) {
            this.stageReady = true;
            if (this.winMode === 'adaptive') {
              const sz: number[] = this.computeAdaptiveTargetSize();
              this.dispW = sz[0];
              this.dispH = sz[1];
            }
            this.tickStatus();
          } else if (changed) {
            this.scheduleAdaptiveResize();
          }
        }
      })
    }
    .width('100%')
    .height('100%')
    .backgroundColor(this.isDarkBar ? '#161920' : '#F5F6F8')
    .onKeyPreIme((ev: KeyEvent): boolean => this.ctrlVTracker.handleKeyEvent(ev, this.displaySlot, this.instanceId))
  }
}
