import { common, wantAgent } from '@kit.AbilityKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { isPcDevice } from './DeviceProfile';
import { getAppBundleName } from './UserDirHelper';

const TAG: string = 'SvboxBgKeepAlive';

class BackgroundKeepAliveService {
  private active: boolean = false;
  private busy: boolean = false;
  private wanted: boolean = false;
  private blocked: boolean = false; // Refused or cancelled: ask again only when a window is opened
  private listening: boolean = false;
  private owner: common.UIAbilityContext | undefined = undefined; // The task ends with this ability
  private abilities: common.UIAbilityContext[] = [];

  async syncKeepAlive(ctx: common.UIAbilityContext | undefined, runningCount: number): Promise<void> {
    this.wanted = runningCount > 0;
    if (!ctx || this.busy) return;
    if (runningCount > 0 && !this.active && !this.blocked) {
      this.busy = true;
      try {
        this.listenForCancel();
        const wantInfo: wantAgent.WantAgentInfo = {
          wants: [{
            bundleName: getAppBundleName(),
            abilityName: 'EntryAbility',
          }],
          actionType: wantAgent.OperationType.START_ABILITY,
          requestCode: 1001,
          actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG],
        };
        const agent = await wantAgent.getWantAgent(wantInfo);
        const mode: backgroundTaskManager.BackgroundMode = isPcDevice()
          ? backgroundTaskManager.BackgroundMode.TASK_KEEPING
          : backgroundTaskManager.BackgroundMode.AUDIO_PLAYBACK;
        await backgroundTaskManager.startBackgroundRunning(ctx, mode, agent);
        this.active = true;
        this.owner = ctx;
        hilog.info(0x0000, TAG, 'startBackgroundRunning OK (mode=%{public}d, running=%{public}d)',
          mode, runningCount);
      } catch (err) {
        this.blocked = true;
        hilog.warn(0x0000, TAG, 'startBackgroundRunning skipped: %{public}s', String(err));
      } finally {
        this.busy = false;
      }
    } else if (runningCount === 0 && this.active) {
      this.busy = true;
      try {
        await backgroundTaskManager.stopBackgroundRunning(this.owner ?? ctx);
        this.active = false;
        this.owner = undefined;
        hilog.info(0x0000, TAG, 'stopBackgroundRunning OK');
      } catch (err) {
        hilog.warn(0x0000, TAG, 'stopBackgroundRunning warn: %{public}s', String(err));
      } finally {
        this.busy = false;
      }
    }
  }

  // Without this the app would believe that it is still protected after the system ended the task.
  private listenForCancel(): void {
    if (this.listening) return;
    try {
      backgroundTaskManager.on('continuousTaskCancel', (info: backgroundTaskManager.ContinuousTaskCancelInfo) => {
        hilog.warn(0x0000, TAG, 'background task cancelled, reason=%{public}d', info.reason);
        this.active = false;
        this.owner = undefined;
        this.blocked = true;
      });
      this.listening = true;
    } catch (err) {
      hilog.warn(0x0000, TAG, 'cancel listener unavailable: %{public}s', String(err));
    }
  }

  onAbilityCreate(ctx: common.UIAbilityContext): void {
    if (this.abilities.indexOf(ctx) < 0) this.abilities.push(ctx);
  }

  onAbilityForeground(): void {
    this.blocked = false;
  }

  /** Call when an ability is destroyed: another live one takes the task over. */
  onAbilityDestroy(ctx: common.UIAbilityContext): void {
    this.abilities = this.abilities.filter((c: common.UIAbilityContext) => c !== ctx);
    if (this.owner !== ctx) return;
    this.active = false;
    this.owner = undefined;
    if (this.wanted && this.abilities.length > 0) {
      this.syncKeepAlive(this.abilities[0], 1);
    }
  }

  isActive(): boolean {
    return this.active;
  }
}

export const backgroundKeepAlive: BackgroundKeepAliveService = new BackgroundKeepAliveService();
