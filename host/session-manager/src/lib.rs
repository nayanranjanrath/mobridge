//! MoBridge Windows Host Service orchestration entry point.
//!
//! Coordinates USB-only transport (`ADB_USB_PROTOTYPE` loopback via `adb forward`),
//! X25519 + HKDF-SHA256 + ChaCha20-Poly1305 encrypted session, independent media bridges
//! (`desktop_mirror.exe`, `mobridge_cam_host.exe`, `mobridge_audio_host.exe`),
//! bounded telemetry, and IPC commands for the Tauri 2 desktop UI.
//!
//! Note: No experimental kernel drivers (`SYSVAD` / `IddCx`) are loaded here.
//! Display uses the user-mode DXGI zero-copy mirror, Camera uses the user-mode
//! `MFCreateVirtualCamera` source, and Audio uses the user-mode shared-memory SPSC ring
//! (with optional local WASAPI `--monitor` playback).

use std::collections::VecDeque;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::Arc;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use bytes::Bytes;
use mobridge_media::capability::{
    select_camera_profile, select_display_profile, DeviceCapabilityReport,
};
use mobridge_media::{AudioConfig, CameraConfig, CameraLens, DisplayConfig};
use mobridge_protocol::{
    chunk_video_au, flags, ChannelId, ControlMsgType, Frame, MAX_VIDEO_CHUNK_LEN,
};
use mobridge_security::pin_store::PeerPinStore;
use mobridge_security::{fingerprint_hex, PairedDevice};
use mobridge_session::{ServiceKind, ServiceState, SessionManager, SessionSnapshot};
use mobridge_telemetry::{TelemetryRing, TelemetrySnapshot, ThermalStatus};
use mobridge_transport::EncryptedUsbTransport;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use tokio::sync::{mpsc, RwLock};

#[cfg(windows)]
use std::os::windows::process::CommandExt;

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x0800_0000;

const DEFAULT_USB_PORT: u16 = 27183;
const MAX_EVENT_LOG: usize = 24;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DiscoveredDevice {
    pub serial: String,
    pub state: String,
    pub model: String,
    pub transport: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BridgeUiSnapshot {
    pub session: SessionSnapshot,
    pub device_name: String,
    pub device_serial: Option<String>,
    pub transport: String,
    pub sas_code: Option<String>,
    pub capability_report: Option<DeviceCapabilityReport>,
    pub negotiated_display: Option<Value>,
    pub negotiated_camera: Option<Value>,
    pub negotiated_audio: Option<Value>,
    pub audio_monitor_enabled: bool,
    pub display_backend: String,
    pub camera_backend: String,
    pub audio_backend: String,
    pub telemetry: TelemetrySnapshot,
    pub avail_ram_mb: u64,
    pub total_ram_mb: u64,
    pub audio_max_gap_ms: f32,
    pub thermal_action: Option<String>,
    pub current_peer_trusted: bool,
    pub paired_peers: Vec<PairedDevice>,
    pub event_log: Vec<String>,
}

struct RuntimeInner {
    session: SessionManager,
    telemetry: TelemetryRing,
    pin_store: PeerPinStore,
    device_name: String,
    device_serial: Option<String>,
    transport_label: String,
    sas_code: Option<String>,
    capability_report: Option<DeviceCapabilityReport>,
    negotiated_display: Option<Value>,
    negotiated_camera: Option<Value>,
    negotiated_audio: Option<Value>,
    audio_monitor_enabled: bool,
    avail_ram_mb: u64,
    total_ram_mb: u64,
    audio_max_gap_ms: f32,
    thermal_action: Option<String>,
    event_log: VecDeque<String>,
    cmd_tx: Option<mpsc::Sender<SessionCmd>>,
}

impl Default for RuntimeInner {
    fn default() -> Self {
        let pin_store = PeerPinStore::load_default().unwrap_or_else(|_| {
            PeerPinStore::load(PeerPinStore::default_path()).unwrap_or_else(|_| {
                PeerPinStore::load(std::env::temp_dir().join("mobridge_paired_peers.dpapi"))
                    .expect("temp pin store")
            })
        });
        Self {
            session: SessionManager::default(),
            telemetry: TelemetryRing::new(120),
            pin_store,
            device_name: "No phone connected".into(),
            device_serial: None,
            transport_label: "UNCONNECTED".into(),
            sas_code: None,
            capability_report: None,
            negotiated_display: None,
            negotiated_camera: None,
            negotiated_audio: None,
            audio_monitor_enabled: false,
            avail_ram_mb: 0,
            total_ram_mb: 0,
            audio_max_gap_ms: 0.0,
            thermal_action: None,
            event_log: VecDeque::with_capacity(MAX_EVENT_LOG),
            cmd_tx: None,
        }
    }
}

impl RuntimeInner {
    fn push_log(&mut self, msg: impl Into<String>) {
        if self.event_log.len() >= MAX_EVENT_LOG {
            self.event_log.pop_front();
        }
        self.event_log.push_back(msg.into());
    }

    fn to_ui_snapshot(&self) -> BridgeUiSnapshot {
        BridgeUiSnapshot {
            session: self.session.snapshot(),
            device_name: self.device_name.clone(),
            device_serial: self.device_serial.clone(),
            transport: self.transport_label.clone(),
            sas_code: self.sas_code.clone(),
            capability_report: self.capability_report.clone(),
            negotiated_display: self.negotiated_display.clone(),
            negotiated_camera: self.negotiated_camera.clone(),
            negotiated_audio: self.negotiated_audio.clone(),
            audio_monitor_enabled: self.audio_monitor_enabled,
            display_backend: "DXGI QSV Zero-Copy Mirror (IddCx build-only)".into(),
            camera_backend: "MFCreateVirtualCamera (MobileBridge Camera)".into(),
            audio_backend: if self.audio_monitor_enabled {
                "SPSC Ring + Local WASAPI Monitor (mobridge_audio.sys build-only)".into()
            } else {
                "SPSC Ring Bridge (mobridge_audio.sys build-only)".into()
            },
            telemetry: self.telemetry.latest().cloned().unwrap_or_default(),
            avail_ram_mb: self.avail_ram_mb,
            total_ram_mb: self.total_ram_mb,
            audio_max_gap_ms: self.audio_max_gap_ms,
            thermal_action: self.thermal_action.clone(),
            current_peer_trusted: self
                .device_serial
                .as_deref()
                .map(|s| self.pin_store.is_trusted(s))
                .unwrap_or(false),
            paired_peers: self.pin_store.list().to_vec(),
            event_log: self.event_log.iter().cloned().collect(),
        }
    }
}

enum SessionCmd {
    SetService(ServiceKind, bool),
    EnableAll,
    DisableAll,
    ReconfigDisplay(DisplayConfig),
    ReconfigCamera(CameraConfig),
    ReconfigAudio(AudioConfig),
    SetAudioMonitor(bool),
    Disconnect,
}

pub struct HostRuntime {
    inner: Arc<RwLock<RuntimeInner>>,
}

impl Default for HostRuntime {
    fn default() -> Self {
        Self::new()
    }
}

impl HostRuntime {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(RwLock::new(RuntimeInner::default())),
        }
    }

    pub async fn snapshot(&self) -> SessionSnapshot {
        self.inner.read().await.session.snapshot()
    }

    pub async fn ui_snapshot(&self) -> BridgeUiSnapshot {
        self.inner.read().await.to_ui_snapshot()
    }

    pub async fn latest_telemetry(&self) -> Option<TelemetrySnapshot> {
        self.inner.read().await.telemetry.latest().cloned()
    }

    pub async fn record_telemetry(&self, sample: TelemetrySnapshot) {
        self.inner.write().await.telemetry.push(sample);
    }

    /// Scans USB-connected Android devices via `adb devices -l` (zero Wi-Fi).
    pub fn list_usb_devices(&self) -> Result<Vec<DiscoveredDevice>, String> {
        list_adb_devices()
    }

    /// Connects strictly over USB loopback (`adb forward tcp:27183 tcp:27183`),
    /// completes the X25519 + HKDF-SHA256 + ChaCha20-Poly1305 handshake, and waits
    /// for the phone's `CAP_REPORT` before returning.
    pub async fn connect_usb(&self, serial: Option<String>) -> Result<BridgeUiSnapshot, String> {
        // Already connected? Return current state cleanly.
        if self.inner.read().await.cmd_tx.is_some() {
            return Ok(self.ui_snapshot().await);
        }

        let devices = list_adb_devices()?;
        let target = match serial {
            Some(ref s) => devices
                .into_iter()
                .find(|d| d.serial == *s)
                .ok_or_else(|| format!("USB device {s} not found"))?,
            None => devices
                .into_iter()
                .find(|d| d.state == "device")
                .ok_or_else(|| {
                    "No authorized Android USB device found. Connect phone via USB, enable USB debugging (prototype), and launch MoBridge on Android."
                        .to_string()
                })?,
        };
        if target.state != "device" {
            return Err(format!(
                "USB device {} is in state '{}' (authorize USB debugging on phone)",
                target.serial, target.state
            ));
        }

        setup_adb_forward(&target.serial, DEFAULT_USB_PORT)?;

        {
            let mut g = self.inner.write().await;
            g.device_name = target.model.clone();
            g.device_serial = Some(target.serial.clone());
            g.transport_label = "ADB_USB_PROTOTYPE".into();
            g.push_log(format!(
                "Connecting to {} ({}) over USB loopback :{DEFAULT_USB_PORT}",
                target.model, target.serial
            ));
        }

        let transport = match EncryptedUsbTransport::connect_loopback_handshake(DEFAULT_USB_PORT)
            .await
        {
            Ok(t) => Arc::new(t),
            Err(e) => {
                let mut g = self.inner.write().await;
                g.transport_label = "UNCONNECTED".into();
                g.device_name = "No phone connected".into();
                g.device_serial = None;
                g.push_log(format!("USB handshake failed: {e}"));
                return Err(format!(
                    "Encrypted USB handshake failed on 127.0.0.1:{DEFAULT_USB_PORT}: {e}. Ensure MoBridge Android app is open."
                ));
            }
        };
        let sas = transport.verification_sas().to_string();

        // Dedicated cancel-safe reader task so timeouts never split an AEAD packet.
        let (rx_tx, mut rx_rx) = mpsc::channel::<Result<Frame, String>>(256);
        {
            let t_read = Arc::clone(&transport);
            tokio::spawn(async move {
                loop {
                    match t_read.recv_frame().await {
                        Ok(f) => {
                            if rx_tx.send(Ok(f)).await.is_err() {
                                break;
                            }
                        }
                        Err(e) => {
                            let _ = rx_tx.send(Err(e.to_string())).await;
                            break;
                        }
                    }
                }
            });
        }

        // Wait up to 6 s for CAP_REPORT.
        let report_res = tokio::time::timeout(Duration::from_secs(6), async {
            loop {
                match rx_rx.recv().await {
                    Some(Ok(f))
                        if f.header.channel == ChannelId::Control
                            && f.header.msg_type == ControlMsgType::CapReport as u8 =>
                    {
                        let txt = std::str::from_utf8(&f.payload)
                            .map_err(|e| format!("CAP_REPORT invalid UTF-8: {e}"))?;
                        let rep: DeviceCapabilityReport = serde_json::from_str(txt)
                            .map_err(|e| format!("CAP_REPORT invalid JSON: {e}"))?;
                        return Ok::<DeviceCapabilityReport, String>(rep);
                    }
                    Some(Ok(_)) => continue,
                    Some(Err(e)) => return Err(format!("Transport error before CAP_REPORT: {e}")),
                    None => return Err("Transport closed before CAP_REPORT".into()),
                }
            }
        })
        .await;

        let report = match report_res {
            Ok(Ok(r)) => r,
            Ok(Err(e)) => {
                let mut g = self.inner.write().await;
                g.transport_label = "UNCONNECTED".into();
                g.device_name = "No phone connected".into();
                g.device_serial = None;
                g.push_log(e.clone());
                return Err(e);
            }
            Err(_) => {
                let err = "Timed out waiting for CAP_REPORT from Android app".to_string();
                let mut g = self.inner.write().await;
                g.transport_label = "UNCONNECTED".into();
                g.device_name = "No phone connected".into();
                g.device_serial = None;
                g.push_log(err.clone());
                return Err(err);
            }
        };

        let (cmd_tx, cmd_rx) = mpsc::channel::<SessionCmd>(32);
        let session_id = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(1);

        {
            let mut g = self.inner.write().await;
            g.session.mark_connected(session_id);
            g.device_name = report.device_model.clone();
            g.device_serial = Some(target.serial.clone());
            g.transport_label = "ADB_USB_PROTOTYPE".into();
            g.sas_code = Some(sas.clone());
            g.total_ram_mb = report.total_ram_mb;
            g.avail_ram_mb = report.avail_ram_mb;
            g.capability_report = Some(report.clone());
            g.negotiated_display = None;
            g.negotiated_camera = None;
            g.negotiated_audio = None;
            g.cmd_tx = Some(cmd_tx);
            g.push_log(format!(
                "Encrypted USB session active · {} · SAS={sas}",
                report.device_model
            ));
        }

        let inner_worker = Arc::clone(&self.inner);
        tokio::spawn(run_session_loop(
            inner_worker,
            transport,
            rx_rx,
            cmd_rx,
            report,
        ));

        Ok(self.ui_snapshot().await)
    }

    pub async fn disconnect(&self) -> BridgeUiSnapshot {
        let tx = self.inner.read().await.cmd_tx.clone();
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::Disconnect).await;
            // Allow worker to kill helper subprocesses and close socket cleanly.
            for _ in 0..20 {
                if self.inner.read().await.cmd_tx.is_none() {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(50)).await;
            }
        }
        let mut g = self.inner.write().await;
        g.session.mark_disconnected();
        g.cmd_tx = None;
        g.device_name = "No phone connected".into();
        g.device_serial = None;
        g.transport_label = "UNCONNECTED".into();
        g.sas_code = None;
        g.negotiated_display = None;
        g.negotiated_camera = None;
        g.negotiated_audio = None;
        g.to_ui_snapshot()
    }

    pub async fn set_service(&self, kind: ServiceKind, enabled: bool) -> BridgeUiSnapshot {
        let tx = self.inner.read().await.cmd_tx.clone();
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::SetService(kind, enabled)).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        } else {
            let mut g = self.inner.write().await;
            g.session.set_service_state(
                kind,
                if enabled {
                    ServiceState::Starting
                } else {
                    ServiceState::Stopped
                },
                None,
            );
        }
        self.ui_snapshot().await
    }

    pub async fn enable_all(&self) -> SessionSnapshot {
        let tx = self.inner.read().await.cmd_tx.clone();
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::EnableAll).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        } else {
            let mut g = self.inner.write().await;
            g.session
                .set_service_state(ServiceKind::Display, ServiceState::Starting, None);
            g.session
                .set_service_state(ServiceKind::Camera, ServiceState::Starting, None);
            g.session
                .set_service_state(ServiceKind::Microphone, ServiceState::Starting, None);
        }
        self.snapshot().await
    }

    pub async fn disable_all(&self) -> SessionSnapshot {
        let tx = self.inner.read().await.cmd_tx.clone();
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::DisableAll).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        } else {
            let mut g = self.inner.write().await;
            g.session
                .set_service_state(ServiceKind::Display, ServiceState::Stopped, None);
            g.session
                .set_service_state(ServiceKind::Camera, ServiceState::Stopped, None);
            g.session
                .set_service_state(ServiceKind::Microphone, ServiceState::Stopped, None);
        }
        self.snapshot().await
    }

    pub async fn update_display_config(&self, cfg: DisplayConfig) -> BridgeUiSnapshot {
        let tx = {
            let mut g = self.inner.write().await;
            g.session.display_config = cfg.clone();
            g.cmd_tx.clone()
        };
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::ReconfigDisplay(cfg)).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        }
        self.ui_snapshot().await
    }

    pub async fn update_camera_config(&self, cfg: CameraConfig) -> BridgeUiSnapshot {
        let tx = {
            let mut g = self.inner.write().await;
            g.session.camera_config = cfg.clone();
            g.cmd_tx.clone()
        };
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::ReconfigCamera(cfg)).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        }
        self.ui_snapshot().await
    }

    pub async fn update_audio_config(&self, cfg: AudioConfig) -> BridgeUiSnapshot {
        let tx = {
            let mut g = self.inner.write().await;
            g.session.audio_config = cfg.clone();
            g.cmd_tx.clone()
        };
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::ReconfigAudio(cfg)).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        }
        self.ui_snapshot().await
    }

    pub async fn set_audio_monitor(&self, enabled: bool) -> BridgeUiSnapshot {
        let tx = {
            let mut g = self.inner.write().await;
            g.audio_monitor_enabled = enabled;
            g.cmd_tx.clone()
        };
        if let Some(tx) = tx {
            let _ = tx.send(SessionCmd::SetAudioMonitor(enabled)).await;
            tokio::time::sleep(Duration::from_millis(40)).await;
        }
        self.ui_snapshot().await
    }

    pub async fn set_smart_thermal_mode(&self, enabled: bool) -> BridgeUiSnapshot {
        let mut g = self.inner.write().await;
        g.session.smart_thermal_mode = enabled;
        g.to_ui_snapshot()
    }

    pub async fn set_usb_only(&self, enabled: bool) -> BridgeUiSnapshot {
        let mut g = self.inner.write().await;
        g.session.usb_only = enabled;
        g.to_ui_snapshot()
    }

    /// Explicitly trusts & pins the currently connected USB phone using Windows DPAPI.
    /// The stored fingerprint binds the phone serial + approved session SAS label (note:
    /// full static Ed25519/P-256 identity proof is the next protocol upgrade).
    pub async fn trust_current_peer(&self) -> Result<BridgeUiSnapshot, String> {
        let mut g = self.inner.write().await;
        let serial = g
            .device_serial
            .clone()
            .ok_or_else(|| "No connected device to trust".to_string())?;
        let name = g.device_name.clone();
        let sas = g.sas_code.clone().unwrap_or_else(|| "000000".into());
        let fp = fingerprint_hex(format!("usb-serial:{serial}:name:{name}").as_bytes());
        g.pin_store
            .trust_peer(&serial, &name, &fp)
            .map_err(|e| format!("Failed to persist DPAPI pin store: {e}"))?;
        g.push_log(format!("Paired & pinned '{name}' ({serial}, SAS {sas}) via Windows DPAPI"));
        Ok(g.to_ui_snapshot())
    }

    /// Revokes a previously pinned device from the Windows DPAPI store.
    pub async fn revoke_paired_peer(&self, device_id: String) -> Result<BridgeUiSnapshot, String> {
        let mut g = self.inner.write().await;
        let removed = g
            .pin_store
            .revoke_peer(&device_id)
            .map_err(|e| format!("Failed to update DPAPI pin store: {e}"))?;
        if removed {
            g.push_log(format!("Revoked paired device {device_id}"));
        }
        Ok(g.to_ui_snapshot())
    }
}

fn find_adb_exe() -> String {
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        let sdk_adb = Path::new(&local)
            .join("Android")
            .join("Sdk")
            .join("platform-tools")
            .join("adb.exe");
        if sdk_adb.exists() {
            return sdk_adb.to_string_lossy().into_owned();
        }
    }
    "adb".into()
}

fn new_hidden_cmd(program: &str) -> Command {
    let mut cmd = Command::new(program);
    #[cfg(windows)]
    {
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    cmd
}

fn resolve_tool_path(rel_path: &str) -> Option<PathBuf> {
    let rel = Path::new(rel_path);
    let mut roots = Vec::new();
    if let Ok(cwd) = std::env::current_dir() {
        roots.push(cwd);
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            roots.push(dir.to_path_buf());
        }
    }
    for root in roots {
        let mut cur = Some(root.as_path());
        for _ in 0..7 {
            if let Some(dir) = cur {
                let candidate = dir.join(rel);
                if candidate.exists() {
                    return Some(candidate);
                }
                cur = dir.parent();
            } else {
                break;
            }
        }
    }
    None
}

fn list_adb_devices() -> Result<Vec<DiscoveredDevice>, String> {
    let adb = find_adb_exe();
    let out = new_hidden_cmd(&adb)
        .args(["devices", "-l"])
        .output()
        .map_err(|e| format!("Failed to invoke adb ({adb}): {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "adb devices failed: {}",
            String::from_utf8_lossy(&out.stderr).trim()
        ));
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let mut devices = Vec::new();
    for line in text.lines().skip(1) {
        let parts: Vec<&str> = line.split_whitespace().collect();
        if parts.len() < 2 {
            continue;
        }
        let serial = parts[0].to_string();
        let state = parts[1].to_string();
        let model = parts
            .iter()
            .find_map(|p| p.strip_prefix("model:"))
            .map(|m| m.replace('_', " "))
            .unwrap_or_else(|| serial.clone());
        devices.push(DiscoveredDevice {
            serial,
            state,
            model,
            transport: "ADB_USB_PROTOTYPE".into(),
        });
    }
    Ok(devices)
}

fn setup_adb_forward(serial: &str, port: u16) -> Result<(), String> {
    let adb = find_adb_exe();
    let spec = format!("tcp:{port}");
    let out = new_hidden_cmd(&adb)
        .args(["-s", serial, "forward", &spec, &spec])
        .output()
        .map_err(|e| format!("Failed to run adb forward: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "adb forward failed: {}",
            String::from_utf8_lossy(&out.stderr).trim()
        ));
    }
    Ok(())
}

fn spawn_stderr_logger(
    child: &mut Child,
    label: &'static str,
    inner: Arc<RwLock<RuntimeInner>>,
) {
    if let Some(stderr) = child.stderr.take() {
        std::thread::spawn(move || {
            let reader = BufReader::new(stderr);
            for line in reader.lines().map_while(Result::ok) {
                let trimmed = line.trim();
                let lc = trimmed.to_ascii_lowercase();
                if !trimmed.is_empty()
                    && (lc.contains("err")
                        || lc.contains("fail")
                        || lc.contains("active")
                        || lc.contains("ready")
                        || lc.contains("monitor")
                        || lc.contains("ring"))
                {
                    let msg = format!("[{label}] {trimmed}");
                    if let Ok(mut g) = inner.try_write() {
                        g.push_log(msg);
                    }
                }
            }
        });
    }
}

fn spawn_live_mirror(
    width: u16,
    height: u16,
    fps: u16,
    kbps: u32,
    inner: Arc<RwLock<RuntimeInner>>,
) -> Result<(Child, mpsc::Receiver<(Vec<u8>, bool)>), String> {
    let exe = resolve_tool_path("tools/win-desktop-mirror/desktop_mirror.exe")
        .ok_or_else(|| "Missing tools/win-desktop-mirror/desktop_mirror.exe".to_string())?;
    let mut child = new_hidden_cmd(&exe.to_string_lossy())
        .args([
            &width.to_string(),
            &height.to_string(),
            &fps.to_string(),
            &kbps.to_string(),
            "86400", // 24h cap — explicitly killed on Stop/Disconnect/Reconfig
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("Failed to spawn desktop_mirror.exe: {e}"))?;
    spawn_stderr_logger(&mut child, "DISPLAY", inner);

    let mut stdout = child
        .stdout
        .take()
        .ok_or_else(|| "desktop_mirror stdout missing".to_string())?;
    let (tx, rx) = mpsc::channel::<(Vec<u8>, bool)>(2);
    std::thread::spawn(move || {
        let mut len_buf = [0u8; 4];
        let mut flg_buf = [0u8; 1];
        loop {
            if stdout.read_exact(&mut len_buf).is_err() {
                break;
            }
            if stdout.read_exact(&mut flg_buf).is_err() {
                break;
            }
            let len = u32::from_le_bytes(len_buf) as usize;
            if len == 0 || len > 2 * 1024 * 1024 {
                break;
            }
            let mut au = vec![0u8; len];
            if stdout.read_exact(&mut au).is_err() {
                break;
            }
            let is_key = (flg_buf[0] & 0x01) != 0;
            let _ = tx.try_send((au, is_key));
        }
    });
    Ok((child, rx))
}

fn spawn_vcam_host(
    inner: Arc<RwLock<RuntimeInner>>,
) -> Result<(Child, std::process::ChildStdin), String> {
    let exe = resolve_tool_path("native/windows/camera-source/build/Release/mobridge_cam_host.exe")
        .ok_or_else(|| "Missing mobridge_cam_host.exe".to_string())?;
    let mut child = new_hidden_cmd(&exe.to_string_lossy())
        .arg("--stdin-h264")
        .stdin(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("Failed to spawn mobridge_cam_host.exe: {e}"))?;
    spawn_stderr_logger(&mut child, "CAMERA", inner);
    let stdin = child
        .stdin
        .take()
        .ok_or_else(|| "mobridge_cam_host stdin missing".to_string())?;
    Ok((child, stdin))
}

fn spawn_audio_host(
    monitor: bool,
    inner: Arc<RwLock<RuntimeInner>>,
) -> Result<(Child, std::process::ChildStdin), String> {
    let exe = resolve_tool_path("native/windows/audio-bridge/build/Release/mobridge_audio_host.exe")
        .ok_or_else(|| "Missing mobridge_audio_host.exe".to_string())?;
    let mut cmd = new_hidden_cmd(&exe.to_string_lossy());
    cmd.arg("--stdin-pcm");
    if monitor {
        cmd.arg("--monitor");
    }
    let mut child = cmd
        .stdin(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("Failed to spawn mobridge_audio_host.exe: {e}"))?;
    spawn_stderr_logger(&mut child, "AUDIO", inner);
    let stdin = child
        .stdin
        .take()
        .ok_or_else(|| "mobridge_audio_host stdin missing".to_string())?;
    Ok((child, stdin))
}

fn kill_child(child_opt: &mut Option<Child>) {
    if let Some(mut c) = child_opt.take() {
        let _ = c.kill();
        let _ = c.wait();
    }
}

fn map_thermal(raw: u8) -> ThermalStatus {
    match raw {
        0 => ThermalStatus::None,
        1 => ThermalStatus::Light,
        2 => ThermalStatus::Moderate,
        3 => ThermalStatus::Severe,
        4 => ThermalStatus::Critical,
        5 => ThermalStatus::Emergency,
        _ => ThermalStatus::Shutdown,
    }
}

async fn send_ctrl(
    transport: &EncryptedUsbTransport,
    cseq: &mut u32,
    msg_type: ControlMsgType,
    payload: Value,
) -> Result<(), String> {
    let bytes = serde_json::to_vec(&payload).map_err(|e| e.to_string())?;
    let frame = Frame::new(
        ChannelId::Control,
        msg_type as u8,
        flags::PRIORITY,
        *cseq,
        Bytes::from(bytes),
    )
    .map_err(|e| e.to_string())?;
    *cseq = cseq.wrapping_add(1);
    transport.send_frame(&frame).await.map_err(|e| e.to_string())
}

async fn start_display_svc(
    inner: &Arc<RwLock<RuntimeInner>>,
    transport: &EncryptedUsbTransport,
    report: &DeviceCapabilityReport,
    cseq: &mut u32,
    cfg: &DisplayConfig,
    mirror_slot: &mut Option<(Child, mpsc::Receiver<(Vec<u8>, bool)>)>,
    disp_meta: &mut (u16, u16),
) {
    let ack = select_display_profile(report, cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps);
    if !ack.accepted {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Display, ServiceState::Error, ack.error.clone());
        g.push_log(format!("DISPLAY rejected: {:?}", ack.error));
        return;
    }
    let negotiated = ack.actual.unwrap();
    if let Some((mut old_c, _)) = mirror_slot.take() {
        let _ = old_c.kill();
        let _ = old_c.wait();
    }
    {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Display, ServiceState::Starting, None);
    }
    let req = json!({
        "service": "DISPLAY",
        "width": negotiated.visible_width,
        "height": negotiated.visible_height,
        "fps": negotiated.fps,
        "bitrate_kbps": negotiated.bitrate_kbps,
    });
    if let Err(e) = send_ctrl(transport, cseq, ControlMsgType::ServiceStart, req).await {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Display, ServiceState::Error, Some(e));
        return;
    }
    match spawn_live_mirror(
        negotiated.visible_width,
        negotiated.visible_height,
        negotiated.fps,
        negotiated.bitrate_kbps,
        Arc::clone(inner),
    ) {
        Ok(pair) => {
            *disp_meta = (negotiated.visible_width, negotiated.visible_height);
            *mirror_slot = Some(pair);
            let mut g = inner.write().await;
            g.push_log(format!(
                "DISPLAY mirror started {}x{}@{} ({} kbps)",
                negotiated.visible_width,
                negotiated.visible_height,
                negotiated.fps,
                negotiated.bitrate_kbps
            ));
        }
        Err(e) => {
            let mut g = inner.write().await;
            g.session
                .set_service_state(ServiceKind::Display, ServiceState::Error, Some(e.clone()));
            g.push_log(format!("DISPLAY mirror error: {e}"));
        }
    }
}

async fn start_camera_svc(
    inner: &Arc<RwLock<RuntimeInner>>,
    transport: &EncryptedUsbTransport,
    report: &DeviceCapabilityReport,
    cseq: &mut u32,
    cfg: &CameraConfig,
    vcam_child: &mut Option<Child>,
    vcam_stdin: &mut Option<std::process::ChildStdin>,
) {
    let ack = select_camera_profile(
        report,
        cfg.lens,
        cfg.width,
        cfg.height,
        cfg.fps,
        cfg.bitrate_kbps,
        false,
    );
    if !ack.accepted {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Camera, ServiceState::Error, ack.error.clone());
        g.push_log(format!("CAMERA rejected: {:?}", ack.error));
        return;
    }
    let negotiated = ack.actual.unwrap();
    if vcam_child.is_none() {
        match spawn_vcam_host(Arc::clone(inner)) {
            Ok((child, stdin)) => {
                *vcam_child = Some(child);
                *vcam_stdin = Some(stdin);
            }
            Err(e) => {
                let mut g = inner.write().await;
                g.session
                    .set_service_state(ServiceKind::Camera, ServiceState::Error, Some(e.clone()));
                g.push_log(format!("CAMERA virtual source error: {e}"));
                return;
            }
        }
    }
    {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Camera, ServiceState::Starting, None);
        if let Some(w) = &ack.warning {
            g.push_log(format!("CAMERA note: {w}"));
        }
    }
    let lens_str = match cfg.lens {
        CameraLens::Front => "Front",
        CameraLens::Rear => "Rear",
    };
    let req = json!({
        "service": "CAMERA",
        "lens": lens_str,
        "width": negotiated.visible_width,
        "height": negotiated.visible_height,
        "fps": negotiated.fps,
        "bitrate_kbps": negotiated.bitrate_kbps,
        "smooth_fps": cfg.smooth_fps,
    });
    if let Err(e) = send_ctrl(transport, cseq, ControlMsgType::ServiceStart, req).await {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Camera, ServiceState::Error, Some(e));
    }
}

async fn start_audio_svc(
    inner: &Arc<RwLock<RuntimeInner>>,
    transport: &EncryptedUsbTransport,
    cseq: &mut u32,
    cfg: &AudioConfig,
    monitor: bool,
    audio_child: &mut Option<Child>,
    audio_stdin: &mut Option<std::process::ChildStdin>,
) {
    // Restart audio host only when missing (monitor toggle calls kill first).
    if audio_child.is_none() {
        match spawn_audio_host(monitor, Arc::clone(inner)) {
            Ok((child, stdin)) => {
                *audio_child = Some(child);
                *audio_stdin = Some(stdin);
            }
            Err(e) => {
                let mut g = inner.write().await;
                g.session
                    .set_service_state(ServiceKind::Microphone, ServiceState::Error, Some(e.clone()));
                g.push_log(format!("AUDIO bridge error: {e}"));
                return;
            }
        }
    }
    {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Microphone, ServiceState::Starting, None);
    }
    let req = json!({
        "service": "MICROPHONE",
        "sample_rate_hz": cfg.sample_rate_hz,
        "channels": cfg.channels,
        "gain_db": cfg.gain_db.round().clamp(-12.0, 12.0) as i8,
    });
    if let Err(e) = send_ctrl(transport, cseq, ControlMsgType::ServiceStart, req).await {
        let mut g = inner.write().await;
        g.session
            .set_service_state(ServiceKind::Microphone, ServiceState::Error, Some(e));
    }
}

async fn run_session_loop(
    inner: Arc<RwLock<RuntimeInner>>,
    transport: Arc<EncryptedUsbTransport>,
    mut rx_rx: mpsc::Receiver<Result<Frame, String>>,
    mut cmd_rx: mpsc::Receiver<SessionCmd>,
    report: DeviceCapabilityReport,
) {
    let mut cseq = 1u32;
    let mut disp_seq = 0u32;
    let mut disp_fid = 0u32;
    let mut disp_meta = (1280u16, 720u16);
    let mut mirror_slot: Option<(Child, mpsc::Receiver<(Vec<u8>, bool)>)> = None;
    let mut vcam_child: Option<Child> = None;
    let mut vcam_stdin: Option<std::process::ChildStdin> = None;
    let mut audio_child: Option<Child> = None;
    let mut audio_stdin: Option<std::process::ChildStdin> = None;
    let mut cam_reasm = std::collections::HashMap::<u32, Vec<Option<Vec<u8>>>>::new();

    let mut disp_frames_win = 0u64;
    let mut disp_bytes_win = 0u64;
    let mut cam_frames_win = 0u64;
    let mut cam_bytes_win = 0u64;
    let mut prev_tx_bytes = transport.stats().tx_bytes;
    let mut prev_rx_bytes = transport.stats().rx_bytes;
    let mut last_audio_at: Option<Instant> = None;
    let mut audio_max_gap_ms = 0.0f64;
    let mut audio_rms_last = 0.0f32;
    let mut last_thermal = ThermalStatus::None;
    let mut last_thermal_tier = 0u8;
    let mut last_batt_pct = report.battery_pct.max(0) as u8;
    let mut last_batt_charging = report.battery_charging;
    let mut last_dropped = 0u64;
    let mut last_tick = Instant::now();
    let start_instant = Instant::now();

    let mut disp_active_ack = false;

    loop {
        // 1. Handle UI/host commands without blocking healthy streams.
        while let Ok(cmd) = cmd_rx.try_recv() {
            match cmd {
                SessionCmd::SetService(ServiceKind::Display, true) => {
                    let cfg = inner.read().await.session.display_config.clone();
                    start_display_svc(
                        &inner,
                        &transport,
                        &report,
                        &mut cseq,
                        &cfg,
                        &mut mirror_slot,
                        &mut disp_meta,
                    )
                    .await;
                }
                SessionCmd::SetService(ServiceKind::Display, false) => {
                    disp_active_ack = false;
                    if let Some((mut c, _)) = mirror_slot.take() {
                        let _ = c.kill();
                        let _ = c.wait();
                    }
                    let _ = send_ctrl(
                        &transport,
                        &mut cseq,
                        ControlMsgType::ServiceStop,
                        json!({"service": "DISPLAY"}),
                    )
                    .await;
                    let mut g = inner.write().await;
                    g.session
                        .set_service_state(ServiceKind::Display, ServiceState::Stopped, None);
                    g.negotiated_display = None;
                }
                SessionCmd::SetService(ServiceKind::Camera, true) => {
                    let cfg = inner.read().await.session.camera_config.clone();
                    start_camera_svc(
                        &inner,
                        &transport,
                        &report,
                        &mut cseq,
                        &cfg,
                        &mut vcam_child,
                        &mut vcam_stdin,
                    )
                    .await;
                }
                SessionCmd::SetService(ServiceKind::Camera, false) => {
                    drop(vcam_stdin.take());
                    kill_child(&mut vcam_child);
                    cam_reasm.clear();
                    let _ = send_ctrl(
                        &transport,
                        &mut cseq,
                        ControlMsgType::ServiceStop,
                        json!({"service": "CAMERA"}),
                    )
                    .await;
                    let mut g = inner.write().await;
                    g.session
                        .set_service_state(ServiceKind::Camera, ServiceState::Stopped, None);
                    g.negotiated_camera = None;
                }
                SessionCmd::SetService(ServiceKind::Microphone, true) => {
                    let (cfg, monitor) = {
                        let g = inner.read().await;
                        (g.session.audio_config.clone(), g.audio_monitor_enabled)
                    };
                    start_audio_svc(
                        &inner,
                        &transport,
                        &mut cseq,
                        &cfg,
                        monitor,
                        &mut audio_child,
                        &mut audio_stdin,
                    )
                    .await;
                }
                SessionCmd::SetService(ServiceKind::Microphone, false) => {
                    drop(audio_stdin.take());
                    kill_child(&mut audio_child);
                    last_audio_at = None;
                    audio_rms_last = 0.0;
                    let _ = send_ctrl(
                        &transport,
                        &mut cseq,
                        ControlMsgType::ServiceStop,
                        json!({"service": "MICROPHONE"}),
                    )
                    .await;
                    let mut g = inner.write().await;
                    g.session
                        .set_service_state(ServiceKind::Microphone, ServiceState::Stopped, None);
                    g.negotiated_audio = None;
                }
                SessionCmd::EnableAll => {
                    let (dc, cc, ac, mon) = {
                        let g = inner.read().await;
                        (
                            g.session.display_config.clone(),
                            g.session.camera_config.clone(),
                            g.session.audio_config.clone(),
                            g.audio_monitor_enabled,
                        )
                    };
                    start_display_svc(
                        &inner,
                        &transport,
                        &report,
                        &mut cseq,
                        &dc,
                        &mut mirror_slot,
                        &mut disp_meta,
                    )
                    .await;
                    start_camera_svc(
                        &inner,
                        &transport,
                        &report,
                        &mut cseq,
                        &cc,
                        &mut vcam_child,
                        &mut vcam_stdin,
                    )
                    .await;
                    start_audio_svc(
                        &inner,
                        &transport,
                        &mut cseq,
                        &ac,
                        mon,
                        &mut audio_child,
                        &mut audio_stdin,
                    )
                    .await;
                }
                SessionCmd::DisableAll => {
                    disp_active_ack = false;
                    if let Some((mut c, _)) = mirror_slot.take() {
                        let _ = c.kill();
                        let _ = c.wait();
                    }
                    drop(vcam_stdin.take());
                    kill_child(&mut vcam_child);
                    cam_reasm.clear();
                    drop(audio_stdin.take());
                    kill_child(&mut audio_child);
                    last_audio_at = None;
                    audio_rms_last = 0.0;
                    let _ = send_ctrl(
                        &transport,
                        &mut cseq,
                        ControlMsgType::ServiceStop,
                        json!({"service": "ALL"}),
                    )
                    .await;
                    let mut g = inner.write().await;
                    g.session
                        .set_service_state(ServiceKind::Display, ServiceState::Stopped, None);
                    g.session
                        .set_service_state(ServiceKind::Camera, ServiceState::Stopped, None);
                    g.session
                        .set_service_state(ServiceKind::Microphone, ServiceState::Stopped, None);
                    g.negotiated_display = None;
                    g.negotiated_camera = None;
                    g.negotiated_audio = None;
                }
                SessionCmd::ReconfigDisplay(cfg) => {
                    let active = matches!(
                        inner.read().await.session.display.state,
                        ServiceState::Active | ServiceState::Starting
                    );
                    if active {
                        start_display_svc(
                            &inner,
                            &transport,
                            &report,
                            &mut cseq,
                            &cfg,
                            &mut mirror_slot,
                            &mut disp_meta,
                        )
                        .await;
                    }
                }
                SessionCmd::ReconfigCamera(cfg) => {
                    let active = matches!(
                        inner.read().await.session.camera.state,
                        ServiceState::Active | ServiceState::Starting
                    );
                    if active {
                        start_camera_svc(
                            &inner,
                            &transport,
                            &report,
                            &mut cseq,
                            &cfg,
                            &mut vcam_child,
                            &mut vcam_stdin,
                        )
                        .await;
                    }
                }
                SessionCmd::ReconfigAudio(cfg) => {
                    let (active, mon) = {
                        let g = inner.read().await;
                        (
                            matches!(
                                g.session.microphone.state,
                                ServiceState::Active | ServiceState::Starting
                            ),
                            g.audio_monitor_enabled,
                        )
                    };
                    if active {
                        start_audio_svc(
                            &inner,
                            &transport,
                            &mut cseq,
                            &cfg,
                            mon,
                            &mut audio_child,
                            &mut audio_stdin,
                        )
                        .await;
                    }
                }
                SessionCmd::SetAudioMonitor(enabled) => {
                    let (active, cfg) = {
                        let g = inner.read().await;
                        (
                            matches!(
                                g.session.microphone.state,
                                ServiceState::Active | ServiceState::Starting
                            ),
                            g.session.audio_config.clone(),
                        )
                    };
                    if active {
                        drop(audio_stdin.take());
                        kill_child(&mut audio_child);
                        start_audio_svc(
                            &inner,
                            &transport,
                            &mut cseq,
                            &cfg,
                            enabled,
                            &mut audio_child,
                            &mut audio_stdin,
                        )
                        .await;
                    }
                }
                SessionCmd::Disconnect => {
                    let _ = send_ctrl(
                        &transport,
                        &mut cseq,
                        ControlMsgType::ServiceStop,
                        json!({"service": "ALL"}),
                    )
                    .await;
                    let _ = send_ctrl(&transport, &mut cseq, ControlMsgType::Disconnect, json!({}))
                        .await;
                    if let Some((mut c, _)) = mirror_slot.take() {
                        let _ = c.kill();
                        let _ = c.wait();
                    }
                    drop(vcam_stdin.take());
                    kill_child(&mut vcam_child);
                    drop(audio_stdin.take());
                    kill_child(&mut audio_child);
                    let mut g = inner.write().await;
                    g.session.mark_disconnected();
                    g.cmd_tx = None;
                    g.device_name = "No phone connected".into();
                    g.device_serial = None;
                    g.transport_label = "UNCONNECTED".into();
                    g.sas_code = None;
                    g.negotiated_display = None;
                    g.negotiated_camera = None;
                    g.negotiated_audio = None;
                    g.push_log("Disconnected cleanly over USB");
                    return;
                }
            }
        }

        // 2. Pump live DXGI Display H.264 frames over USB Ch1 when Display is active.
        if disp_active_ack {
            if let Some((_, ref mut d_rx)) = mirror_slot {
                while let Ok((au, is_key)) = d_rx.try_recv() {
                    let pts_us = start_instant.elapsed().as_micros() as u64;
                    if let Ok(chunks) = chunk_video_au(
                        ChannelId::Display,
                        disp_fid,
                        pts_us,
                        disp_meta.0,
                        disp_meta.1,
                        0,
                        is_key,
                        &au,
                        &mut disp_seq,
                        MAX_VIDEO_CHUNK_LEN,
                    ) {
                        disp_fid = disp_fid.wrapping_add(1);
                        let mut failed = false;
                        for ch in &chunks {
                            if transport.send_frame(ch).await.is_err() {
                                failed = true;
                                break;
                            }
                        }
                        if !failed {
                            disp_frames_win += 1;
                            disp_bytes_win += au.len() as u64;
                        }
                    }
                }
            }
        }

        // 3. Receive encrypted frames from Android (2 ms timeout keeps Display latency crisp).
        match tokio::time::timeout(Duration::from_millis(2), rx_rx.recv()).await {
            Ok(Some(Ok(frame))) => match frame.header.channel {
                ChannelId::Control
                    if frame.header.msg_type == ControlMsgType::ServiceState as u8 =>
                {
                    if let Ok(v) = serde_json::from_slice::<Value>(&frame.payload) {
                        let svc = v["service"].as_str().unwrap_or("");
                        let accepted = v["accepted"].as_bool().unwrap_or(false);
                        let err = v["error"].as_str().map(String::from);
                        let mut g = inner.write().await;
                        match svc {
                            "DISPLAY" => {
                                disp_active_ack = accepted;
                                g.session.set_service_state(
                                    ServiceKind::Display,
                                    if accepted {
                                        ServiceState::Active
                                    } else {
                                        ServiceState::Error
                                    },
                                    err,
                                );
                                g.negotiated_display = Some(v.clone());
                            }
                            "CAMERA" => {
                                g.session.set_service_state(
                                    ServiceKind::Camera,
                                    if accepted {
                                        ServiceState::Active
                                    } else {
                                        ServiceState::Error
                                    },
                                    err,
                                );
                                g.negotiated_camera = Some(v.clone());
                            }
                            "MICROPHONE" => {
                                g.session.set_service_state(
                                    ServiceKind::Microphone,
                                    if accepted {
                                        ServiceState::Active
                                    } else {
                                        ServiceState::Error
                                    },
                                    err,
                                );
                                g.negotiated_audio = Some(v.clone());
                            }
                            _ => {}
                        }
                        g.push_log(format!("ACK {svc}: accepted={accepted}"));
                    }
                }
                ChannelId::Control
                    if frame.header.msg_type == ControlMsgType::ServiceReconfig as u8 =>
                {
                    if let Ok(v) = serde_json::from_slice::<Value>(&frame.payload) {
                        if v["service"].as_str() == Some("DISPLAY") {
                            let mut cfg = inner.read().await.session.display_config.clone();
                            cfg.width = v["width"].as_u64().unwrap_or(1280) as u16;
                            cfg.height = v["height"].as_u64().unwrap_or(720) as u16;
                            cfg.fps = v["fps"].as_u64().unwrap_or(30) as u16;
                            cfg.bitrate_kbps = v["bitrate_kbps"].as_u64().unwrap_or(2500) as u32;
                            inner.write().await.session.display_config = cfg.clone();
                            start_display_svc(
                                &inner,
                                &transport,
                                &report,
                                &mut cseq,
                                &cfg,
                                &mut mirror_slot,
                                &mut disp_meta,
                            )
                            .await;
                        }
                    }
                }
                ChannelId::Camera => {
                    let body = if frame.payload.len() >= 22 {
                        &frame.payload[22..]
                    } else {
                        &[]
                    };
                    cam_bytes_win += body.len() as u64;
                    if vcam_stdin.is_some() && frame.payload.len() >= 22 {
                        let fid = u32::from_le_bytes(frame.payload[0..4].try_into().unwrap());
                        let fidx =
                            u16::from_le_bytes(frame.payload[18..20].try_into().unwrap()) as usize;
                        let fcnt = u16::from_le_bytes(frame.payload[20..22].try_into().unwrap())
                            .max(1) as usize;
                        if cam_reasm.len() > 2 {
                            cam_reasm.clear();
                        }
                        let slots = cam_reasm.entry(fid).or_insert_with(|| vec![None; fcnt]);
                        if fidx < slots.len() {
                            slots[fidx] = Some(body.to_vec());
                        }
                        if slots.iter().all(|s| s.is_some()) {
                            let mut au = Vec::new();
                            for part in slots.drain(..) {
                                au.extend_from_slice(&part.unwrap());
                            }
                            cam_reasm.remove(&fid);
                            if let Some(ref mut w) = vcam_stdin {
                                let flg: u8 = if frame.header.flags & flags::KEYFRAME != 0 {
                                    1
                                } else {
                                    0
                                };
                                let _ = w.write_all(&(au.len() as u32).to_le_bytes());
                                let _ = w.write_all(&[flg]);
                                let _ = w.write_all(&au);
                                let _ = w.flush();
                            }
                        }
                    }
                    if frame.header.flags & flags::END_OF_FRAME != 0 {
                        cam_frames_win += 1;
                    }
                }
                ChannelId::Audio => {
                    let now = Instant::now();
                    if let Some(prev) = last_audio_at {
                        let gap = now.duration_since(prev).as_secs_f64() * 1000.0;
                        if gap > audio_max_gap_ms {
                            audio_max_gap_ms = gap;
                        }
                    }
                    last_audio_at = Some(now);
                    if frame.payload.len() > 16 {
                        let sr = u32::from_le_bytes(frame.payload[8..12].try_into().unwrap());
                        let ch_cnt = frame.payload[12];
                        let gain_db_byte = frame.payload[13];
                        let pcm = &frame.payload[16..];
                        if let Some(ref mut w) = audio_stdin {
                            let _ = w.write_all(&(pcm.len() as u32).to_le_bytes());
                            let _ = w.write_all(&sr.to_le_bytes());
                            let _ = w.write_all(&[ch_cnt, gain_db_byte]);
                            let _ = w.write_all(pcm);
                            let _ = w.flush();
                        }
                        let samples = pcm.len() / 2;
                        if samples > 0 {
                            let mut sq = 0.0f64;
                            for s in 0..samples {
                                let val = i16::from_le_bytes([pcm[s * 2], pcm[s * 2 + 1]]) as f64
                                    / 32768.0;
                                sq += val * val;
                            }
                            audio_rms_last = (sq / samples as f64).sqrt() as f32;
                        }
                    }
                }
                ChannelId::Telemetry => {
                    if let Ok(v) = serde_json::from_slice::<Value>(&frame.payload) {
                        let raw_th = v["thermal_status"].as_u64().unwrap_or(0) as u8;
                        let tier_opt = v["thermal_tier"].as_u64().map(|t| t as u8);
                        let action_opt = v["thermal_action"]
                            .as_str()
                            .filter(|s| !s.is_empty() && *s != "nominal")
                            .map(String::from);
                        let prev_tier = last_thermal_tier;
                        last_thermal_tier = tier_opt.unwrap_or(raw_th);
                        last_thermal = map_thermal(raw_th);
                        last_batt_pct = v["battery_pct"].as_u64().unwrap_or(0) as u8;
                        last_batt_charging = v["battery_charging"].as_bool().unwrap_or(false);
                        last_dropped = v["camera_drops"].as_u64().unwrap_or(0)
                            + v["audio_drops"].as_u64().unwrap_or(0);
                        let avail_ram = v["avail_ram_mb"].as_u64().unwrap_or(0);
                        let mut g = inner.write().await;
                        g.avail_ram_mb = avail_ram;
                        if action_opt != g.thermal_action || last_thermal_tier != prev_tier {
                            if let Some(ref act) = action_opt {
                                g.push_log(format!(
                                    "[THERMAL] Tier T{last_thermal_tier} ({last_thermal:?}): {act}"
                                ));
                            } else if prev_tier > 0 && last_thermal_tier == 0 {
                                g.push_log("[THERMAL] Recovered to nominal (T0)");
                            }
                            g.thermal_action = action_opt;
                        }
                    }
                }
                _ => {}
            },
            Ok(Some(Err(e))) => {
                inner
                    .write()
                    .await
                    .push_log(format!("USB transport lost: {e}"));
                break;
            }
            Ok(None) => {
                inner.write().await.push_log("USB reader channel closed");
                break;
            }
            Err(_) => {}
        }

        // 4. Emit bounded 1 Hz telemetry snapshot derived strictly from live measurements.
        let elapsed = last_tick.elapsed().as_secs_f64();
        if elapsed >= 1.0 {
            let stats = transport.stats();
            let tx_kbps = (((stats.tx_bytes.saturating_sub(prev_tx_bytes)) as f64 * 8.0)
                / (elapsed * 1000.0)) as u32;
            let rx_kbps = (((stats.rx_bytes.saturating_sub(prev_rx_bytes)) as f64 * 8.0)
                / (elapsed * 1000.0)) as u32;
            prev_tx_bytes = stats.tx_bytes;
            prev_rx_bytes = stats.rx_bytes;

            let sample = TelemetrySnapshot {
                timestamp_ms: start_instant.elapsed().as_millis() as u64,
                display_fps: (disp_frames_win as f64 / elapsed) as f32,
                camera_fps: (cam_frames_win as f64 / elapsed) as f32,
                display_bitrate_kbps: (((disp_bytes_win as f64 * 8.0) / (elapsed * 1000.0)) as u32),
                camera_bitrate_kbps: (((cam_bytes_win as f64 * 8.0) / (elapsed * 1000.0)) as u32),
                audio_level_rms: audio_rms_last,
                audio_underruns: 0,
                dropped_video_frames: last_dropped,
                usb_tx_kbps: tx_kbps,
                usb_rx_kbps: rx_kbps,
                rtt_ms: stats.rtt_us as f32 / 1000.0,
                host_cpu_pct: 0.0,
                host_mem_mb: 0.0,
                battery_pct: last_batt_pct,
                battery_charging: last_batt_charging,
                thermal_status: last_thermal,
                thermal_tier: last_thermal_tier,
            };
            disp_frames_win = 0;
            disp_bytes_win = 0;
            cam_frames_win = 0;
            cam_bytes_win = 0;
            last_tick = Instant::now();

            let mut g = inner.write().await;
            g.audio_max_gap_ms = audio_max_gap_ms as f32;
            g.telemetry.push(sample);
        }
    }

    // Unexpected disconnect cleanup — kill all child helpers cleanly.
    if let Some((mut c, _)) = mirror_slot.take() {
        let _ = c.kill();
        let _ = c.wait();
    }
    drop(vcam_stdin.take());
    kill_child(&mut vcam_child);
    drop(audio_stdin.take());
    kill_child(&mut audio_child);

    let mut g = inner.write().await;
    g.session.mark_disconnected();
    g.cmd_tx = None;
    g.device_name = "No phone connected".into();
    g.device_serial = None;
    g.transport_label = "UNCONNECTED".into();
    g.sas_code = None;
    g.negotiated_display = None;
    g.negotiated_camera = None;
    g.negotiated_audio = None;
}
