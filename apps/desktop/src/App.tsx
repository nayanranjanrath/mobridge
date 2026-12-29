import { useMemo, useState } from 'react';
import {
  CAMERA_RESOLUTIONS,
  computeGlobalState,
  describeActiveMode,
  DISPLAY_PRESETS,
  SUPPORTED_CAMERA_FPS,
  type AudioCodec,
  type BitratePreset,
  type BridgeState,
  type CameraResKey,
  type DisplayPreset,
  type ServiceKind,
} from './types';
import { createInitialState, invokeHost } from './services/hostBridge';

type Tab = 'overview' | 'display' | 'camera' | 'audio' | 'performance' | 'advanced';

export default function App() {
  const [state, setState] = useState<BridgeState>(() => createInitialState());
  const [tab, setTab] = useState<Tab>('overview');
  const [simConnected, setSimConnected] = useState(false);

  const connected = state.hostAttached ? state.globalState !== 'DISCONNECTED' : simConnected;
  const activeMode = useMemo(() => describeActiveMode(state.services), [state.services]);

  async function toggleService(kind: ServiceKind) {
    if (!connected) return;
    if (state.hostAttached) {
      await invokeHost('toggle_service', { kind });
    }
    setState((prev) => {
      const nextSvc = { ...prev.services };
      const isOn = nextSvc[kind].state === 'ACTIVE' || nextSvc[kind].state === 'STARTING';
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
      await invokeHost('enable_all');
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
    if (state.hostAttached) {
      await invokeHost('disable_all');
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

  function handleDisconnect() {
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
      handleDisconnect();
      return;
    }
    setSimConnected(true);
    setState((prev) => ({
      ...prev,
      globalState: 'CONNECTED_IDLE',
      device: {
        name: 'TECNO Spark 10 5G (UI Preview)',
        transport: 'ADB_USB_PROTOTYPE',
        usbOnly: true,
        batteryPct: null,
        charging: null,
        capabilityVerified: false,
      },
    }));
  }

  function setDisplayPreset(preset: DisplayPreset) {
    setState((prev) => {
      if (preset === 'Custom') {
        return { ...prev, displayConfig: { ...prev.displayConfig, preset } };
      }
      const p = DISPLAY_PRESETS[preset];
      return {
        ...prev,
        displayConfig: {
          ...prev.displayConfig,
          preset,
          width: p.width,
          height: p.height,
          fps: p.fps,
          bitrateKbps: p.bitrateKbps,
        },
      };
    });
  }

  function setCameraResolution(resolution: CameraResKey) {
    const spec = CAMERA_RESOLUTIONS[resolution];
    setState((prev) => ({
      ...prev,
      cameraConfig: {
        ...prev.cameraConfig,
        resolution,
        width: spec.width,
        height: spec.height,
        bitrateKbps: spec.balancedKbps,
      },
    }));
  }

  function setCameraBitratePreset(preset: BitratePreset) {
    setState((prev) => {
      const spec = CAMERA_RESOLUTIONS[prev.cameraConfig.resolution];
      const nextKbps =
        preset === 'Low'
          ? spec.minKbps
          : preset === 'High'
            ? spec.maxKbps
            : spec.balancedKbps;
      return {
        ...prev,
        cameraConfig: {
          ...prev.cameraConfig,
          bitratePreset: preset,
          bitrateKbps: nextKbps,
          autoQuality: preset === 'Auto',
        },
      };
    });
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
                  {state.device.batteryPct !== null ? `${state.device.batteryPct}%` : 'Unprobed'}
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
            <button
              type="button"
              className="btn btn-primary"
              disabled={!connected}
              onClick={enableAll}
            >
              Enable All
            </button>
            <button
              type="button"
              className="btn btn-secondary"
              disabled={!connected}
              onClick={disableAll}
            >
              Disable All
            </button>
            <button
              type="button"
              className="btn btn-danger"
              disabled={!connected}
              onClick={handleDisconnect}
            >
              Disconnect
            </button>
          </div>
        </header>

        {!state.hostAttached && (
          <div className="notice">
            Running standalone UI preview — Rust host service and Windows drivers are not attached
            yet. No hardware telemetry or device streams are active.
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
              <p className="muted-sm">IddCx UMDF 2.x virtual monitor</p>
              <button
                type="button"
                className={`btn full ${state.services.display.state === 'ACTIVE' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('display')}
              >
                {state.services.display.state === 'ACTIVE' ? 'Stop Display' : 'Start Display'}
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
              <p className="muted-sm">Media Foundation: MobileBridge Camera</p>
              <button
                type="button"
                className={`btn full ${state.services.camera.state === 'ACTIVE' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('camera')}
              >
                {state.services.camera.state === 'ACTIVE' ? 'Stop Camera' : 'Start Camera'}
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
              <p className="muted-sm">SYSVAD WaveRT: MobileBridge Microphone</p>
              <button
                type="button"
                className={`btn full ${state.services.microphone.state === 'ACTIVE' ? 'btn-secondary' : 'btn-primary'}`}
                disabled={!connected}
                onClick={() => toggleService('microphone')}
              >
                {state.services.microphone.state === 'ACTIVE'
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
                    onChange={(e) =>
                      setState((prev) => ({ ...prev, smartThermalMode: e.target.checked }))
                    }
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
              <label>Resolution (filtered to phone decoder capability)</label>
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
                      setState((prev) => ({
                        ...prev,
                        displayConfig: {
                          ...prev.displayConfig,
                          preset: 'Custom',
                          width: opt.width,
                          height: opt.height,
                        },
                      }))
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
                      setState((prev) => ({
                        ...prev,
                        displayConfig: { ...prev.displayConfig, preset: 'Custom', fps },
                      }))
                    }
                  >
                    {fps} FPS
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Phone Screen Fill Mode</label>
              <div className="btn-group">
                {(['Smart', 'Full', 'Fit'] as const).map((mode) => (
                  <button
                    key={mode}
                    type="button"
                    className={`btn ${state.displayConfig.scaleMode === mode ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({
                        ...prev,
                        displayConfig: { ...prev.displayConfig, scaleMode: mode },
                      }))
                    }
                  >
                    {mode}
                  </button>
                ))}
              </div>
            </div>
            {activeMode === 'Display only' && (
              <p className="muted-sm">
                Display-only mode active — camera & mic are off, so you can raise resolution, FPS,
                and bitrate to the maximum your phone&apos;s hardware decoder supports.
              </p>
            )}
            <div className="field-row">
              <label>Target Bitrate ({(state.displayConfig.bitrateKbps / 1000).toFixed(1)} Mbps)</label>
              <input
                type="range"
                min={1000}
                max={12000}
                step={250}
                value={state.displayConfig.bitrateKbps}
                onChange={(e) =>
                  setState((prev) => ({
                    ...prev,
                    displayConfig: {
                      ...prev.displayConfig,
                      preset: 'Custom',
                      bitrateKbps: Number(e.target.value),
                    },
                  }))
                }
              />
            </div>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.displayConfig.adaptive}
                onChange={(e) =>
                  setState((prev) => ({
                    ...prev,
                    displayConfig: { ...prev.displayConfig, adaptive: e.target.checked },
                  }))
                }
              />
              <span>Adaptive bitrate & FPS under USB congestion</span>
            </label>
          </section>
        )}

        {tab === 'camera' && (
          <section className="card form-card">
            <h2>Camera Quality (Independent of Display)</h2>
            <div className="field-row">
              <label>Lens</label>
              <div className="btn-group">
                {(['Rear', 'Front'] as const).map((lens) => (
                  <button
                    key={lens}
                    type="button"
                    className={`btn ${state.cameraConfig.lens === lens ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({ ...prev, cameraConfig: { ...prev.cameraConfig, lens } }))
                    }
                  >
                    {lens}
                  </button>
                ))}
              </div>
            </div>

            <div className="field-row">
              <label>Resolution (360p–1080p, padded/negotiated without silent crop)</label>
              <div className="btn-group">
                {(Object.keys(CAMERA_RESOLUTIONS) as CameraResKey[]).map((res) => (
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
                {SUPPORTED_CAMERA_FPS.map((fps) => (
                  <button
                    key={fps}
                    type="button"
                    className={`btn ${state.cameraConfig.fps === fps ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({ ...prev, cameraConfig: { ...prev.cameraConfig, fps } }))
                    }
                  >
                    {fps} FPS
                  </button>
                ))}
              </div>
            </div>

            <div className="field-row">
              <label>Bitrate Profile ({(state.cameraConfig.bitrateKbps / 1000).toFixed(2)} Mbps)</label>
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
                  setState((prev) => ({
                    ...prev,
                    cameraConfig: { ...prev.cameraConfig, smoothFps: e.target.checked },
                  }))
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
                      setState((prev) => ({
                        ...prev,
                        cameraConfig: { ...prev.cameraConfig, rotationDeg: deg },
                      }))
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
            <div className="field-row">
              <label>Codec</label>
              <div className="btn-group">
                {(['PCM', 'Opus'] as AudioCodec[]).map((codec) => (
                  <button
                    key={codec}
                    type="button"
                    className={`btn ${state.audioConfig.codec === codec ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({ ...prev, audioConfig: { ...prev.audioConfig, codec } }))
                    }
                  >
                    {codec === 'PCM' ? 'PCM s16le (Low CPU)' : 'Opus (Low Bandwidth)'}
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Sample Rate (filtered to phone AudioRecord support)</label>
              <div className="btn-group">
                {([16000, 44100, 48000] as const).map((sr) => (
                  <button
                    key={sr}
                    type="button"
                    className={`btn ${state.audioConfig.sampleRateHz === sr ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({
                        ...prev,
                        audioConfig: { ...prev.audioConfig, sampleRateHz: sr },
                      }))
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
                    className={`btn ${state.audioConfig.channels === ch ? 'btn-primary' : 'btn-ghost'}`}
                    onClick={() =>
                      setState((prev) => ({
                        ...prev,
                        audioConfig: { ...prev.audioConfig, channels: ch },
                      }))
                    }
                  >
                    {ch === 1 ? 'Mono' : 'Stereo'}
                  </button>
                ))}
              </div>
            </div>
            <div className="field-row">
              <label>Microphone Gain ({state.audioConfig.gainDb >= 0 ? '+' : ''}{state.audioConfig.gainDb} dB)</label>
              <input
                type="range"
                min={-12}
                max={12}
                step={1}
                value={state.audioConfig.gainDb}
                onChange={(e) =>
                  setState((prev) => ({
                    ...prev,
                    audioConfig: { ...prev.audioConfig, gainDb: Number(e.target.value) },
                  }))
                }
              />
            </div>
            <div className="field-row">
              <label>Input Level</label>
              <div className="meter">
                <div
                  className="meter-fill"
                  style={{ width: `${Math.min(100, Math.round(state.telemetry.audioLevelRms * 100))}%` }}
                />
              </div>
            </div>
          </section>
        )}

        {tab === 'performance' && (
          <section className="grid-3">
            {[
              ['Display FPS', `${state.telemetry.displayFps.toFixed(1)}`],
              ['Camera FPS', `${state.telemetry.cameraFps.toFixed(1)}`],
              ['Dropped Video Frames', `${state.telemetry.droppedFrames}`],
              ['USB TX / RX', `${state.telemetry.usbTxMbps.toFixed(2)} / ${state.telemetry.usbRxMbps.toFixed(2)} Mbps`],
              ['RTT Latency', `${state.telemetry.rttMs.toFixed(1)} ms`],
              ['Audio Underruns', `${state.telemetry.audioUnderruns}`],
              ['Host CPU', `${state.telemetry.cpuPct.toFixed(1)} %`],
              ['Host Memory', `${state.telemetry.memMb.toFixed(0)} MB`],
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
            <h2>Advanced & Diagnostics</h2>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.device.usbOnly}
                onChange={(e) =>
                  setState((prev) => ({
                    ...prev,
                    device: { ...prev.device, usbOnly: e.target.checked },
                  }))
                }
              />
              <span>Enforce USB-only transport (never fall back to Wi-Fi)</span>
            </label>
            <label className="switch-label">
              <input
                type="checkbox"
                checked={state.audioConfig.noiseSuppression}
                onChange={(e) =>
                  setState((prev) => ({
                    ...prev,
                    audioConfig: { ...prev.audioConfig, noiseSuppression: e.target.checked },
                  }))
                }
              />
              <span>Enable optional microphone noise suppression (uses extra phone CPU)</span>
            </label>
            <p className="muted-sm">
              Capability probe status:{' '}
              <strong>
                {state.device.capabilityVerified
                  ? 'Verified on connected phone'
                  : 'Pending physical TECNO Spark 10 5G probe (adb)'}
              </strong>
            </p>
          </section>
        )}
      </main>
    </div>
  );
}
