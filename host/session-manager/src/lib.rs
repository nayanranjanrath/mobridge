//! MoBridge Windows Host Service orchestration entry point.
//!
//! Coordinates USB transport, pairing/session state, independent media bridges,
//! and IPC commands for the Tauri 2 desktop UI.

use std::sync::Arc;

use mobridge_session::{ServiceKind, ServiceState, SessionManager, SessionSnapshot};
use mobridge_telemetry::{TelemetryRing, TelemetrySnapshot};
use tokio::sync::RwLock;

pub struct HostRuntime {
    session: Arc<RwLock<SessionManager>>,
    telemetry: Arc<RwLock<TelemetryRing>>,
}

impl Default for HostRuntime {
    fn default() -> Self {
        Self::new()
    }
}

impl HostRuntime {
    pub fn new() -> Self {
        Self {
            session: Arc::new(RwLock::new(SessionManager::default())),
            telemetry: Arc::new(RwLock::new(TelemetryRing::new(120))),
        }
    }

    pub async fn snapshot(&self) -> SessionSnapshot {
        self.session.read().await.snapshot()
    }

    pub async fn enable_all(&self) -> SessionSnapshot {
        let mut s = self.session.write().await;
        s.set_service_state(ServiceKind::Display, ServiceState::Starting, None);
        s.set_service_state(ServiceKind::Camera, ServiceState::Starting, None);
        s.set_service_state(ServiceKind::Microphone, ServiceState::Starting, None);
        s.snapshot()
    }

    pub async fn disable_all(&self) -> SessionSnapshot {
        let mut s = self.session.write().await;
        s.set_service_state(ServiceKind::Display, ServiceState::Stopped, None);
        s.set_service_state(ServiceKind::Camera, ServiceState::Stopped, None);
        s.set_service_state(ServiceKind::Microphone, ServiceState::Stopped, None);
        s.snapshot()
    }

    pub async fn record_telemetry(&self, sample: TelemetrySnapshot) {
        self.telemetry.write().await.push(sample);
    }

    pub async fn latest_telemetry(&self) -> Option<TelemetrySnapshot> {
        self.telemetry.read().await.latest().cloned()
    }
}
