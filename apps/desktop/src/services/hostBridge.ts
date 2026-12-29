import type { BridgeState } from '../types';

declare global {
  interface Window {
    __TAURI_INTERNALS__?: {
      invoke: <T>(cmd: string, args?: Record<string, unknown>) => Promise<T>;
    };
  }
}

export function isTauriHostAttached(): boolean {
  return typeof window !== 'undefined' && typeof window.__TAURI_INTERNALS__?.invoke === 'function';
}

export async function invokeHost<T>(cmd: string, args?: Record<string, unknown>): Promise<T | null> {
  if (!isTauriHostAttached()) return null;
  return window.__TAURI_INTERNALS__!.invoke<T>(cmd, args);
}

export function createInitialState(): BridgeState {
  return {
    hostAttached: isTauriHostAttached(),
    globalState: 'DISCONNECTED',
    device: {
      name: 'No phone connected',
      transport: 'UNCONNECTED',
      usbOnly: true,
      batteryPct: null,
      charging: null,
      capabilityVerified: false,
    },
    services: {
      display: { state: 'STOPPED', lastError: null },
      camera: { state: 'STOPPED', lastError: null },
      microphone: { state: 'STOPPED', lastError: null },
    },
    displayConfig: {
      preset: 'PowerSaver',
      width: 1280,
      height: 720,
      fps: 30,
      bitrateKbps: 2000,
      adaptive: true,
      scaleMode: 'Smart',
    },
    cameraConfig: {
      lens: 'Rear',
      resolution: '480p',
      width: 854,
      height: 480,
      fps: 30,
      bitrateKbps: 900,
      bitratePreset: 'Balanced',
      autoQuality: true,
      smoothFps: true,
      rotationDeg: 0,
    },
    audioConfig: {
      sampleRateHz: 48000,
      channels: 1,
      codec: 'PCM',
      gainDb: 0,
      noiseSuppression: false,
    },
    smartThermalMode: true,
    telemetry: {
      displayFps: 0,
      cameraFps: 0,
      displayBitrateKbps: 0,
      cameraBitrateKbps: 0,
      audioLevelRms: 0,
      audioUnderruns: 0,
      droppedFrames: 0,
      usbTxMbps: 0,
      usbRxMbps: 0,
      rttMs: 0,
      cpuPct: 0,
      memMb: 0,
      gpuPct: 0,
      thermalStatus: 'NONE',
      thermalTier: 0,
    },
  };
}
