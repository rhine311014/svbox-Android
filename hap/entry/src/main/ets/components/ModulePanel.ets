import { common } from '@kit.AbilityKit';
import { fileIo, picker } from '@kit.CoreFileKit';
import native from 'libentry.so';
import { ControlSize, FontSize, Radius, Spacing } from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';

const MAX_ZIP_BYTES: number = 256 * 1024 * 1024;

interface ModuleInfo {
  id: string;
  name: string;
  version: string;
  author: string;
  description: string;
  enabled: boolean;
  flags: string[];
}

interface ModuleList {
  ok: boolean;
  error?: string;
  master: boolean;
  safe: boolean;
  autoSafe: boolean;
  zygisk: boolean;
  lastZygiskDecision: string;
  modules: ModuleInfo[];
}

interface ModuleInspect {
  ok: boolean;
  error?: string;
  id: string;
  name: string;
  version: string;
  author: string;
  description: string;
  flags: string[];
  willEnable: boolean;
  update: boolean;
}

interface ModuleResult {
  ok: boolean;
  error?: string;
}

interface ScriptStatus {
  ok: boolean;
  running: boolean;
  done: boolean;
  success: boolean;
  id: string;
  error: string;
  log: string;
}

/** A component, not a @Builder: the switch has to follow values that load later. */
@Component
struct ModuleSwitchRow {
  @Prop title: string = '';
  @Prop desc: string = '';
  @Prop on: boolean = false;
  onSwitch: (v: boolean) => void = (_v: boolean): void => {};

  build() {
    Row({ space: Spacing.SM }) {
      Column({ space: 2 }) {
        Text(this.title)
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
        Text(this.desc)
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)

      Toggle({ type: ToggleType.Switch, isOn: this.on })
        .selectedColor($r('sys.color.brand'))
        .onChange((v: boolean) => {
          if (v !== this.on) this.onSwitch(v);
        })
    }
    .width('100%')
  }
}

/** File, script and property modules of one device. Changes apply after a restart. */
@Component
export struct ModulePanel {
  filesDir: string = '';
  dataSubdir: string = '';
  instanceId: string = '';
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private master: boolean = false;
  @State private safe: boolean = false;
  @State private autoSafe: boolean = false;
  @State private zygisk: boolean = false;
  @State private lastZygiskDecision: string = '';
  @State private modules: ModuleInfo[] = [];
  @State private busy: boolean = false;
  @State private changed: boolean = false;
  @State private scriptTitle: string = '';
  @State private scriptLog: string = '';
  private timer: number = -1;

  aboutToAppear(): void {
    this.reload();
    // The settings may be reopened while a script is still running.
    const st: ScriptStatus | undefined = this.scriptStatus();
    if (st && st.running) {
      this.busy = true;
      this.watchScript();
    }
  }

  aboutToDisappear(): void {
    this.stopWatching();
  }

  private scriptStatus(): ScriptStatus | undefined {
    try {
      const st: ScriptStatus = JSON.parse(native.daemonSuCtl(this.instanceId, 'modscript status')) as ScriptStatus;
      return st.ok ? st : undefined;
    } catch (_e) {
      return undefined;
    }
  }

  private stopWatching(): void {
    if (this.timer >= 0) clearInterval(this.timer);
    this.timer = -1;
  }

  /** The user has already agreed to run it. Leaves `busy` on until the script ends. */
  private runScript(id: string): void {
    this.busy = true;
    let error: string = '';
    try {
      const res: ModuleResult = JSON.parse(native.daemonSuCtl(this.instanceId, `modscript start ${id}`)) as ModuleResult;
      if (!res.ok) error = res.error ?? 'ipc';
    } catch (_e) {
      error = 'ipc';
    }
    if (error.length > 0) {
      this.busy = false;
      this.onToast(this.scriptError(error));
      return;
    }
    this.watchScript();
  }

  private watchScript(): void {
    this.stopWatching();
    this.scriptTitle = tr('安装脚本运行中…', 'Install script is running…', this.appLang);
    this.scriptLog = '';
    this.timer = setInterval(() => {
      const st: ScriptStatus | undefined = this.scriptStatus();
      if (st) this.scriptLog = st.log.trim();
      if (st && st.running) return;
      this.stopWatching();
      this.busy = false;
      if (st && st.success) {
        this.changed = true;
        this.scriptTitle = tr('安装脚本已完成', 'Install script finished', this.appLang);
      } else {
        this.scriptTitle = this.scriptError(st ? st.error : 'stopped');
      }
      this.reload();
    }, 500);
  }

  private scriptError(error: string): string {
    switch (error) {
      case 'not running': return tr('请先启动这台设备并等桌面就绪，再运行安装脚本', 'Start this device and wait for its desktop, then run the install script', this.appLang);
      case 'busy': return tr('另一个安装脚本正在运行', 'Another install script is running', this.appLang);
      case 'no install script': return tr('找不到安装脚本，请重新安装这个模块', 'Install script not found, please install the module again', this.appLang);
      case 'script failed': return tr('安装脚本报告失败，模块没有改动', 'The install script failed, the module is unchanged', this.appLang);
      case 'stopped': return tr('安装脚本被终止（超时或设备停止），模块没有改动', 'The install script was stopped (time limit or device stopped), the module is unchanged', this.appLang);
      case 'links are not allowed':
      case 'unsafe file name':
      case 'too many files':
      case 'contents too large': return tr('安装脚本生成了不支持的文件（如链接），结果已丢弃', 'The install script made unsupported files (such as links), the result was dropped', this.appLang);
      default: return tr('安装脚本运行失败', 'Could not run the install script', this.appLang);
    }
  }

  private confirmScript(m: ModuleInfo): void {
    this.getUIContext().showAlertDialog({
      title: tr('运行安装脚本？', 'Run Install Script?', this.appLang),
      message: tr(`「${m.name}」的安装脚本会以这台 Android 设备的 root 身份运行，可以读取和修改设备内的所有数据；它对数据的改动不会随模块移除而还原。只运行来源可信的脚本。`,
        `The install script of "${m.name}" runs as root of this Android device. It can read and change everything inside the device, and those changes stay when the module is removed. Run only scripts you trust.`, this.appLang),
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => {} },
      secondaryButton: { value: tr('运行', 'Run', this.appLang), action: () => { this.runScript(m.id); } }
    });
  }

  private ctl(verb: string, arg: string = ''): Promise<string> {
    return native.moduleCtlAsync(this.filesDir, this.dataSubdir, verb, arg);
  }

  private async reload(): Promise<void> {
    try {
      const st: ModuleList = JSON.parse(await this.ctl('list')) as ModuleList;
      if (!st.ok) return;
      this.master = st.master;
      this.safe = st.safe;
      this.autoSafe = st.autoSafe;
      this.zygisk = st.zygisk;
      this.lastZygiskDecision = st.lastZygiskDecision ?? '';
      this.modules = st.modules;
    } catch (_e) {
    }
  }

  private async run(verb: string, arg: string): Promise<void> {
    let result: ModuleResult = { ok: false };
    try {
      result = JSON.parse(await this.ctl(verb, arg)) as ModuleResult;
    } catch (_e) {
    }
    if (result.ok && verb === 'zygisk') {
      this.onToast(tr('已保存偏好，当前版本没有 Zygisk 加载器', 'Preference saved. This build has no Zygisk loader.', this.appLang));
    } else if (result.ok) {
      this.changed = true;
    } else if (result.error === 'cannot clear boot counter') {
      this.onToast(tr('未能清除启动失败记录，请检查设备存储后重试',
        'Could not clear the boot failure counter. Check device storage and try again.', this.appLang));
    } else {
      this.onToast(tr('保存失败，请重试', 'Could not save, please retry', this.appLang));
    }
    await this.reload();
  }

  private errorText(error: string | undefined): string {
    switch (error) {
      case 'not a zip file': return tr('不是 zip 文件', 'not a zip file', this.appLang);
      case 'module.prop missing': return tr('不是模块包（缺少 module.prop）', 'not a module (module.prop missing)', this.appLang);
      case 'invalid module id': return tr('模块 id 不合法', 'invalid module id', this.appLang);
      case 'unsafe file name':
      case 'links are not allowed':
      case 'duplicate file': return tr('包内有不安全的文件路径，已拒绝', 'unsafe file paths, refused', this.appLang);
      case 'file too large':
      case 'contents too large':
      case 'too many files': return tr('模块太大', 'module too large', this.appLang);
      default: return tr('文件损坏或空间不足', 'damaged file or no space left', this.appLang);
    }
  }

  private lastZygiskText(): string {
    switch (this.lastZygiskDecision) {
      case 'off': return tr('Zygisk 开关已关闭', 'Zygisk was switched off', this.appLang);
      case 'modules_off': return tr('模块总开关已关闭', 'Modules were switched off', this.appLang);
      case 'safe': return tr('安全模式已阻止加载', 'Blocked by safe mode', this.appLang);
      case 'auto_safe': return tr('连续启动失败，已自动停用', 'Disabled after repeated boot failures', this.appLang);
      case 'counter_error': return tr('无法写入启动计数，已停用模块', 'Modules disabled because the boot counter could not be saved', this.appLang);
      case 'unavailable': return tr('加载器不可用，未启动 LSPosed，API 版本未验证',
        'Loader unavailable. LSPosed was not started. API version unverified.', this.appLang);
      default: return tr('暂无启动记录', 'No boot record', this.appLang);
    }
  }

  /** Parts of a module that need attention, one line each. */
  private warnings(flags: string[]): string[] {
    const out: string[] = [];
    if (flags.includes('scripts')) out.push(tr('含开机脚本，会以这台 Android 设备的 root 身份运行', 'Runs scripts as root of this Android device at boot', this.appLang));
    if (flags.includes('zygisk')) {
      const abis: string[] = [];
      if (flags.includes('zygisk_arm64')) abis.push('ARM64');
      if (flags.includes('zygisk_arm32')) abis.push('ARM32');
      out.push(abis.length > 0
        ? tr(`Zygisk 文件标注为 ${abis.join(' / ')}，当前版本不会加载`,
          `Zygisk files labeled ${abis.join(' / ')} will not load in this build.`, this.appLang)
        : tr('含 Zygisk 文件，未发现标准 ARM 库文件名。当前版本不会加载',
          'Zygisk files have no standard ARM library names. This build will skip them.', this.appLang));
    }
    if (flags.includes('sepolicy')) out.push(tr('含 SELinux 规则：不支持，不会生效', 'SELinux rules: not supported, have no effect', this.appLang));
    if (flags.includes('customize')) out.push(tr('安装脚本还没运行，模块可能不完整', 'The install script has not run, the module may be incomplete', this.appLang));
    if (flags.includes('product')) out.push(tr('修改 product / system_ext 分区的部分不会生效', 'Changes to product / system_ext have no effect', this.appLang));
    if (flags.includes('native')) out.push(tr('含程序或原生库：手机限制未签名代码，可能无法运行', 'Programs or native libraries: phones restrict unsigned code, they may not run', this.appLang));
    return out;
  }

  private async pick(): Promise<void> {
    if (this.busy) return;
    this.busy = true;
    const tmp: string = `${this.filesDir}/.module_import_${Date.now()}.zip`;
    let asking: boolean = false;
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      opts.fileSuffixFilters = ['.zip'];
      const uris: string[] = await new picker.DocumentViewPicker(ctx).select(opts);
      if (!uris || uris.length === 0) return;
      const src: fileIo.File = fileIo.openSync(uris[0], fileIo.OpenMode.READ_ONLY);
      try {
        if (fileIo.statSync(src.fd).size > MAX_ZIP_BYTES) {
          this.onToast(this.errorText('file too large'));
          return;
        }
        // The checked copy is the one that gets installed.
        await fileIo.copyFile(src.fd, tmp);
      } finally {
        fileIo.closeSync(src);
      }
      const info: ModuleInspect = JSON.parse(await this.ctl('inspect', tmp)) as ModuleInspect;
      if (!info.ok) {
        this.onToast(tr('无法安装：', 'Cannot install: ', this.appLang) + this.errorText(info.error));
        return;
      }
      this.confirm(info, tmp);
      asking = true;
    } catch (_e) {
      this.onToast(tr('读取文件失败', 'Could not read the file', this.appLang));
    } finally {
      if (!asking) this.finish(tmp);
    }
  }

  private finish(tmp: string): void {
    try { fileIo.unlinkSync(tmp); } catch (_e) {}
    this.busy = false;
  }

  private confirm(info: ModuleInspect, tmp: string): void {
    const lines: string[] = [`${info.name} ${info.version}`.trim(), `ID：${info.id}`];
    if (info.author.length > 0) lines.push(tr(`作者：${info.author}`, `Author: ${info.author}`, this.appLang));
    if (info.description.length > 0) lines.push(info.description);
    const script: boolean = info.flags.includes('customize');
    const runs: boolean = script && native.daemonIsRunning(this.instanceId);
    const warn: string[] = this.warnings(info.flags.filter((f: string): boolean => f !== 'customize'));
    if (runs) warn.push(tr('含安装脚本，安装时会以这台 Android 设备的 root 身份运行，可以修改设备内的所有数据', 'Has an install script. It runs now as root of this Android device and can change everything inside it', this.appLang));
    else if (script) warn.push(tr('含安装脚本，但设备没有启动，这次不会运行；启动后可在列表里运行', 'Has an install script, which cannot run while the device is off. Start the device and run it from the list', this.appLang));
    const risky: boolean = !info.willEnable && info.flags.some((f: string): boolean => ['zygisk', 'sepolicy', 'product', 'native'].includes(f));
    if (warn.length > 0) lines.push('', ...warn.map((w: string): string => `• ${w}`));
    lines.push('', !risky
      ? tr('只安装来源可信的模块。重启设备后生效。', 'Install only modules you trust. Applies after a restart.', this.appLang)
      : tr('因为有不支持的部分，安装后默认停用。只安装来源可信的模块。', 'Starts disabled because parts are not supported. Install only modules you trust.', this.appLang));
    this.getUIContext().showAlertDialog({
      title: info.update ? tr('更新模块？', 'Update Module?', this.appLang) : tr('安装模块？', 'Install Module?', this.appLang),
      message: lines.join('\n'),
      autoCancel: false,
      cancel: () => { this.finish(tmp); },
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => { this.finish(tmp); } },
      secondaryButton: {
        value: runs ? tr('安装并运行脚本', 'Install and Run', this.appLang)
          : info.update ? tr('更新', 'Update', this.appLang) : tr('安装', 'Install', this.appLang),
        action: () => { this.install(tmp, runs ? info.id : ''); }
      }
    });
  }

  private async install(tmp: string, scriptOf: string): Promise<void> {
    let ok: boolean = false;
    try {
      const res: ModuleResult = JSON.parse(await this.ctl('install', tmp)) as ModuleResult;
      ok = res.ok;
      if (ok) this.changed = true;
      this.onToast(ok ? tr('模块已安装', 'Module installed', this.appLang)
        : tr('安装失败：', 'Install failed: ', this.appLang) + this.errorText(res.error));
    } catch (_e) {
      this.onToast(tr('安装失败', 'Install failed', this.appLang));
    } finally {
      this.finish(tmp);
    }
    if (ok && scriptOf.length > 0) this.runScript(scriptOf);
    await this.reload();
  }

  private confirmRemove(m: ModuleInfo): void {
    this.getUIContext().showAlertDialog({
      title: tr('移除模块？', 'Remove Module?', this.appLang),
      message: tr(`「${m.name}」的文件会被删除，重启设备后完全还原。`, `The files of "${m.name}" are deleted. Fully undone after a restart.`, this.appLang),
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => {} },
      secondaryButton: { value: tr('移除', 'Remove', this.appLang), fontColor: $r('sys.color.warning'), action: () => { this.run('remove', m.id); } }
    });
  }

  build() {
    Column({ space: Spacing.SM }) {
      ModuleSwitchRow({
        title: tr('启用模块', 'Enable Modules', this.appLang),
        desc: tr('支持系统文件、系统属性和开机脚本。模块开关与应用 ROOT 授权相互独立', 'File, property and boot script modules. App root permissions are separate.', this.appLang),
        on: this.master,
        onSwitch: (v: boolean): void => { this.run('master', v ? 'on' : 'off'); }
      })

      if (this.zygisk || (this.lastZygiskDecision.length > 0 && this.lastZygiskDecision !== 'off')) {
        Text(tr('上次启动检查（Zygisk）  ', 'Zygisk at last startup · ', this.appLang) + this.lastZygiskText())
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_secondary'))
          .width('100%')
      }

      if (this.master) {
        ModuleSwitchRow({
          title: tr('安全模式', 'Safe Mode', this.appLang),
          desc: this.autoSafe
            ? tr('连续两次开机没有完成，已自动停用全部模块。先停用有问题的模块，再关闭安全模式', 'Two boots did not finish, so all modules are off. Disable the faulty module, then turn this off', this.appLang)
            : tr('打开后下次开机不加载任何模块', 'No module is loaded on the next boot', this.appLang),
          on: this.safe,
          onSwitch: (v: boolean): void => { this.run('safe', v ? 'on' : 'off'); }
        })

        ModuleSwitchRow({
          title: tr('Zygisk 兼容层（实验性）', 'Zygisk compatibility (experimental)', this.appLang),
          desc: tr('开关只保存在本设备，不授予 ROOT。当前版本不会加载 Zygisk 模块或启动 LSPosed。安全模式优先。',
            'Saves a preference for this device without granting root. This build skips Zygisk modules and LSPosed. Safe mode takes priority.', this.appLang),
          on: this.zygisk,
          onSwitch: (v: boolean): void => { this.run('zygisk', v ? 'on' : 'off'); }
        })

        ForEach(this.modules, (m: ModuleInfo) => {
          Row({ space: Spacing.SM }) {
            Column({ space: 2 }) {
              Text(`${m.name} ${m.version}`.trim())
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              if (m.description.length > 0) {
                Text(m.description)
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
                  .maxLines(2)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
              ForEach(this.warnings(m.flags), (w: string) => {
                Text(w).fontSize(FontSize.MICRO).fontColor($r('sys.color.warning'))
              }, (w: string) => w)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)

            if (m.flags.includes('customize')) {
              Button(tr('运行脚本', 'Run Script', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_XS)
                .fontSize(FontSize.MICRO)
                .enabled(!this.busy)
                .onClick(() => { this.confirmScript(m); })
            }
            Button(tr('移除', 'Remove', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_XS)
              .enabled(!this.busy)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_primary'))
              .backgroundColor($r('sys.color.comp_background_secondary'))
              .onClick(() => { this.confirmRemove(m); })
            Toggle({ type: ToggleType.Switch, isOn: m.enabled })
              .selectedColor($r('sys.color.brand'))
              .onChange((v: boolean) => {
                if (v !== m.enabled) this.run(v ? 'enable' : 'disable', m.id);
              })
          }
          .width('100%')
        }, (m: ModuleInfo) => `${m.id}_${m.version}_${m.enabled}_${m.flags.join()}_${this.appLang}`)

        Button(this.busy ? tr('处理中…', 'Working…', this.appLang) : tr('安装模块（zip）', 'Install Module (zip)', this.appLang), { type: ButtonType.Capsule })
          .height(ControlSize.BTN_SM)
          .fontSize(FontSize.CAPTION)
          .enabled(!this.busy)
          .onClick(() => { this.pick(); })

        if (this.scriptTitle.length > 0) {
          Text(this.scriptTitle)
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .width('100%')
          if (this.scriptLog.length > 0) {
            Text(this.scriptLog)
              .fontSize(FontSize.MICRO)
              .fontFamily('monospace')
              .fontColor($r('sys.color.font_secondary'))
              .copyOption(CopyOptions.LocalDevice)
              .width('100%')
              .padding(Spacing.SM)
              .borderRadius(Radius.SM)
              .backgroundColor($r('sys.color.comp_background_secondary'))
          }
        }
      }
      if (this.changed) {
        Text(tr('重启设备后生效', 'Restart the device to apply', this.appLang))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_secondary'))
          .width('100%')
      }
    }
    .width('100%')
    .padding(Spacing.MD)
    .borderRadius(Radius.MD)
    .backgroundColor($r('sys.color.comp_background_tertiary'))
  }
}
