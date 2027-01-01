#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use std::sync::Arc;

use mobridge_host::{BridgeUiSnapshot, DiscoveredDevice, HostRuntime};
use mobridge_media::{AudioConfig, CameraConfig, DisplayConfig};
use mobridge_session::{ServiceKind, SessionSnapshot};
use mobridge_telemetry::TelemetrySnapshot;
use tauri::{RunEvent, State};

struct AppState {
    host: Arc<HostRuntime>,
}

#[tauri::command]
async fn get_session_snapshot(state: State<'_, AppState>) -> Result<SessionSnapshot, String> {
    Ok(state.host.snapshot().await)
}

#[tauri::command]
async fn get_bridge_state(state: State<'_, AppState>) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.ui_snapshot().await)
}

#[tauri::command]
async fn list_usb_devices(state: State<'_, AppState>) -> Result<Vec<DiscoveredDevice>, String> {
    let host = Arc::clone(&state.host);
    tokio::task::spawn_blocking(move || host.list_usb_devices())
        .await
        .map_err(|e| format!("USB scan task failed: {e}"))?
}

#[tauri::command]
async fn connect_usb(
    state: State<'_, AppState>,
    serial: Option<String>,
) -> Result<BridgeUiSnapshot, String> {
    state.host.connect_usb(serial).await
}

#[tauri::command]
async fn disconnect_usb(state: State<'_, AppState>) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.disconnect().await)
}

#[tauri::command]
async fn set_service(
    state: State<'_, AppState>,
    kind: ServiceKind,
    enabled: bool,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.set_service(kind, enabled).await)
}

#[tauri::command]
async fn enable_all(state: State<'_, AppState>) -> Result<BridgeUiSnapshot, String> {
    let _ = state.host.enable_all().await;
    Ok(state.host.ui_snapshot().await)
}

#[tauri::command]
async fn disable_all(state: State<'_, AppState>) -> Result<BridgeUiSnapshot, String> {
    let _ = state.host.disable_all().await;
    Ok(state.host.ui_snapshot().await)
}

#[tauri::command]
async fn update_display_config(
    state: State<'_, AppState>,
    config: DisplayConfig,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.update_display_config(config).await)
}

#[tauri::command]
async fn update_camera_config(
    state: State<'_, AppState>,
    config: CameraConfig,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.update_camera_config(config).await)
}

#[tauri::command]
async fn update_audio_config(
    state: State<'_, AppState>,
    config: AudioConfig,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.update_audio_config(config).await)
}

#[tauri::command]
async fn set_audio_monitor(
    state: State<'_, AppState>,
    enabled: bool,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.set_audio_monitor(enabled).await)
}

#[tauri::command]
async fn set_smart_thermal_mode(
    state: State<'_, AppState>,
    enabled: bool,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.set_smart_thermal_mode(enabled).await)
}

#[tauri::command]
async fn set_usb_only(
    state: State<'_, AppState>,
    enabled: bool,
) -> Result<BridgeUiSnapshot, String> {
    Ok(state.host.set_usb_only(enabled).await)
}

#[tauri::command]
async fn trust_current_peer(state: State<'_, AppState>) -> Result<BridgeUiSnapshot, String> {
    state.host.trust_current_peer().await
}

#[tauri::command]
async fn revoke_paired_peer(
    state: State<'_, AppState>,
    device_id: String,
) -> Result<BridgeUiSnapshot, String> {
    state.host.revoke_paired_peer(device_id).await
}

#[tauri::command]
async fn get_latest_telemetry(
    state: State<'_, AppState>,
) -> Result<Option<TelemetrySnapshot>, String> {
    Ok(state.host.latest_telemetry().await)
}

fn main() {
    let host = Arc::new(HostRuntime::new());
    let host_for_exit = Arc::clone(&host);

    let app = tauri::Builder::default()
        .manage(AppState { host })
        .invoke_handler(tauri::generate_handler![
            get_session_snapshot,
            get_bridge_state,
            list_usb_devices,
            connect_usb,
            disconnect_usb,
            set_service,
            enable_all,
            disable_all,
            update_display_config,
            update_camera_config,
            update_audio_config,
            set_audio_monitor,
            set_smart_thermal_mode,
            set_usb_only,
            trust_current_peer,
            revoke_paired_peer,
            get_latest_telemetry
        ])
        .build(tauri::generate_context!())
        .expect("failed to build MoBridge desktop application");

    app.run(move |_handle, event| {
        if matches!(event, RunEvent::Exit) {
            let h = Arc::clone(&host_for_exit);
            tauri::async_runtime::block_on(async move {
                let _ = h.disconnect().await;
            });
        }
    });
}
