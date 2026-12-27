import { ControlSize, FontSize, Radius, Spacing } from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';
import { suAccess, suAppLabel, SuLogEntry, SuPolicy, SuState } from '../common/SuAccess';

const MAX_LOG_ROWS: number = 10;

/** Remembered root answers and recent requests of a running device. */
@Component
export struct RootAccessPanel {
  instanceId: string = '';
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private available: boolean = false;
  @State private policies: SuPolicy[] = [];
  @State private log: SuLogEntry[] = [];

  aboutToAppear(): void {
    this.reload();
  }

  private reload(): void {
    const st: SuState | undefined = suAccess.getState(this.instanceId);
    this.available = st !== undefined;
    this.policies = st ? st.policies : [];
    this.log = st ? st.log.slice(0, MAX_LOG_ROWS) : [];
  }

  private apply(p: SuPolicy, action: 'allow' | 'deny' | 'forget'): void {
    if (!suAccess.setPolicy(this.instanceId, p.uid, action)) {
      this.onToast(tr('保存失败，请重试', 'Could not save, please retry', this.appLang));
    }
    this.reload();
  }

  private reasonLabel(e: SuLogEntry): string {
    if (e.reason === 'policy') return tr('已保存的选择', 'saved choice', this.appLang);
    if (e.reason === 'timeout') return tr('超时未处理', 'timed out', this.appLang);
    if (e.reason === 'cooldown') return tr('刚被拒绝，未再询问', 'denied moments ago', this.appLang);
    if (e.reason === 'user') return tr('手动选择', 'your choice', this.appLang);
    return tr('不支持的请求', 'unsupported request', this.appLang);
  }

  private timeLabel(sec: number): string {
    const d: Date = new Date(sec * 1000);
    const two = (n: number): string => n < 10 ? `0${n}` : `${n}`;
    return `${two(d.getMonth() + 1)}-${two(d.getDate())} ${two(d.getHours())}:${two(d.getMinutes())}`;
  }

  build() {
    Column({ space: Spacing.SM }) {
      Row() {
        Text(tr('应用 ROOT 授权', 'App Root Grants', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
        Blank()
        Button(tr('刷新', 'Refresh', this.appLang), { type: ButtonType.Capsule })
          .height(ControlSize.BTN_XS)
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_primary'))
          .backgroundColor($r('sys.color.comp_background_secondary'))
          .onClick(() => { this.reload(); })
      }
      .width('100%')

      if (!this.available) {
        this.Hint(tr('保存并重启设备后，应用即可申请 ROOT。', 'Save and restart the device to let apps request root.', this.appLang))
      } else if (this.policies.length === 0) {
        this.Hint(tr('还没有保存的授权。应用申请 ROOT 时会弹窗询问。', 'No saved grants. You will be asked when an app requests root.', this.appLang))
      }

      ForEach(this.policies, (p: SuPolicy) => {
        Row({ space: Spacing.SM }) {
          Column({ space: 2 }) {
            Text(suAppLabel(p.pkg, p.uid))
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(`UID ${p.uid}`)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          Button(tr('移除', 'Remove', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_XS)
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.comp_background_secondary'))
            .onClick(() => { this.apply(p, 'forget'); })
          Toggle({ type: ToggleType.Switch, isOn: p.allow })
            .selectedColor($r('sys.color.brand'))
            .onChange((v: boolean) => {
              if (v !== p.allow) this.apply(p, v ? 'allow' : 'deny');
            })
        }
        .width('100%')
      }, (p: SuPolicy) => `${p.uid}_${p.pkg}_${p.allow}`)

      if (this.log.length > 0) {
        Text(tr('最近请求（本次启动）', 'Recent Requests (This Boot)', this.appLang))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_secondary'))
          .width('100%')
        ForEach(this.log, (e: SuLogEntry) => {
          Text(`${this.timeLabel(e.time)}  ${suAppLabel(e.pkg, e.uid)} · ` +
            (e.allow ? tr('已允许', 'allowed', this.appLang) : tr('已拒绝', 'denied', this.appLang)) +
            `（${this.reasonLabel(e)}）` + (e.cmd.length > 0 ? ` · ${e.cmd}` : ''))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
        }, (e: SuLogEntry, i: number) => `${i}_${e.time}_${e.uid}_${this.appLang}`)
      }
    }
    .width('100%')
    .padding(Spacing.MD)
    .borderRadius(Radius.MD)
    .backgroundColor($r('sys.color.comp_background_tertiary'))
  }

  @Builder
  Hint(text: string) {
    Text(text)
      .fontSize(FontSize.MICRO)
      .fontColor($r('sys.color.font_tertiary'))
      .width('100%')
  }
}
