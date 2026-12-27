import { fileIo } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

const TAG: string = 'SvboxLocation';

export interface GeoPoint {
  lat: number;
  lon: number;
}

/** "latitude,longitude" in degrees; undefined when it is not a valid position. */
export function parseGeoPoint(text: string): GeoPoint | undefined {
  const parts: string[] = text.replace('，', ',').split(',').map((s: string): string => s.trim());
  if (parts.length !== 2 || !parts.every((s: string): boolean => /^[+-]?\d+(\.\d+)?$/.test(s))) return undefined;
  const lat: number = Number(parts[0]);
  const lon: number = Number(parts[1]);
  return Math.abs(lat) <= 90 && Math.abs(lon) <= 180 ? { lat: lat, lon: lon } : undefined;
}

// Read once a second by SvboxWmAgent (LOCATION_FILE there). Kept with the device's own data.
function locationDir(dataSubdir: string): string {
  const filesDir: string = AppStorage.get<string>('sandboxFilesDir') ?? '/data/storage/el2/base/haps/entry/files';
  return `${filesDir}/${dataSubdir}/data/local/tmp/svbox_wm`;
}

export function loadVirtualLocation(dataSubdir: string): string {
  const path: string = `${locationDir(dataSubdir)}/location.conf`;
  try {
    return fileIo.accessSync(path) ? fileIo.readTextSync(path).trim() : '';
  } catch (err) {
    hilog.warn(0x0000, TAG, 'load failed: %{public}s', String(err));
    return '';
  }
}

/** Takes effect in the running device within about a second. Undefined = apps get no position. */
export function saveVirtualLocation(dataSubdir: string, point: GeoPoint | undefined): boolean {
  const dir: string = locationDir(dataSubdir);
  try {
    if (!fileIo.accessSync(dir)) fileIo.mkdirSync(dir, true);
    // Replaced in one step, so the agent never reads half a line.
    const f: fileIo.File = fileIo.openSync(`${dir}/location.tmp`,
      fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
    try {
      if (point) fileIo.writeSync(f.fd, `${point.lat},${point.lon}\n`);
    } finally {
      fileIo.closeSync(f);
    }
    fileIo.renameSync(`${dir}/location.tmp`, `${dir}/location.conf`);
    return true;
  } catch (err) {
    hilog.warn(0x0000, TAG, 'save failed: %{public}s', String(err));
    return false;
  }
}
