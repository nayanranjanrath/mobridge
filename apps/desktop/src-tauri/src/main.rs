#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use std::sync::Arc;

use mobridge_host::HostRuntime;
use mobridge_session::SessionSnapshot;
use mobridge_telemetry::TelemetrySnapshot;
use tauri::State;

struct AppState {
    host: Arc<HostRuntime>,
}

#[tauri::command]
async fn get_session_snapshot(state: State<'_, AppState>) -> Result<SessionSnapshot, String> {
    Ok(state.host.snapshot().await)
}

#[tauri::command]
async fn enable_all(state: State<'_, AppState>) -> Result<SessionSnapshot, String> {
    Ok(state.host.enable_all().await)
}

#[tauri::command]
async fn disable_all(state: State<'_, AppState>) -> Result<SessionSnapshot, String> {
    Ok(state.host.disable_all().await)
}

#[tauri::command]
async fn get_latest_telemetry(
    state: State<'_, AppState>,
) -> Result<Option<TelemetrySnapshot>, String> {
    Ok(state.host.latest_telemetry().await)
}

fn main() {
    let host = Arc::new(HostRuntime::new());
    tauri::Builder::default()
        .manage(AppState { host })
        .invoke_handler(tauri::generate_handler![
            get_session_snapshot,
            enable_all,
            disable_all,
            get_latest_telemetry
        ])
        .run(tauri::generate_context!())
        .expect("failed to start MoBridge desktop application");
}
