import type {
  AudioConfig,
  BitratePreset,
  BridgeState,
  CameraConfig,
  CameraResKey,
  DisplayConfig,
  DisplayPreset,
  DisplayScaleMode,
  GlobalState,
  NegotiatedCapabilities,
  ServiceKind,
  ServiceState,
  ThermalStatus,
} from '../types';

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

export interface RustServiceStatus {
  state: string;
  last_error: string | null;
}

export interface RustBridgeUiSnapshot {
  session: {
    session_id: number;
    global_state: string;
    display: RustServiceStatus;
    camera: RustServiceStatus;
    microphone: RustServiceStatus;
    display_config: {
      preset: string;
      width: number;
      height: number;
      fps: number;
      bitrate_kbps: number;
      adaptive: boolean;
      scale_mode?: string;
    };
    camera_config: {
      lens: string;
      width: number;
      height: number;
      fps: number;
      bitrate_kbps: number;
      bitrate_preset: string;
      auto_quality: boolean;
      smooth_fps?: boolean;
      rotation_deg: number;
    };
    audio_config: {
      sample_rate_hz: number;
      channels: number;
      codec: string;
      gain_db: number;
      noise_suppression: boolean;
    };
    smart_thermal_mode: boolean;
    usb_only: boolean;
  };
  device_name: string;
  device_serial: string | null;
  transport: string;
  sas_code: string | null;
  capability_report: Record<string, unknown> | null;
  negotiated_display: Record<string, unknown> | null;
  negotiated_camera: Record<string, unknown> | null;
  negotiated_audio: Record<string, unknown> | null;
  audio_monitor_enabled: boolean;
  display_backend: string;
  camera_backend: string;
  audio_backend: string;
  telemetry: {
    timestamp_ms: number;
    display_fps: number;
    camera_fps: number;
    display_bitrate_kbps: number;
    camera_bitrate_kbps: number;
    audio_level_rms: number;
    audio_underruns: number;
    dropped_video_frames: number;
    usb_tx_kbps: number;
    usb_rx_kbps: number;
    rtt_ms: number;
    host_cpu_pct: number;
    host_mem_mb: number;
    battery_pct: number;
    battery_charging: boolean;
    thermal_status: string;
    thermal_tier: number;
  };
  avail_ram_mb: number;
  total_ram_mb: number;
  audio_max_gap_ms: number;
  thermal_action?: string | null;
  current_peer_trusted?: boolean;
  paired_peers?: Array<{
    device_id: string;
    display_name: string;
    pubkey_fingerprint_hex: string;
    authorized_at_unix_s: number;
  }>;
  event_log: string[];
}

const GLOBAL_MAP: Record<string, GlobalState> = {
  Disconnected: 'DISCONNECTED',
  Discovered: 'DISCOVERED',
  Authenticating: 'AUTHENTICATING',
  ConnectedIdle: 'CONNECTED_IDLE',
  ActivePartial: 'ACTIVE_PARTIAL',
  ActiveAll: 'ACTIVE_ALL',
  Recovering: 'RECOVERING',
  Disconnecting: 'DISCONNECTING',
};

const SVC_MAP: Record<string, ServiceState> = {
  Stopped: 'STOPPED',
  Starting: 'STARTING',
  Active: 'ACTIVE',
  Reconfiguring: 'RECONFIGURING',
  Error: 'ERROR',
};

const THERMAL_MAP: Record<string, ThermalStatus> = {
  None: 'NONE',
  Light: 'LIGHT',
  Moderate: 'MODERATE',
  Severe: 'SEVERE',
  Critical: 'CRITICAL',
  Emergency: 'EMERGENCY',
  Shutdown: 'SHUTDOWN',
};

function heightToCamKey(h: number): CameraResKey {
  if (h <= 360) return '360p';
  if (h <= 480) return '480p';
  if (h <= 720) return '720p';
  return '1080p';
}

function parseCapabilities(
  report: Record<string, unknown> | null,
  totalRamMb: number,
  availRamMb: number,
): NegotiatedCapabilities | null {
  if (!report) return null;
  const encoders = Array.isArray(report.video_encoders)
    ? (report.video_encoders as Array<Record<string, unknown>>)
    : [];
  const decoders = Array.isArray(report.video_decoders)
    ? (report.video_decoders as Array<Record<string, unknown>>)
    : [];
  const cameras = Array.isArray(report.cameras)
    ? (report.cameras as Array<Record<string, unknown>>)
    : [];
  const audio = (report.audio ?? {}) as Record<string, unknown>;

  const avcEncoders = encoders
    .filter((c) => c.mime === 'video/avc' && c.is_hardware_accelerated === true)
    .map((c) => String(c.name ?? 'hw-avc-enc'));
  const avcDecoders = decoders
    .filter((c) => c.mime === 'video/avc' && c.is_hardware_accelerated === true)
    .map((c) => String(c.name ?? 'hw-avc-dec'));

  const lenses = new Set<'Front' | 'Rear'>();
  const resSet = new Set<CameraResKey>();
  const fpsSet = new Set<number>();

  for (const cam of cameras) {
    if (cam.lens === 'Front' || cam.lens === 'Rear') {
      lenses.add(cam.lens);
    }
    const sizes = Array.isArray(cam.sizes) ? (cam.sizes as Array<Record<string, unknown>>) : [];
    for (const s of sizes) {
      const h = Number(s.visible_height ?? 0);
      if (h > 0) resSet.add(heightToCamKey(h));
      const fpsList = Array.isArray(s.supported_fps) ? s.supported_fps : [];
      for (const f of fpsList) {
        const nf = Number(f);
        if (nf === 15 || nf === 24 || nf === 30 || nf === 60) {
          fpsSet.add(nf);
        }
      }
    }
  }

  const micSampleRates = Array.isArray(audio.sample_rates_hz)
    ? (audio.sample_rates_hz as unknown[])
        .map((r) => Number(r))
        .filter((r) => r === 16000 || r === 44100 || r === 48000)
    : [48000];

  const orderedRes: CameraResKey[] = (['360p', '480p', '720p', '1080p'] as CameraResKey[]).filter(
    (k) => resSet.size === 0 || resSet.has(k),
  );
  const orderedFps = Array.from(fpsSet).sort((a, b) => a - b);

  return {
    rawJson: report,
    avcEncoders,
    avcDecoders,
    cameraLenses: lenses.size > 0 ? Array.from(lenses) : ['Rear', 'Front'],
    cameraResKeys: orderedRes,
    cameraFps: orderedFps.length > 0 ? orderedFps : [15, 24, 30],
    micSampleRates: micSampleRates.length > 0 ? micSampleRates : [48000],
    micStereoSupported: Boolean(audio.stereo_supported),
    totalRamMb: totalRamMb || Number(report.total_ram_mb ?? 0),
    availRamMb: availRamMb || Number(report.avail_ram_mb ?? 0),
    androidRelease: String(report.android_release ?? ''),
  };
}

export function mapRustSnapshotToState(snap: RustBridgeUiSnapshot): BridgeState {
  const globalState = GLOBAL_MAP[snap.session.global_state] ?? 'DISCONNECTED';
  const connected = globalState !== 'DISCONNECTED';
  const dc = snap.session.display_config;
  const cc = snap.session.camera_config;
  const ac = snap.session.audio_config;
  const validSampleRate =
    ac.sample_rate_hz === 16000 || ac.sample_rate_hz === 44100 || ac.sample_rate_hz === 48000
      ? ac.sample_rate_hz
      : 48000;
  const validRot =
    cc.rotation_deg === 90 || cc.rotation_deg === 180 || cc.rotation_deg === 270
      ? cc.rotation_deg
      : 0;

  return {
    hostAttached: true,
    globalState,
    device: {
      name: snap.device_name,
      transport:
        snap.transport === 'ADB_USB_PROTOTYPE'
          ? 'ADB_USB_PROTOTYPE'
          : snap.transport === 'USB_TETHERING'
            ? 'USB_TETHERING'
            : snap.transport === 'AOA_V2'
              ? 'AOA_V2'
              : 'UNCONNECTED',
      usbOnly: snap.session.usb_only,
      batteryPct: connected ? snap.telemetry.battery_pct : null,
      charging: connected ? snap.telemetry.battery_charging : null,
      capabilityVerified: snap.capability_report !== null,
    },
    sasCode: snap.sas_code,
    currentPeerTrusted: Boolean(snap.current_peer_trusted),
    pairedPeers: snap.paired_peers ?? [],
    thermalAction: snap.thermal_action ?? null,
    services: {
      display: {
        state: SVC_MAP[snap.session.display.state] ?? 'STOPPED',
        lastError: snap.session.display.last_error,
      },
      camera: {
        state: SVC_MAP[snap.session.camera.state] ?? 'STOPPED',
        lastError: snap.session.camera.last_error,
      },
      microphone: {
        state: SVC_MAP[snap.session.microphone.state] ?? 'STOPPED',
        lastError: snap.session.microphone.last_error,
      },
    },
    displayConfig: {
      preset: (dc.preset as DisplayPreset) || 'PowerSaver',
      width: dc.width,
      height: dc.height,
      fps: dc.fps,
      bitrateKbps: dc.bitrate_kbps,
      adaptive: dc.adaptive,
      scaleMode: (dc.scale_mode as DisplayScaleMode) || 'Smart',
    },
    cameraConfig: {
      lens: cc.lens === 'Front' ? 'Front' : 'Rear',
      resolution: heightToCamKey(cc.height),
      width: cc.width,
      height: cc.height,
      fps: cc.fps,
      bitrateKbps: cc.bitrate_kbps,
      bitratePreset: (cc.bitrate_preset as BitratePreset) || 'Balanced',
      autoQuality: cc.auto_quality,
      smoothFps: cc.smooth_fps ?? true,
      rotationDeg: validRot,
    },
    audioConfig: {
      sampleRateHz: validSampleRate,
      channels: ac.channels === 2 ? 2 : 1,
      codec: ac.codec === 'Opus' ? 'Opus' : 'PCM',
      gainDb: Math.round(ac.gain_db),
      noiseSuppression: ac.noise_suppression,
    },
    audioMonitorEnabled: snap.audio_monitor_enabled,
    displayBackend: snap.display_backend,
    cameraBackend: snap.camera_backend,
    audioBackend: snap.audio_backend,
    negotiatedDisplay: snap.negotiated_display,
    negotiatedCamera: snap.negotiated_camera,
    negotiatedAudio: snap.negotiated_audio,
    capabilities: parseCapabilities(snap.capability_report, snap.total_ram_mb, snap.avail_ram_mb),
    smartThermalMode: snap.session.smart_thermal_mode,
    telemetry: {
      displayFps: snap.telemetry.display_fps,
      cameraFps: snap.telemetry.camera_fps,
      displayBitrateKbps: snap.telemetry.display_bitrate_kbps,
      cameraBitrateKbps: snap.telemetry.camera_bitrate_kbps,
      audioLevelRms: snap.telemetry.audio_level_rms,
      audioUnderruns: snap.telemetry.audio_underruns,
      audioMaxGapMs: snap.audio_max_gap_ms,
      droppedFrames: snap.telemetry.dropped_video_frames,
      usbTxMbps: snap.telemetry.usb_tx_kbps / 1000,
      usbRxMbps: snap.telemetry.usb_rx_kbps / 1000,
      rttMs: snap.telemetry.rtt_ms,
      cpuPct: snap.telemetry.host_cpu_pct,
      memMb: snap.telemetry.host_mem_mb,
      gpuPct: 0,
      thermalStatus: THERMAL_MAP[snap.telemetry.thermal_status] ?? 'NONE',
      thermalTier: snap.telemetry.thermal_tier,
    },
    eventLog: snap.event_log ?? [],
  };
}

export function toRustServiceKind(kind: ServiceKind): 'Display' | 'Camera' | 'Microphone' {
  if (kind === 'display') return 'Display';
  if (kind === 'camera') return 'Camera';
  return 'Microphone';
}

export function toRustDisplayConfig(cfg: DisplayConfig) {
  return {
    preset: cfg.preset,
    width: cfg.width,
    height: cfg.height,
    fps: cfg.fps,
    bitrate_kbps: cfg.bitrateKbps,
    adaptive: cfg.adaptive,
    scale_mode: cfg.scaleMode,
  };
}

export function toRustCameraConfig(cfg: CameraConfig) {
  return {
    lens: cfg.lens,
    width: cfg.width,
    height: cfg.height,
    fps: cfg.fps,
    bitrate_kbps: cfg.bitrateKbps,
    bitrate_preset: cfg.bitratePreset,
    auto_quality: cfg.autoQuality,
    smooth_fps: cfg.smoothFps,
    rotation_deg: cfg.rotationDeg,
  };
}

export function toRustAudioConfig(cfg: AudioConfig) {
  return {
    sample_rate_hz: cfg.sampleRateHz,
    channels: cfg.channels,
    codec: cfg.codec === 'Opus' ? 'Opus' : 'PcmS16Le',
    gain_db: cfg.gainDb,
    noise_suppression: cfg.noiseSuppression,
  };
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
    sasCode: null,
    currentPeerTrusted: false,
    pairedPeers: [],
    thermalAction: null,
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
    audioMonitorEnabled: false,
    displayBackend: 'DXGI QSV Zero-Copy Mirror (IddCx build-only)',
    cameraBackend: 'MFCreateVirtualCamera (MobileBridge Camera)',
    audioBackend: 'SPSC Ring Bridge (mobridge_audio.sys build-only)',
    negotiatedDisplay: null,
    negotiatedCamera: null,
    negotiatedAudio: null,
    capabilities: null,
    smartThermalMode: true,
    telemetry: {
      displayFps: 0,
      cameraFps: 0,
      displayBitrateKbps: 0,
      cameraBitrateKbps: 0,
      audioLevelRms: 0,
      audioUnderruns: 0,
      audioMaxGapMs: 0,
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
    eventLog: [],
  };
}
