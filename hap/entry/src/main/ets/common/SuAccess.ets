import { hilog } from '@kit.PerformanceAnalysisKit';
import native from 'libentry.so';
import { tr } from './I18n';

const TAG: string = 'SvboxSuAccess';

// Longer than the broker's 30 s prompt timeout: by then an unanswered dialog
// (or one whose window was closed) no longer stands for a live request.
const DIALOG_STALE_MS: number = 35000;

export interface SuPending {
  id: number;
  uid: number;
  toUid: number;
  pkg: string;
  cmd: string;
}

export interface SuPolicy {
  uid: number;
  pkg: string;
  allow: boolean;
  time: number;
}

export interface SuLogEntry {
  time: number;
  uid: number;
  pkg: string;
  cmd: string;
  allow: boolean;
  reason: string;
}

export interface SuState {
  ok: boolean;
  pending: SuPending[];
  policies: SuPolicy[];
  log: SuLogEntry[];
}

interface SuResult {
  ok: boolean;
  error?: string;
  remembered?: boolean;
}

export function suAppLabel(pkg: string, uid: number): string {
  return pkg.length > 0 ? pkg : `UID ${uid}`;
}

class SuAccessService {
  private dialogUntilMs: number = 0;

  getState(instanceId: string): SuState | undefined {
    try {
      const st: SuState = JSON.parse(native.daemonSuCtl(instanceId, 'state')) as SuState;
      return st.ok ? st : undefined;
    } catch (err) {
      hilog.warn(0x0000, TAG, 'state failed: %{public}s', String(err));
      return undefined;
    }
  }

  setPolicy(instanceId: string, uid: number, action: 'allow' | 'deny' | 'forget'): boolean {
    return this.run(instanceId, `policy ${uid} ${action}`).ok;
  }

  /**
   * Called by visible pages with the pending count from their regular status
   * poll. Shows at most one authorization dialog across all windows.
   */
  onStatus(instanceId: string, pendingCount: number, ui: UIContext): void {
    if (pendingCount <= 0 || Date.now() < this.dialogUntilMs) return;
    const st: SuState | undefined = this.getState(instanceId);
    if (!st || st.pending.length === 0) return;
    const req: SuPending = st.pending[0];
    this.dialogUntilMs = Date.now() + DIALOG_STALE_MS;
    const app: string = suAppLabel(req.pkg, req.uid);
    const target: string = req.toUid === 0 ? 'root' : `UID ${req.toUid}`;
    const what: string = req.cmd.length > 0
      ? tr(`执行命令：${req.cmd}`, `Command: ${req.cmd}`)
      : tr('打开交互式终端', 'Interactive shell');
    try {
      ui.showAlertDialog({
        title: tr('ROOT 权限请求', 'Root Access Request'),
        message: tr(
          `「${app}」（UID ${req.uid}）请求以 ${target} 身份运行。\n${what}\n\n允许后，它可以读取和修改这台 Android 设备内的所有数据，包括其他应用的数据。30 秒内未处理将自动拒绝。`,
          `"${app}" (UID ${req.uid}) wants to run as ${target}.\n${what}\n\nIf allowed, it can read and change everything inside this Android device, including other apps' data. Denied automatically after 30 seconds.`
        ),
        autoCancel: false,
        cancel: () => { this.answer(instanceId, req.id, 'deny once', ui); },
        buttons: [
          {
            value: tr('拒绝', 'Deny'),
            action: () => { this.answer(instanceId, req.id, 'deny once', ui); }
          },
          {
            value: tr('仅本次允许', 'Allow Once'),
            action: () => { this.answer(instanceId, req.id, 'allow once', ui); }
          },
          {
            value: tr('始终允许', 'Always Allow'),
            action: () => { this.answer(instanceId, req.id, 'allow always', ui); }
          }
        ]
      });
    } catch (err) {
      this.dialogUntilMs = 0;
      hilog.warn(0x0000, TAG, 'dialog failed: %{public}s', String(err));
    }
  }

  private answer(instanceId: string, id: number, choice: string, ui: UIContext): void {
    this.dialogUntilMs = 0;
    const res: SuResult = this.run(instanceId, `decide ${id} ${choice}`);
    let msg: string = '';
    if (!res.ok) {
      msg = tr('该请求已失效，请在应用中重试', 'This request has expired, please retry in the app');
    } else if (choice.endsWith('always') && res.remembered !== true) {
      msg = tr('已允许本次，但未能保存为始终允许', 'Allowed this time, but the choice could not be saved');
    }
    if (msg.length === 0) return;
    try {
      ui.getPromptAction().showToast({ message: msg, duration: 2500 });
    } catch (_e) {
    }
  }

  private run(instanceId: string, command: string): SuResult {
    try {
      return JSON.parse(native.daemonSuCtl(instanceId, command)) as SuResult;
    } catch (err) {
      hilog.warn(0x0000, TAG, 'suCtl failed: %{public}s', String(err));
      return { ok: false, error: 'ipc' };
    }
  }
}

export const suAccess: SuAccessService = new SuAccessService();
