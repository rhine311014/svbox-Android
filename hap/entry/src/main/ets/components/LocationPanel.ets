import { ControlSize, FontSize, Radius, Spacing } from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';
import { GeoPoint, loadVirtualLocation, parseGeoPoint, saveVirtualLocation } from '../common/VirtualLocation';

interface CityPreset {
  zh: string;
  en: string;
  pos: string;
}

const CITIES: CityPreset[] = [
  { zh: '北京', en: 'Beijing', pos: '39.9075,116.3972' },
  { zh: '上海', en: 'Shanghai', pos: '31.2304,121.4737' },
  { zh: '广州', en: 'Guangzhou', pos: '23.1291,113.2644' },
  { zh: '深圳', en: 'Shenzhen', pos: '22.5431,114.0579' },
  { zh: '成都', en: 'Chengdu', pos: '30.5728,104.0668' },
];

/** Position reported to Android apps. Applied at once, without saving the device settings. */
@Component
export struct LocationPanel {
  dataSubdir: string = '';
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private current: string = '';
  @State private draft: string = '';

  aboutToAppear(): void {
    this.current = loadVirtualLocation(this.dataSubdir);
    this.draft = this.current;
  }

  private apply(text: string): void {
    const point: GeoPoint | undefined = parseGeoPoint(text);
    if (text.trim().length > 0 && !point) {
      this.onToast(tr('格式不对，请输入“纬度,经度”，例如 39.9075,116.3972', 'Enter "latitude,longitude", e.g. 39.9075,116.3972', this.appLang));
      return;
    }
    if (!saveVirtualLocation(this.dataSubdir, point)) {
      this.onToast(tr('保存失败，请重试', 'Could not save, please retry', this.appLang));
      return;
    }
    this.current = point ? `${point.lat},${point.lon}` : '';
    this.draft = this.current;
    this.onToast(point
      ? tr('定位已更新', 'Location updated', this.appLang)
      : tr('已关闭定位，应用将获取不到位置', 'Location is off, apps get no position', this.appLang));
  }

  build() {
    Column({ space: Spacing.MD }) {
      Text(tr('虚拟定位', 'Virtual Location', this.appLang))
        .fontSize(FontSize.BODY_MD)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_secondary'))
      Text(this.current.length > 0
        ? tr(`安卓应用看到的位置：${this.current}`, `Position apps see: ${this.current}`, this.appLang)
        : tr('未设置，安卓应用获取不到位置', 'Not set, apps get no position', this.appLang))
        .fontSize(FontSize.BODY_MD)
        .fontColor($r('sys.color.font_primary'))

      Flex({ wrap: FlexWrap.Wrap }) {
        ForEach(CITIES, (c: CityPreset) => {
          Button(this.appLang === 'en' ? c.en : c.zh, { type: ButtonType.Capsule })
            .height(ControlSize.BTN_XS)
            .fontSize(FontSize.CAPTION)
            .fontColor(this.current === c.pos ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
            .backgroundColor(this.current === c.pos ? $r('sys.color.brand') : $r('sys.color.comp_background_secondary'))
            .margin({ right: Spacing.SM, bottom: Spacing.SM })
            .onClick(() => { this.apply(c.pos); })
        }, (c: CityPreset): string => `${c.pos}_${this.current === c.pos}_${this.appLang}`)
      }
      .width('100%')

      Row({ space: Spacing.SM }) {
        TextInput({ placeholder: tr('纬度,经度', 'latitude,longitude', this.appLang), text: this.draft })
          .layoutWeight(1)
          .height(ControlSize.INPUT_H)
          .fontSize(FontSize.BODY_MD)
          .fontColor($r('sys.color.font_primary'))
          .backgroundColor($r('sys.color.background_secondary'))
          .borderRadius(Radius.MD)
          .onChange((v: string) => { this.draft = v; })
          .onSubmit(() => { this.apply(this.draft); })
        Button(tr('应用', 'Apply', this.appLang), { type: ButtonType.Capsule })
          .height(ControlSize.BTN_XS)
          .fontSize(FontSize.CAPTION)
          .onClick(() => { this.apply(this.draft); })
        if (this.current.length > 0) {
          Button(tr('关闭', 'Off', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_XS)
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.comp_background_secondary'))
            .onClick(() => { this.apply(''); })
        }
      }
      .width('100%')

      Text(tr(
        '约 1 秒生效，不读取手机的真实位置。上网走手机网络，应用仍可能按 IP 判断大致城市。',
        'Takes effect in about a second. The phone\'s real position is never read. Apps go online through the phone, so they may still guess the city from the IP address.',
        this.appLang))
        .fontSize(FontSize.MICRO)
        .fontColor($r('sys.color.font_tertiary'))
    }
    .width('100%')
    .padding(Spacing.LG)
    .borderRadius(Radius.CARD)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({ width: 0.6, color: $r('sys.color.comp_divider') })
    .alignItems(HorizontalAlign.Start)
  }
}
