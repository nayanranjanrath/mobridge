export type ServiceKind = 'display' | 'camera' | 'microphone';

export type GlobalState =
  | 'DISCONNECTED'
  | 'DISCOVERED'
  | 'AUTHENTICATING'
  | 'CONNECTED_IDLE'
  | 'ACTIVE_PARTIAL'
  | 'ACTIVE_ALL'
  | 'RECOVERING'
  | 'DISCONNECTING';

export type ServiceState = 'STOPPED' | 'STARTING' | 'ACTIVE' | 'RECONFIGURING' | 'ERROR';

export type CameraResKey = '360p' | '480p' | '720p' | '1080p';
export type BitratePreset = 'Auto' | 'Low' | 'Balanced' | 'High';
export type DisplayPreset = 'PowerSaver' | 'Balanced' | 'Smooth' | 'Custom';
export type AudioCodec = 'PCM' | 'Opus';
export type ThermalStatus =
  | 'NONE'
  | 'LIGHT'
  | 'MODERATE'
  | 'SEVERE'
  | 'CRITICAL'
  | 'EMERGENCY'
  | 'SHUTDOWN';

export type DisplayScaleMode = 'Smart' | 'Full' | 'Fit';

export interface DisplayConfig {
  preset: DisplayPreset;
  width: number;
  height: number;
  fps: number;
  bitrateKbps: number;
  adaptive: boolean;
  scaleMode: DisplayScaleMode;
}

export interface CameraConfig {
  lens: 'Rear' | 'Front';
  resolution: CameraResKey;
  width: number;
  height: number;
  fps: number;
  bitrateKbps: number;
  bitratePreset: BitratePreset;
  autoQuality: boolean;
  smoothFps: boolean;
  rotationDeg: 0 | 90 | 180 | 270;
}

export interface AudioConfig {
  sampleRateHz: 16000 | 44100 | 48000;
  channels: 1 | 2;
  codec: AudioCodec;
  gainDb: number;
  noiseSuppression: boolean;
}

export interface ServiceStatus {
  state: ServiceState;
  lastError: string | null;
}

export interface DeviceInfo {
  name: string;
  transport: 'ADB_USB_PROTOTYPE' | 'USB_TETHERING' | 'AOA_V2' | 'UNCONNECTED';
  usbOnly: boolean;
  batteryPct: number | null;
  charging: boolean | null;
  capabilityVerified: boolean;
}

export interface TelemetryData {
  displayFps: number;
  cameraFps: number;
  displayBitrateKbps: number;
  cameraBitrateKbps: number;
  audioLevelRms: number;
  audioUnderruns: number;
  audioMaxGapMs: number;
  droppedFrames: number;
  usbTxMbps: number;
  usbRxMbps: number;
  rttMs: number;
  cpuPct: number;
  memMb: number;
  gpuPct: number;
  thermalStatus: ThermalStatus;
  thermalTier: number;
}

export interface DiscoveredDevice {
  serial: string;
  state: string;
  model: string;
  transport: string;
}

export interface NegotiatedCapabilities {
  rawJson: Record<string, unknown> | null;
  avcEncoders: string[];
  avcDecoders: string[];
  cameraLenses: Array<'Front' | 'Rear'>;
  cameraResKeys: CameraResKey[];
  cameraFps: number[];
  micSampleRates: number[];
  micStereoSupported: boolean;
  totalRamMb: number;
  availRamMb: number;
  androidRelease: string;
}

export interface PairedPeer {
  device_id: string;
  display_name: string;
  pubkey_fingerprint_hex: string;
  authorized_at_unix_s: number;
}

export interface BridgeState {
  hostAttached: boolean;
  globalState: GlobalState;
  device: DeviceInfo;
  sasCode: string | null;
  currentPeerTrusted: boolean;
  pairedPeers: PairedPeer[];
  thermalAction: string | null;
  services: Record<ServiceKind, ServiceStatus>;
  displayConfig: DisplayConfig;
  cameraConfig: CameraConfig;
  audioConfig: AudioConfig;
  audioMonitorEnabled: boolean;
  displayBackend: string;
  cameraBackend: string;
  audioBackend: string;
  negotiatedDisplay: Record<string, unknown> | null;
  negotiatedCamera: Record<string, unknown> | null;
  negotiatedAudio: Record<string, unknown> | null;
  capabilities: NegotiatedCapabilities | null;
  smartThermalMode: boolean;
  telemetry: TelemetryData;
  eventLog: string[];
}

export const CAMERA_RESOLUTIONS: Record<
  CameraResKey,
  { width: number; height: number; minKbps: number; balancedKbps: number; maxKbps: number }
> = {
  '360p': { width: 640, height: 360, minKbps: 300, balancedKbps: 550, maxKbps: 800 },
  '480p': { width: 854, height: 480, minKbps: 500, balancedKbps: 900, maxKbps: 1200 },
  '720p': { width: 1280, height: 720, minKbps: 1000, balancedKbps: 2000, maxKbps: 3000 },
  '1080p': { width: 1920, height: 1080, minKbps: 2000, balancedKbps: 4000, maxKbps: 6000 },
};

export const DISPLAY_PRESETS: Record<
  Exclude<DisplayPreset, 'Custom'>,
  { label: string; width: number; height: number; fps: number; bitrateKbps: number }
> = {
  PowerSaver: { label: 'Power Saver (720p30)', width: 1280, height: 720, fps: 30, bitrateKbps: 2000 },
  Balanced: { label: 'Balanced (1080p30)', width: 1920, height: 1080, fps: 30, bitrateKbps: 4000 },
  Smooth: { label: 'Smooth (1080p60)', width: 1920, height: 1080, fps: 60, bitrateKbps: 8000 },
};

export const SUPPORTED_CAMERA_FPS = [15, 24, 30, 60] as const;

export function computeGlobalState(
  connected: boolean,
  services: Record<ServiceKind, ServiceStatus>,
): GlobalState {
  if (!connected) return 'DISCONNECTED';
  const activeCount =
    (services.display.state === 'ACTIVE' ? 1 : 0) +
    (services.camera.state === 'ACTIVE' ? 1 : 0) +
    (services.microphone.state === 'ACTIVE' ? 1 : 0);
  if (activeCount === 0) return 'CONNECTED_IDLE';
  if (activeCount === 3) return 'ACTIVE_ALL';
  return 'ACTIVE_PARTIAL';
}

export function describeActiveMode(services: Record<ServiceKind, ServiceStatus>): string {
  const d = services.display.state === 'ACTIVE';
  const c = services.camera.state === 'ACTIVE';
  const m = services.microphone.state === 'ACTIVE';
  if (d && c && m) return 'All at once';
  if (d && c) return 'Display + camera';
  if (d && m) return 'Display + microphone';
  if (c && m) return 'Camera + microphone';
  if (d) return 'Display only';
  if (c) return 'Camera only';
  if (m) return 'Microphone only';
  return 'Idle';
}
