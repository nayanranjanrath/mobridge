import { useEffect, useMemo, useState } from 'react';
import {
  CAMERA_RESOLUTIONS,
  computeGlobalState,
  describeActiveMode,
  DISPLAY_PRESETS,
  SUPPORTED_CAMERA_FPS,
  type AudioCodec,
  type AudioConfig,
  type BitratePreset,
  type BridgeState,
  type CameraConfig,
  type CameraResKey,
  type DiscoveredDevice,
  type DisplayConfig,
  type DisplayPreset,
  type ServiceKind,
} from './types';
import {
  createInitialState,
  invokeHost,
  mapRustSnapshotToState,
  toRustAudioConfig,
  toRustCameraConfig,
  toRustDisplayConfig,
  toRustServiceKind,
  type RustBridgeUiSnapshot,
} from './services/hostBridge';

type Tab = 'overview' | 'display' | 'camera' | 'audio' | 'performance' | 'advanced';

export default function App() {
  const [state, setState] = useState<BridgeState>(() => createInitialState());
  const [tab, setTab] = useState<Tab>('overview');
  const [simConnected, setSimConnected] = useState(false);
  const [usbDevices, setUsbDevices] = useState<DiscoveredDevice[]>([]);
  const [busy, setBusy] = useState(false);
  const [bannerErr, setBannerErr] = useState<string | null>(null);

  const connected = state.hostAttached ? state.globalState !== 'DISCONNECTED' : simConnected;
  const activeMode = useMemo(() => describeActiveMode(state.services), [state.services]);

  const availableCamRes = state.capabilities?.cameraResKeys ?? (Object.keys(CAMERA_RESOLUTIONS) as CameraResKey[]);
  const availableCamFps = state.capabilities?.cameraFps ?? [...SUPPORTED_CAMERA_FPS];
  const availableCamLenses = state.capabilities?.cameraLenses ?? (['Rear', 'Front'] as const);
  const availableMicRates = state.capabilities?.micSampleRates ?? [16000, 44100, 48000];
  const stereoAllowed = state.capabilities ? state.capabilities.micStereoSupported : true;

  // Initial sync from Tauri 2 Rust host.
  useEffect(() => {
    if (!state.hostAttached) return;
    let cancelled = false;
    (async () => {
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('get_bridge_state');
        if (!cancelled && snap) {
          setState(mapRustSnapshotToState(snap));
        }
      } catch (e) {
        if (!cancelled) setBannerErr(String(e));
      }
    })();
    return () => {
      cancelled = true;
    };
  }, [state.hostAttached]);

  // Event-friendly telemetry refresh: ONLY polls while actively connected over USB.
  useEffect(() => {
    if (!state.hostAttached || !connected) return;
    const id = window.setInterval(async () => {
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('get_bridge_state');
        if (snap) setState(mapRustSnapshotToState(snap));
      } catch {
        // Keep last visible state on transient IPC jitter.
      }
    }, 600);
    return () => window.clearInterval(id);
  }, [state.hostAttached, connected]);

  async function refreshDevices() {
    if (!state.hostAttached) return;
    setBannerErr(null);
    try {
      const list = await invokeHost<DiscoveredDevice[]>('list_usb_devices');
      if (list) setUsbDevices(list);
    } catch (e) {
      setBannerErr(String(e));
    }
  }

  async function connectUsb(serial?: string) {
    if (!state.hostAttached) return;
    setBusy(true);
    setBannerErr(null);
    try {
      const snap = await invokeHost<RustBridgeUiSnapshot>('connect_usb', { serial: serial ?? null });
      if (snap) setState(mapRustSnapshotToState(snap));
    } catch (e) {
      setBannerErr(String(e));
    } finally {
      setBusy(false);
    }
  }

  async function toggleService(kind: ServiceKind) {
    if (!connected) return;
    const isOn =
      state.services[kind].state === 'ACTIVE' || state.services[kind].state === 'STARTING';
    if (state.hostAttached) {
      setBannerErr(null);
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('set_service', {
          kind: toRustServiceKind(kind),
          enabled: !isOn,
        });
        if (snap) setState(mapRustSnapshotToState(snap));
      } catch (e) {
        setBannerErr(String(e));
      }
      return;
    }
    setState((prev) => {
      const nextSvc = { ...prev.services };
      nextSvc[kind] = { state: isOn ? 'STOPPED' : 'ACTIVE', lastError: null };
      return {
        ...prev,
        services: nextSvc,
        globalState: computeGlobalState(true, nextSvc),
      };
    });
  }

  async function enableAll() {
    if (!connected) return;
    if (state.hostAttached) {
      setBannerErr(null);
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('enable_all');
        if (snap) setState(mapRustSnapshotToState(snap));
      } catch (e) {
        setBannerErr(String(e));
      }
      return;
    }
    setState((prev) => {
      const nextSvc = {
        display: { state: 'ACTIVE' as const, lastError: null },
        camera: { state: 'ACTIVE' as const, lastError: null },
        microphone: { state: 'ACTIVE' as const, lastError: null },
      };
      return {
        ...prev,
        services: nextSvc,
        globalState: computeGlobalState(true, nextSvc),
      };
    });
  }

  async function disableAll() {
    if (!connected) return;
    if (state.hostAttached) {
      setBannerErr(null);
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('disable_all');
        if (snap) setState(mapRustSnapshotToState(snap));
      } catch (e) {
        setBannerErr(String(e));
      }
      return;
    }
    setState((prev) => {
      const nextSvc = {
        display: { state: 'STOPPED' as const, lastError: null },
        camera: { state: 'STOPPED' as const, lastError: null },
        microphone: { state: 'STOPPED' as const, lastError: null },
      };
      return {
        ...prev,
        services: nextSvc,
        globalState: computeGlobalState(connected, nextSvc),
      };
    });
  }

  async function handleDisconnect() {
    setBannerErr(null);
    if (state.hostAttached) {
      setBusy(true);
      try {
        const snap = await invokeHost<RustBridgeUiSnapshot>('disconnect_usb');
        if (snap) setState(mapRustSnapshotToState(snap));
      } catch (e) {
        setBannerErr(String(e));
      } finally {
        setBusy(false);
      }
      return;
    }
    setSimConnected(false);
    setState((prev) => ({
      ...prev,
      globalState: 'DISCONNECTED',
      device: {
        ...prev.device,
        name: 'No phone connected',
        transport: 'UNCONNECTED',
        batteryPct: null,
        charging: null,
      },
      services: {
        display: { state: 'STOPPED', lastError: null },
        camera: { state: 'STOPPED', lastError: null },
        microphone: { state: 'STOPPED', lastError: null },
      },
    }));
  }

  function handleTogglePreviewPhone() {
    if (simConnected) {
      void handleDisconnect();
      return;
    }
    setSimConnected(true);
    setState((prev) => ({
      ...prev,
      globalState: 'CONNECTED_IDLE',
      device: {
        name: 'Android Device (UI Preview)',
        transport: 'ADB_USB_PROTOTYPE',
        usbOnly: true,
        batteryPct: null,
        charging: null,
        capabilityVerified: false,
      },
    }));
  }

  async function applyDisplayConfig(next: DisplayConfig) {
    setState((prev) => ({ ...prev, displayConfig: next }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('update_display_config', {
        config: toRustDisplayConfig(next),
      });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  async function applyCameraConfig(next: CameraConfig) {
    setState((prev) => ({ ...prev, cameraConfig: next }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('update_camera_config', {
        config: toRustCameraConfig(next),
      });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  async function applyAudioConfig(next: AudioConfig) {
    setState((prev) => ({ ...prev, audioConfig: next }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('update_audio_config', {
        config: toRustAudioConfig(next),
      });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  function setDisplayPreset(preset: DisplayPreset) {
    const base = state.displayConfig;
    if (preset === 'Custom') {
      void applyDisplayConfig({ ...base, preset });
      return;
    }
    const p = DISPLAY_PRESETS[preset];
    void applyDisplayConfig({
      ...base,
      preset,
      width: p.width,
      height: p.height,
      fps: p.fps,
      bitrateKbps: p.bitrateKbps,
    });
  }

  function setCameraResolution(resolution: CameraResKey) {
    const spec = CAMERA_RESOLUTIONS[resolution];
    void applyCameraConfig({
      ...state.cameraConfig,
      resolution,
      width: spec.width,
      height: spec.height,
      bitrateKbps: spec.balancedKbps,
    });
  }

  function setCameraBitratePreset(preset: BitratePreset) {
    const spec = CAMERA_RESOLUTIONS[state.cameraConfig.resolution];
    const nextKbps =
      preset === 'Low' ? spec.minKbps : preset === 'High' ? spec.maxKbps : spec.balancedKbps;
    void applyCameraConfig({
      ...state.cameraConfig,
      bitratePreset: preset,
      bitrateKbps: nextKbps,
      autoQuality: preset === 'Auto',
    });
  }

  async function toggleAudioMonitor(enabled: boolean) {
    setState((prev) => ({ ...prev, audioMonitorEnabled: enabled }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('set_audio_monitor', { enabled });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  async function toggleSmartThermal(enabled: boolean) {
    setState((prev) => ({ ...prev, smartThermalMode: enabled }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('set_smart_thermal_mode', { enabled });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  async function toggleUsbOnly(enabled: boolean) {
    setState((prev) => ({ ...prev, device: { ...prev.device, usbOnly: enabled } }));
    if (state.hostAttached) {
      const snap = await invokeHost<RustBridgeUiSnapshot>('set_usb_only', { enabled });
      if (snap) setState(mapRustSnapshotToState(snap));
    }
  }

  async function trustCurrentPeer() {
    if (!state.hostAttached) return;
    setBannerErr(null);
    try {
      const snap = await invokeHost<RustBridgeUiSnapshot>('trust_current_peer');
      if (snap) setState(mapRustSnapshotToState(snap));
    } catch (e) {
      setBannerErr(String(e));
    }
  }

  async function revokePairedPeer(deviceId: string) {
    if (!state.hostAttached) return;
    setBannerErr(null);
    try {
      const snap = await invokeHost<RustBridgeUiSnapshot>('revoke_paired_peer', {
        deviceId,
      });
      if (snap) setState(mapRustSnapshotToState(snap));
    } catch (e) {
      setBannerErr(String(e));
    }
  }

  const navItems: Array<{ id: Tab; label: string }> = [
    { id: 'overview', label: 'Overview' },
    { id: 'display', label: 'Display' },
    { id: 'camera', label: 'Camera' },
    { id: 'audio', label: 'Microphone' },
    { id: 'performance', label: 'Performance' },
    { id: 'advanced', label: 'Advanced' },
  ];

  return (
    <div className="app-shell">
      <aside className="sidebar">
        <div className="brand">
          <div className="brand-mark">MB</div>
          <div>
            <div className="brand-title">MoBridge</div>
            <div className="brand-sub">One USB · 3 Devices</div>
          </div>
        </div>

        <nav className="nav">
          {navItems.map((item) => (
            <button
              key={item.id}
              type="button"
              className={`nav-btn ${tab === item.id ? 'active' : ''}`}
              onClick={() => setTab(item.id)}
            >
              {item.label}
            </button>
          ))}
        </nav>

        <div className="sidebar-footer">
          <div className="pill-row">
            <span className={`dot ${state.hostAttached ? 'green' : 'amber'}`} />
            <span>{state.hostAttached ? 'Rust Host Active' : 'UI Preview Mode'}</span>
          </div>
          {state.sasCode && (
            <div className="muted-sm">
              Session SAS: <strong>{state.sasCode}</strong>
            </div>
          )}
          <div className="muted-sm">
            {state.device.usbOnly ? 'USB-Only Policy Enforced' : 'USB + Fallback'}
          </div>
        </div>
      </aside>

      <main className="main">
        <header className="topbar">
          <div>
            <h1>{state.device.name}</h1>
            <div className="meta-row">
              <span className={`badge ${connected ? 'badge-ok' : 'badge-idle'}`}>
                {state.globalState}
              </span>
              <span className="meta-item">
                Transport: <strong>{state.device.transport}</strong>
              </span>
              <span className="meta-item">
                Mode: <strong>{activeMode}</strong>
              </span>
              <span className="meta-item">
                Thermal: <strong>{state.telemetry.thermalStatus}</strong>
              </span>
              <span className="meta-item">
                Battery:{' '}
                <strong>
                  {state.device.batteryPct !== null
                    ? `${state.device.batteryPct}%${state.device.charging ? ' ⚡' : ''}`
                    : 'Unprobed'}
                </strong>
              </span>
            </div>
          </div>

          <div className="header-actions">
            {!state.hostAttached && (
              <button type="button" className="btn btn-ghost" onClick={handleTogglePreviewPhone}>
                {connected ? 'Detach Preview' : 'Simulate USB Phone'}
              </button>
            )}
            {state.hostAttached && !connected && (
              <>
                <button type="button" className="btn btn-ghost" onClick={refreshDevices} disabled={busy}>
                  Scan USB
                </button>
                <button
                  type="button"
                  className="btn btn-primary"
                  onClick={() => connectUsb()}
                  disabled={busy}
                >
                  {busy ? 'Connecting...' : 'Connect USB'}
                </button>
              </>
            )}
            <button
              type="button"
              className="btn btn-primary"
              disabled={!connected || busy}
              onClick={enableAll}
            >
              Enable All
            </button>
            <button
              type="button"
              className="btn btn-secondary"
              disabled={!connected || busy}
              onClick={disableAll}
            >
              Disable All
            </button>
            <button
              type="button"
              className="btn btn-danger"
              disabled={!connected || busy}
              onClick={handleDisconnect}
            >
              Disconnect
            </button>
          </div>
        </header>

        {!state.hostAttached && (
          <div className="notice">
            Running standalone UI preview — Rust host service is not attached. Launch via the
            MoBridge Tauri 2 desktop binary for live encrypted USB streaming.
          </div>
        )}

        {bannerErr && <div className="notice notice-err">{bannerErr}</div>}

        {connected && state.telemetry.thermalTier >= 2 && (
          <div className={`notice ${state.telemetry.thermalTier >= 5 ? 'notice-err' : ''}`}>
            <strong>Thermal Protection Active (T{state.telemetry.thermalTier} · {state.telemetry.thermalStatus}):</strong>{' '}
            {state.thermalAction ?? 'Automatically stepping down video load to protect device stability.'}{' '}
            Microphone continuity is prioritized whenever OS limits permit.
          </div>
        )}

        {state.hostAttached && !connected && usbDevices.length > 0 && (
          <div className="card">
            <div className="card-head">
              <h2>Detected USB Devices</h2>
            </div>
            <div className="btn-group">
              {usbDevices.map((d) => (
                <button
                  key={d.serial}
                  type="button"
                  className="btn btn-secondary"
                  disabled={d.state !== 'device' || busy}
                  onClick={() => connectUsb(d.serial)}
                >
                  {d.model} ({d.serial}) · {d.state}
                </button>
              ))}
            </div>
          </div>
        )}

        {tab === 'overview' && (
          <section className="grid-3">
            <article className="card">
              <div className="card-head">
                <h2>Extended Display</h2>
                <span className={`badge badge-svc ${state.services.display.state.toLowerCase()}`}>
                  {state.services.display.state}
                </span>
              </div>
              <p className="card-desc">
                {state.displayConfig.width}×{state.displayConfig.height} @ {state.displayConfig.fps}{' '}
                FPS · {(state.displayConfig.bitrateKbps / 1000).toFixed(1)} Mbps
              </p>
              <p className="muted-sm">{state.displayBackend}</p>
              {state.services.display.lastError && (
                <p className="err-text">{state.services.display.lastError}</p>
              )}
              <button
                type="button"
                className={`btn full ${state.services.display.state === 'ACTIVE' || state.services.display.state === 'STARTING' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('display')}
              >
                {state.services.display.state === 'ACTIVE' || state.services.display.state === 'STARTING'
                  ? 'Stop Display'
                  : 'Start Display'}
              </button>
            </article>

            <article className="card">
              <div className="card-head">
                <h2>Virtual Camera</h2>
                <span className={`badge badge-svc ${state.services.camera.state.toLowerCase()}`}>
                  {state.services.camera.state}
                </span>
              </div>
              <p className="card-desc">
                {state.cameraConfig.lens} · {state.cameraConfig.resolution} @{' '}
                {state.cameraConfig.fps} FPS · {(state.cameraConfig.bitrateKbps / 1000).toFixed(1)}{' '}
                Mbps
              </p>
              <p className="muted-sm">{state.cameraBackend}</p>
              {state.services.camera.lastError && (
                <p className="err-text">{state.services.camera.lastError}</p>
              )}
              <button
                type="button"
                className={`btn full ${state.services.camera.state === 'ACTIVE' || state.services.camera.state === 'STARTING' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('camera')}
              >
                {state.services.camera.state === 'ACTIVE' || state.services.camera.state === 'STARTING'
                  ? 'Stop Camera'
                  : 'Start Camera'}
              </button>
            </article>

            <article className="card">
              <div className="card-head">
                <h2>Virtual Microphone</h2>
                <span
                  className={`badge badge-svc ${state.services.microphone.state.toLowerCase()}`}
                >
                  {state.services.microphone.state}
                </span>
              </div>
              <p className="card-desc">
                {state.audioConfig.sampleRateHz / 1000} kHz ·{' '}
                {state.audioConfig.channels === 1 ? 'Mono' : 'Stereo'} · {state.audioConfig.codec}
              </p>
              <p className="muted-sm">{state.audioBackend}</p>
              {state.services.microphone.lastError && (
                <p className="err-text">{state.services.microphone.lastError}</p>
              )}
              <button
                type="button"
                className={`btn full ${state.services.microphone.state === 'ACTIVE' || state.services.microphone.state === 'STARTING' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('microphone')}
              >
                {state.services.microphone.state === 'ACTIVE' || state.services.microphone.state === 'STARTING'
                  ? 'Stop Microphone'
                  : 'Start Microphone'}
              </button>
            </article>

            <article className="card span-3">
              <div className="card-head">
                <h2>Smart Thermal Protection</h2>
                <label className="switch-label">
                  <input
                    type="checkbox"
                    checked={state.smartThermalMode}
                    onChange={(e) => void toggleSmartThermal(e.target.checked)}
                  />
                  <span>{state.smartThermalMode ? 'Automatic Mode' : 'Manual Mode'}</span>
                </label>
              </div>
              <p className="muted-sm">
                Driven by Android PowerManager Thermal API (`NONE → LIGHT → MODERATE → SEVERE →
                CRITICAL`). Emergency safeguards stay active even in Manual Mode. Microphone
                continuity is prioritized whenever video must step down.
              </p>
            </article>
          </section>
        )}

        {tab === 'display' && (
          <section className="card form-card">
            <h2>Display Quality (Independent of Camera)</h2>
            <p className="muted-sm">
              Current backend: <strong>{state.displayBackend}</strong> — live changes reconfigure
              only Display without interrupting Camera or Microphone.
            </p>
            <div className="field-row">
              <label>Profile</label>
              <div className="btn-group">
                {(['PowerSaver', 'Balanced', 'Smooth', 'Custom'] as DisplayPreset[]).map((p) => (
                  <button
                    key={p}
                    type="button"
                    className={`btn ${state.displayConfig.preset === p ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => setDisplayPreset(p)}
                  >
                    {p === 'Custom' ? 'Custom' : DISPLAY_PRESETS[p].label}
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Resolution (negotiated against phone HW decoder)</label>
              <div className="btn-group">
                {[
                  { label: '720p', width: 1280, height: 720 },
                  { label: '1080p', width: 1920, height: 1080 },
                ].map((opt) => (
                  <button
                    key={opt.label}
                    type="button"
                    className={`btn ${state.displayConfig.width === opt.width && state.displayConfig.height === opt.height ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      void applyDisplayConfig({
                        ...state.displayConfig,
                        preset: 'Custom',
                        width: opt.width,
                        height: opt.height,
                      })
                    }
                  >
                    {opt.label} ({opt.width}×{opt.height})
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Frame Rate</label>
              <div className="btn-group">
                {[30, 60].map((fps) => (
                  <button
                    key={fps}
                    type="button"
                    className={`btn ${state.displayConfig.fps === fps ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      void applyDisplayConfig({
                        ...state.displayConfig,
                        preset: 'Custom',
                        fps,
                      })
                    }
                  >
                    {fps} FPS
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Phone Screen Fill Mode (sync preference)</label>
              <div className="btn-group">
                {(['Smart', 'Full', 'Fit'] as const).map((mode) => (
                  <button
                    key={mode}
                    type="button"
                    className={`btn ${state.displayConfig.scaleMode === mode ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      void applyDisplayConfig({
                        ...state.displayConfig,
                        scaleMode: mode,
                      })
                    }
                  >
                    {mode}
                  </button>
                ))}
              </div>
            </div>
            {activeMode === 'Display only' && (
              <p className="muted-sm">
                Display-only mode active — camera &amp; mic are off, so you can raise resolution,
                FPS, and bitrate to the maximum your phone&apos;s hardware decoder supports.
              </p>
            )}
            <div className="field-row">
              <label>
                Target Bitrate ({(state.displayConfig.bitrateKbps / 1000).toFixed(1)} Mbps)
              </label>
              <input
                type="range"
                min={1000}
                max={12000}
                step={250}
                value={state.displayConfig.bitrateKbps}
                onChange={(e) =>
                  void applyDisplayConfig({
                    ...state.displayConfig,
                    preset: 'Custom',
                    bitrateKbps: Number(e.target.value),
                  })
                }
              />
            </div>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.displayConfig.adaptive}
                onChange={(e) =>
                  void applyDisplayConfig({
                    ...state.displayConfig,
                    adaptive: e.target.checked,
                  })
                }
              />
              <span>Adaptive bitrate &amp; FPS under USB congestion</span>
            </label>
          </section>
        )}

        {tab === 'camera' && (
          <section className="card form-card">
            <h2>Camera Quality (Independent of Display)</h2>
            <p className="muted-sm">
              {state.capabilities
                ? `Filtered to connected phone capabilities (${state.capabilities.avcEncoders.join(', ') || 'HW AVC'}).`
                : 'Showing universal defaults until a phone connects and sends CAP_REPORT.'}
            </p>
            <div className="field-row">
              <label>Lens</label>
              <div className="btn-group">
                {availableCamLenses.map((lens) => (
                  <button
                    key={lens}
                    type="button"
                    className={`btn ${state.cameraConfig.lens === lens ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => void applyCameraConfig({ ...state.cameraConfig, lens })}
                  >
                    {lens}
                  </button>
                ))}
              </div>
            </div>

            <div className="field-row">
              <label>Resolution (360p–1080p, padded/negotiated without silent crop)</label>
              <div className="btn-group">
                {availableCamRes.map((res) => (
                  <button
                    key={res}
                    type="button"
                    className={`btn ${state.cameraConfig.resolution === res ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => setCameraResolution(res)}
                  >
                    {res}
                  </button>
                ))}
              </div>
            </div>

            <div className="field-row">
              <label>Frame Rate (filtered to hardware support at runtime)</label>
              <div className="btn-group">
                {availableCamFps.map((fps) => (
                  <button
                    key={fps}
                    type="button"
                    className={`btn ${state.cameraConfig.fps === fps ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => void applyCameraConfig({ ...state.cameraConfig, fps })}
                  >
                    {fps} FPS
                  </button>
                ))}
              </div>
            </div>

            <div className="field-row">
              <label>
                Bitrate Profile ({(state.cameraConfig.bitrateKbps / 1000).toFixed(2)} Mbps)
              </label>
              <div className="btn-group">
                {(['Auto', 'Low', 'Balanced', 'High'] as BitratePreset[]).map((bp) => (
                  <button
                    key={bp}
                    type="button"
                    className={`btn ${state.cameraConfig.bitratePreset === bp ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => setCameraBitratePreset(bp)}
                  >
                    {bp}
                  </button>
                ))}
              </div>
            </div>

            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.cameraConfig.smoothFps}
                onChange={(e) =>
                  void applyCameraConfig({ ...state.cameraConfig, smoothFps: e.target.checked })
                }
              />
              <span>
                {state.cameraConfig.smoothFps
                  ? 'Smooth FPS locked (best motion, lower indoor exposure)'
                  : 'Low-Light flexible AE (brighter indoors, FPS may dip)'}
              </span>
            </label>
            <div className="field-row">
              <label>Orientation Metadata</label>
              <div className="btn-group">
                {([0, 90, 180, 270] as const).map((deg) => (
                  <button
                    key={deg}
                    type="button"
                    className={`btn ${state.cameraConfig.rotationDeg === deg ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      void applyCameraConfig({ ...state.cameraConfig, rotationDeg: deg })
                    }
                  >
                    {deg}°
                  </button>
                ))}
              </div>
            </div>
          </section>
        )}

        {tab === 'audio' && (
          <section className="card form-card">
            <h2>Microphone Settings</h2>
            <p className="muted-sm">
              Preferred architecture: integrated AudioRelay-style virtual microphone (`mobridge_audio.sys`
              built &amp; validated, <strong>not installed on this host</strong>). Enable local
              monitor below to audition live phone audio over your speakers/headphones.
            </p>
            <div className="field-row">
              <label>Codec</label>
              <div className="btn-group">
                {(['PCM', 'Opus'] as AudioCodec[]).map((codec) => (
                  <button
                    key={codec}
                    type="button"
                    className={`btn ${state.audioConfig.codec === codec ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => void applyAudioConfig({ ...state.audioConfig, codec })}
                  >
                    {codec === 'PCM' ? 'PCM s16le (Low CPU)' : 'Opus (Planned)'}
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Sample Rate (filtered to phone AudioRecord support)</label>
              <div className="btn-group">
                {availableMicRates.map((sr) => (
                  <button
                    key={sr}
                    type="button"
                    className={`btn ${state.audioConfig.sampleRateHz === sr ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      void applyAudioConfig({
                        ...state.audioConfig,
                        sampleRateHz: sr as 16000 | 44100 | 48000,
                      })
                    }
                  >
                    {sr / 1000} kHz
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Channels ({state.audioConfig.sampleRateHz / 1000} kHz)</label>
              <div className="btn-group">
                {([1, 2] as const).map((ch) => (
                  <button
                    key={ch}
                    type="button"
                    disabled={ch === 2 && !stereoAllowed}
                    className={`btn ${state.audioConfig.channels === ch ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() => void applyAudioConfig({ ...state.audioConfig, channels: ch })}
                  >
                    {ch === 1 ? 'Mono' : stereoAllowed ? 'Stereo' : 'Stereo (Unsupported)'}
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>
                Microphone Gain ({state.audioConfig.gainDb >= 0 ? '+' : ''}
                {state.audioConfig.gainDb} dB)
              </label>
              <input
                type="range"
                min={-12}
                max={12}
                step={1}
                value={state.audioConfig.gainDb}
                onChange={(e) =>
                  void applyAudioConfig({ ...state.audioConfig, gainDb: Number(e.target.value) })
                }
              />
            </div>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.audioMonitorEnabled}
                onChange={(e) => void toggleAudioMonitor(e.target.checked)}
              />
              <span>Local speaker/headphone monitor (dev-only WASAPI playback, not a virtual mic)</span>
            </label>
            <div className="field-row">
              {(() => {
                const rms = state.telemetry.audioLevelRms;
                const dbfs = rms > 1e-4 ? 20 * Math.log10(rms) : -96;
                const pct = Math.max(0, Math.min(100, ((dbfs + 60) / 60) * 100));
                return (
                  <>
                    <label>
                      Input Level ({rms > 1e-4 ? `${dbfs.toFixed(1)} dBFS` : 'Silence'})
                    </label>
                    <div className="meter">
                      <div className="meter-fill" style={{ width: `${pct.toFixed(1)}%` }} />
                    </div>
                  </>
                );
              })()}
            </div>
          </section>
        )}

        {tab === 'performance' && (
          <section className="grid-3">
            {[
              ['Display FPS', `${state.telemetry.displayFps.toFixed(1)}`],
              ['Camera FPS', `${state.telemetry.cameraFps.toFixed(1)}`],
              ['Display / Cam Bitrate', `${(state.telemetry.displayBitrateKbps / 1000).toFixed(2)} / ${(state.telemetry.cameraBitrateKbps / 1000).toFixed(2)} Mbps`],
              ['USB TX / RX', `${state.telemetry.usbTxMbps.toFixed(2)} / ${state.telemetry.usbRxMbps.toFixed(2)} Mbps`],
              ['Audio Max Gap', `${state.telemetry.audioMaxGapMs.toFixed(1)} ms`],
              ['Dropped Video Frames', `${state.telemetry.droppedFrames}`],
              ['Phone Free RAM', state.capabilities ? `${state.capabilities.availRamMb} / ${state.capabilities.totalRamMb} MB` : 'Unprobed'],
              ['Battery', state.device.batteryPct !== null ? `${state.device.batteryPct}%${state.device.charging ? ' (Charging)' : ''}` : 'Unprobed'],
              ['Thermal Tier', `T${state.telemetry.thermalTier} (${state.telemetry.thermalStatus})`],
            ].map(([label, val]) => (
              <div className="card stat-card" key={label}>
                <div className="muted-sm">{label}</div>
                <div className="stat-val">{val}</div>
              </div>
            ))}
          </section>
        )}

        {tab === 'advanced' && (
          <section className="card form-card">
            <h2>Advanced &amp; Diagnostics</h2>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.device.usbOnly}
                onChange={(e) => void toggleUsbOnly(e.target.checked)}
              />
              <span>Enforce USB-only transport (never fall back to Wi-Fi)</span>
            </label>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.audioConfig.noiseSuppression}
                onChange={(e) =>
                  void applyAudioConfig({
                    ...state.audioConfig,
                    noiseSuppression: e.target.checked,
                  })
                }
              />
              <span>Enable optional microphone noise suppression (uses extra phone CPU)</span>
            </label>
            <div className="muted-sm">
              Capability probe:{' '}
              <strong>
                {state.capabilities
                  ? `Verified (Android ${state.capabilities.androidRelease}, ${state.capabilities.avcEncoders.length} HW AVC enc, ${state.capabilities.avcDecoders.length} HW AVC dec)`
                  : 'Connect a phone via USB to probe runtime capabilities'}
              </strong>
            </div>
            {state.negotiatedDisplay && (
              <div className="muted-sm">
                Display ACK: <code>{JSON.stringify(state.negotiatedDisplay)}</code>
              </div>
            )}
            {state.negotiatedCamera && (
              <div className="muted-sm">
                Camera ACK: <code>{JSON.stringify(state.negotiatedCamera)}</code>
              </div>
            )}
            {state.negotiatedAudio && (
              <div className="muted-sm">
                Audio ACK: <code>{JSON.stringify(state.negotiatedAudio)}</code>
              </div>
            )}
            {state.eventLog.length > 0 && (
              <div className="log-box">
                {state.eventLog.map((line, i) => (
                  <div key={`${i}-${line}`}>{line}</div>
                ))}
              </div>
            )}
            <div className="field-row">
              <label>Security &amp; Paired Devices (Windows DPAPI Encrypted Store)</label>
              <p className="muted-sm">
                The 6-digit SAS verifies the ephemeral X25519 handshake out-of-band — it is never
                used as a key or password.
              </p>
              {connected && state.sasCode && (
                <div className="btn-group">
                  <span className="badge badge-ok">SAS: {state.sasCode}</span>
                  <button
                    type="button"
                    className={`btn ${state.currentPeerTrusted ? 'btn-secondary' : 'btn-primary'}`}
                    disabled={!state.hostAttached}
                    onClick={() => void trustCurrentPeer()}
                  >
                    {state.currentPeerTrusted ? 'Trusted & Pinned' : 'Trust & Remember'}
                  </button>
                </div>
              )}
              {state.pairedPeers.length === 0 ? (
                <div className="muted-sm">No paired phones pinned yet.</div>
              ) : (
                state.pairedPeers.map((p) => (
                  <div key={p.device_id} className="btn-group">
                    <span className="muted-sm">
                      <strong>{p.display_name}</strong> ({p.device_id}) · fp:{' '}
                      <code>{p.pubkey_fingerprint_hex.slice(0, 12)}</code>
                    </span>
                    <button
                      type="button"
                      className="btn btn-danger"
                      disabled={!state.hostAttached}
                      onClick={() => void revokePairedPeer(p.device_id)}
                    >
                      Revoke
                    </button>
                  </div>
                ))
              )}
            </div>
          </section>
        )}
      </main>
    </div>
  );
}
