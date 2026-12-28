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

/** File, script and property modules of one device. Changes apply after a restart. */
@Component
export struct ModulePanel {
  filesDir: string = '';
  dataSubdir: string = '';
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private master: boolean = false;
  @State private safe: boolean = false;
  @State private autoSafe: boolean = false;
  @State private modules: ModuleInfo[] = [];
  @State private busy: boolean = false;
  @State private changed: boolean = false;

  aboutToAppear(): void {
    this.reload();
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
      this.modules = st.modules;
    } catch (_e) {
    }
  }

  private async run(verb: string, arg: string): Promise<void> {
    let ok: boolean = false;
    try {
      ok = (JSON.parse(await this.ctl(verb, arg)) as ModuleResult).ok;
    } catch (_e) {
    }
    if (ok) this.changed = true;
    else this.onToast(tr('保存失败，请重试', 'Could not save, please retry', this.appLang));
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

  /** Parts of a module that need attention, one line each. */
  private warnings(flags: string[]): string[] {
    const out: string[] = [];
    if (flags.includes('scripts')) out.push(tr('含开机脚本，会以这台 Android 设备的 root 身份运行', 'Runs scripts as root of this Android device at boot', this.appLang));
    if (flags.includes('zygisk')) out.push(tr('含 Zygisk 部分：不支持，不会生效', 'Zygisk part: not supported, has no effect', this.appLang));
    if (flags.includes('sepolicy')) out.push(tr('含 SELinux 规则：不支持，不会生效', 'SELinux rules: not supported, have no effect', this.appLang));
    if (flags.includes('customize')) out.push(tr('含安装脚本：不会运行，模块可能不完整', 'Install script: not run, the module may be incomplete', this.appLang));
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
    const warn: string[] = this.warnings(info.flags);
    if (warn.length > 0) lines.push('', ...warn.map((w: string): string => `• ${w}`));
    lines.push('', info.willEnable
      ? tr('只安装来源可信的模块。重启设备后生效。', 'Install only modules you trust. Applies after a restart.', this.appLang)
      : tr('因为有不支持的部分，安装后默认停用。只安装来源可信的模块。', 'Starts disabled because parts are not supported. Install only modules you trust.', this.appLang));
    this.getUIContext().showAlertDialog({
      title: info.update ? tr('更新模块？', 'Update Module?', this.appLang) : tr('安装模块？', 'Install Module?', this.appLang),
      message: lines.join('\n'),
      autoCancel: false,
      cancel: () => { this.finish(tmp); },
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => { this.finish(tmp); } },
      secondaryButton: {
        value: info.update ? tr('更新', 'Update', this.appLang) : tr('安装', 'Install', this.appLang),
        action: () => { this.install(tmp); }
      }
    });
  }

  private async install(tmp: string): Promise<void> {
    try {
      const res: ModuleResult = JSON.parse(await this.ctl('install', tmp)) as ModuleResult;
      if (res.ok) this.changed = true;
      this.onToast(res.ok ? tr('模块已安装', 'Module installed', this.appLang)
        : tr('安装失败：', 'Install failed: ', this.appLang) + this.errorText(res.error));
    } catch (_e) {
      this.onToast(tr('安装失败', 'Install failed', this.appLang));
    } finally {
      this.finish(tmp);
    }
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
      this.SwitchRow(tr('启用模块', 'Enable Modules', this.appLang),
        tr('支持替换系统文件、系统属性和开机脚本的模块；不支持 Zygisk / LSPosed', 'File, property and boot script modules. No Zygisk / LSPosed', this.appLang),
        this.master, 'master')

      if (this.master) {
        this.SwitchRow(tr('安全模式', 'Safe Mode', this.appLang),
          this.autoSafe
            ? tr('连续两次开机没有完成，已自动停用全部模块。先停用有问题的模块，再关闭安全模式', 'Two boots did not finish, so all modules are off. Disable the faulty module, then turn this off', this.appLang)
            : tr('打开后下次开机不加载任何模块', 'No module is loaded on the next boot', this.appLang),
          this.safe, 'safe')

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

            Button(tr('移除', 'Remove', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_XS)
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

  @Builder
  SwitchRow(title: string, desc: string, on: boolean, verb: string) {
    Row({ space: Spacing.SM }) {
      Column({ space: 2 }) {
        Text(title)
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
        Text(desc)
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)

      Toggle({ type: ToggleType.Switch, isOn: on })
        .selectedColor($r('sys.color.brand'))
        .onChange((v: boolean) => {
          if (v !== (verb === 'master' ? this.master : this.safe)) this.run(verb, v ? 'on' : 'off');
        })
    }
    .width('100%')
  }
}
