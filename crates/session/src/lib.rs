//! Global & independent per-service state machines.
//!
//! Guarantee: starting, stopping, reconfiguring, or faulting one service
//! never tears down the other two healthy services.

use mobridge_media::{AudioConfig, CameraConfig, DisplayConfig};
use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum ServiceKind {
    Display,
    Camera,
    Microphone,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum GlobalState {
    Disconnected,
    Discovered,
    Authenticating,
    ConnectedIdle,
    ActivePartial,
    ActiveAll,
    Recovering,
    Disconnecting,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum ServiceState {
    Stopped,
    Starting,
    Active,
    Reconfiguring,
    Error,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ServiceStatus {
    pub state: ServiceState,
    pub last_error: Option<String>,
}

impl Default for ServiceStatus {
    fn default() -> Self {
        Self {
            state: ServiceState::Stopped,
            last_error: None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SessionSnapshot {
    pub session_id: u64,
    pub global_state: GlobalState,
    pub display: ServiceStatus,
    pub camera: ServiceStatus,
    pub microphone: ServiceStatus,
    pub display_config: DisplayConfig,
    pub camera_config: CameraConfig,
    pub audio_config: AudioConfig,
    pub smart_thermal_mode: bool,
    pub usb_only: bool,
}

pub struct SessionManager {
    pub session_id: u64,
    connected: bool,
    authenticating: bool,
    recovering: bool,
    disconnecting: bool,
    pub display: ServiceStatus,
    pub camera: ServiceStatus,
    pub microphone: ServiceStatus,
    pub display_config: DisplayConfig,
    pub camera_config: CameraConfig,
    pub audio_config: AudioConfig,
    pub smart_thermal_mode: bool,
    pub usb_only: bool,
}

impl Default for SessionManager {
    fn default() -> Self {
        Self {
            session_id: 0,
            connected: false,
            authenticating: false,
            recovering: false,
            disconnecting: false,
            display: ServiceStatus::default(),
            camera: ServiceStatus::default(),
            microphone: ServiceStatus::default(),
            display_config: DisplayConfig::default(),
            camera_config: CameraConfig::default(),
            audio_config: AudioConfig::default(),
            smart_thermal_mode: true,
            usb_only: true,
        }
    }
}

impl SessionManager {
    pub fn mark_connected(&mut self, session_id: u64) {
        self.session_id = session_id;
        self.connected = true;
        self.authenticating = false;
        self.recovering = false;
        self.disconnecting = false;
    }

    pub fn mark_disconnected(&mut self) {
        self.connected = false;
        self.authenticating = false;
        self.recovering = false;
        self.disconnecting = false;
        self.display = ServiceStatus::default();
        self.camera = ServiceStatus::default();
        self.microphone = ServiceStatus::default();
    }

    pub fn set_service_state(
        &mut self,
        kind: ServiceKind,
        state: ServiceState,
        err: Option<String>,
    ) {
        let slot = match kind {
            ServiceKind::Display => &mut self.display,
            ServiceKind::Camera => &mut self.camera,
            ServiceKind::Microphone => &mut self.microphone,
        };
        slot.state = state;
        slot.last_error = if state == ServiceState::Error {
            err
        } else {
            None
        };
    }

    pub fn active_bitmask(&self) -> u8 {
        let mut mask = 0u8;
        if self.display.state == ServiceState::Active {
            mask |= 0b100;
        }
        if self.camera.state == ServiceState::Active {
            mask |= 0b010;
        }
        if self.microphone.state == ServiceState::Active {
            mask |= 0b001;
        }
        mask
    }

    pub fn global_state(&self) -> GlobalState {
        if self.disconnecting {
            return GlobalState::Disconnecting;
        }
        if self.recovering {
            return GlobalState::Recovering;
        }
        if self.authenticating {
            return GlobalState::Authenticating;
        }
        if !self.connected {
            return GlobalState::Disconnected;
        }
        match self.active_bitmask() {
            0b000 => GlobalState::ConnectedIdle,
            0b111 => GlobalState::ActiveAll,
            _ => GlobalState::ActivePartial,
        }
    }

    pub fn snapshot(&self) -> SessionSnapshot {
        SessionSnapshot {
            session_id: self.session_id,
            global_state: self.global_state(),
            display: self.display.clone(),
            camera: self.camera.clone(),
            microphone: self.microphone.clone(),
            display_config: self.display_config.clone(),
            camera_config: self.camera_config.clone(),
            audio_config: self.audio_config.clone(),
            smart_thermal_mode: self.smart_thermal_mode,
            usb_only: self.usb_only,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn all_seven_active_combinations_and_isolation() {
        let mut sm = SessionManager::default();
        sm.mark_connected(1);
        assert_eq!(sm.global_state(), GlobalState::ConnectedIdle);

        for mask in 1u8..=7u8 {
            sm.set_service_state(
                ServiceKind::Display,
                if mask & 0b100 != 0 {
                    ServiceState::Active
                } else {
                    ServiceState::Stopped
                },
                None,
            );
            sm.set_service_state(
                ServiceKind::Camera,
                if mask & 0b010 != 0 {
                    ServiceState::Active
                } else {
                    ServiceState::Stopped
                },
                None,
            );
            sm.set_service_state(
                ServiceKind::Microphone,
                if mask & 0b001 != 0 {
                    ServiceState::Active
                } else {
                    ServiceState::Stopped
                },
                None,
            );
            assert_eq!(sm.active_bitmask(), mask);
            let expected = if mask == 0b111 {
                GlobalState::ActiveAll
            } else {
                GlobalState::ActivePartial
            };
            assert_eq!(sm.global_state(), expected);
        }

        // Camera failure must NOT affect Display or Microphone.
        sm.set_service_state(
            ServiceKind::Camera,
            ServiceState::Error,
            Some("encoder lost".into()),
        );
        assert_eq!(sm.display.state, ServiceState::Active);
        assert_eq!(sm.microphone.state, ServiceState::Active);
        assert_eq!(sm.global_state(), GlobalState::ActivePartial);
    }
}
