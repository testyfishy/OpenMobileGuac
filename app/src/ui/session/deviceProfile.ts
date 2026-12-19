/**
 * Per-device session default profiles (v2.1): automatically tailors out-of-the-box ergonomics
 * for iPhone Duo vs iPad Air 13"/tablets vs standard phones, while letting any explicit user
 * preference (global, per-server, or per-connection) override seamlessly.
 */

import type { Size } from '../../session/viewport/Viewport.ts';
import { classifyFormFactor, type DuoScreenKind } from './deviceShape.ts';
import type { SessionSettingsPatch } from '../settings/settingsModel.ts';

export type DeviceProfileKind = 'duo' | 'tablet' | 'phone';

export function classifyDeviceProfile(
  win: Size,
  nativeDuo: DuoScreenKind = 'unknown',
): DeviceProfileKind {
  const form = classifyFormFactor(win, nativeDuo);
  if (form === 'duo-outer' || form === 'duo-inner') return 'duo';
  return form === 'tablet' ? 'tablet' : 'phone';
}

export function deviceProfileDefaults(profile: DeviceProfileKind): SessionSettingsPatch {
  switch (profile) {
    case 'duo':
      return {
        pointerMode: 'trackpad',
        quality: 'fast',
        splitLayout: 'auto',
      };
    case 'tablet':
      return {
        pointerMode: 'direct',
        commandKey: 'auto',
        tabletRails: 'auto',
        tabletKeyboardLayout: 'fit',
      };
    case 'phone':
      return {
        pointerMode: 'direct',
        quality: 'fast',
      };
  }
}
