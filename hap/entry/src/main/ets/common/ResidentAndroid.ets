import { hilog } from '@kit.PerformanceAnalysisKit';
import { DeviceInstance, GlobalSettings, instanceManager } from '../model/InstanceModel';
import { daemonClient } from './DaemonClient';
import { getDeviceFormFactor, getHostCapability, isPcDevice } from './DeviceProfile';
import { imageManager } from './ImageManager';
import { checkPhoneRuntimeInstalled } from './PhoneRuntimeHelper';

const TAG: string = 'SvboxResident';
const MAX_PARKED: number = 4; // Each parked window holds one of the 8 Android displays

/** Phones and tablets: Android starts along with SVBox and stays ready for the app icons. */
export function isResidentEnabled(filesDir: string): boolean {
  if (isPcDevice()) return false;
  try {
    return instanceManager.getGlobalSettings(filesDir).residentAndroid !== false;
  } catch (_e) {
    return false;
  }
}

/** Boots Android without any page. Does nothing when it is off, already up or not installed yet. */
export async function prestartAndroid(filesDir: string, tempDir: string): Promise<void> {
  if (!isResidentEnabled(filesDir)) return;
  try {
    getHostCapability(filesDir);
    const gs: GlobalSettings = instanceManager.getGlobalSettings(filesDir);
    const inst: DeviceInstance | undefined = gs.fusionDeviceId.length > 0
      ? instanceManager.getById(filesDir, gs.fusionDeviceId) : undefined;
    if (!inst || daemonClient.listRunning().length > 0 || daemonClient.isStarting(inst.id)) return;
    if (!imageManager.isBaseImageInstalledSync(inst.baseImageId, filesDir, '')) return;
    if (getDeviceFormFactor() === 'phone' && !checkPhoneRuntimeInstalled().installed) return;
    hilog.info(0x0000, TAG, 'starting Android in the background: %{public}s', inst.id);
    await daemonClient.startForInstance(inst, tempDir, '', '', 'full');
  } catch (e) {
    hilog.warn(0x0000, TAG, 'background start failed: %{public}s', String(e));
  }
}

const parked: Set<string> = new Set<string>();

/** An exited app keeps its window in the background: it holds the process and reopens at once. */
export function parkWindow(token: string): boolean {
  if (!parked.has(token) && parked.size >= MAX_PARKED) return false;
  parked.add(token);
  return true;
}

export function unparkWindow(token: string): void {
  parked.delete(token);
}
