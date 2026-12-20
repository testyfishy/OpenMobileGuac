import { Capacitor, registerPlugin, type PluginListenerHandle } from '@capacitor/core';

/**
 * On-device local speech dictation plugin (`OmgDictation`), implemented natively in
 * `app/plugins/omg-pinned-tls` on iOS (Apple On-Device `SFSpeechRecognizer` + opt-in
 * FluidAudio / Hex Parakeet TDT v3 CoreML Neural Engine) and Android (on-device
 * `SpeechRecognizer`). Zero audio is sent to third-party servers.
 */

export type DictationEngine = 'apple' | 'parakeet' | 'android' | 'web';

export type DictationState = 'idle' | 'starting' | 'listening' | 'finalizing';

export type DictationPermission = 'granted' | 'denied' | 'prompt' | 'restricted' | 'unsupported';

export type DictationModelPhase = 'listing' | 'downloading' | 'compiling' | 'ready';

export interface DictationStatus {
  readonly supported: boolean;
  readonly platform: 'ios' | 'android' | 'web';
  readonly engines: readonly DictationEngine[];
  readonly defaultEngine: DictationEngine;
  readonly activeEngine?: DictationEngine;
  readonly state: DictationState;
  readonly microphonePermission: DictationPermission;
  readonly speechPermission: DictationPermission;
  readonly parakeetSupported: boolean;
  readonly parakeetDownloaded: boolean;
  readonly parakeetDownloading: boolean;
  readonly parakeetProgress: number;
  readonly parakeetPhase?: DictationModelPhase;
  readonly parakeetSizeMb?: number;
}

export interface DictationStartOptions {
  readonly engine: DictationEngine;
  readonly locale?: string;
}

export type DictationEvent =
  | {
      readonly type: 'partial';
      readonly engine: DictationEngine;
      /** Monotonic native segment counter so JS never guesses whether a rollover/reset occurred. */
      readonly segmentId?: number;
      /** Cumulative confirmed/stable text across the active dictation session. */
      readonly confirmed: string;
      /** Live mutable tail still being refined by the recognizer. */
      readonly volatile: string;
      /** Combined full session text (confirmed + volatile). */
      readonly fullText: string;
      readonly isFinal?: boolean;
    }
  | {
      readonly type: 'final';
      readonly engine: DictationEngine;
      readonly text: string;
    }
  | {
      readonly type: 'level';
      /** Normalized microphone RMS energy in [0, 1]. */
      readonly rms: number;
    }
  | {
      readonly type: 'state';
      readonly state: DictationState;
      readonly engine?: DictationEngine;
    }
  | {
      readonly type: 'downloadProgress';
      readonly engine: 'parakeet';
      /** Monotonic fraction in [0, 1]. */
      readonly progress: number;
      readonly phase: DictationModelPhase;
    }
  | {
      readonly type: 'modelState';
      readonly engine: 'parakeet';
      readonly downloaded: boolean;
      readonly downloading: boolean;
      readonly sizeMb?: number;
    }
  | {
      readonly type: 'error';
      readonly code: string;
      readonly message: string;
      readonly recoverable?: boolean;
    };

export interface OmgDictationPlugin {
  getStatus(): Promise<DictationStatus>;
  requestPermissions(options?: { engine?: DictationEngine }): Promise<{
    microphone: DictationPermission;
    speech: DictationPermission;
  }>;
  prepareModel(options: { engine: 'parakeet' }): Promise<DictationStatus>;
  deleteModel(options: { engine: 'parakeet' }): Promise<DictationStatus>;
  start(options: DictationStartOptions): Promise<{ started: boolean; engine: DictationEngine }>;
  stop(): Promise<{ text: string }>;
  cancel(): Promise<void>;
  addListener(
    eventName: 'dictation',
    listenerFunc: (event: DictationEvent) => void,
  ): Promise<PluginListenerHandle>;
}

const nativePlugin = registerPlugin<OmgDictationPlugin>('OmgDictation');

/** True when running inside Capacitor iOS or Android where `OmgDictation` is registered. */
export function hasNativeDictation(): boolean {
  return Capacitor.isNativePlatform() && Capacitor.isPluginAvailable('OmgDictation');
}

/** Returns the Capacitor `OmgDictation` plugin proxy (only callable when `hasNativeDictation()` is true). */
export function getNativeDictationPlugin(): OmgDictationPlugin {
  return nativePlugin;
}
