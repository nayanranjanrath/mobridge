//! Bounded telemetry snapshot structures (zero raw media payloads).

use std::collections::VecDeque;

use serde::{Deserialize, Serialize};

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum ThermalStatus {
    #[default]
    None = 0,
    Light = 1,
    Moderate = 2,
    Severe = 3,
    Critical = 4,
    Emergency = 5,
    Shutdown = 6,
}

#[derive(Debug, Default, Clone, Serialize, Deserialize)]
pub struct TelemetrySnapshot {
    pub timestamp_ms: u64,
    pub display_fps: f32,
    pub camera_fps: f32,
    pub display_bitrate_kbps: u32,
    pub camera_bitrate_kbps: u32,
    pub audio_level_rms: f32,
    pub audio_underruns: u64,
    pub dropped_video_frames: u64,
    pub usb_tx_kbps: u32,
    pub usb_rx_kbps: u32,
    pub rtt_ms: f32,
    pub host_cpu_pct: f32,
    pub host_mem_mb: f32,
    pub battery_pct: u8,
    pub battery_charging: bool,
    pub thermal_status: ThermalStatus,
    pub thermal_tier: u8,
}

/// Fixed-capacity ring storing recent telemetry samples without unbounded growth.
pub struct TelemetryRing {
    cap: usize,
    samples: VecDeque<TelemetrySnapshot>,
}

impl TelemetryRing {
    pub fn new(cap: usize) -> Self {
        Self {
            cap: cap.max(1),
            samples: VecDeque::with_capacity(cap.max(1)),
        }
    }

    pub fn push(&mut self, sample: TelemetrySnapshot) {
        if self.samples.len() >= self.cap {
            self.samples.pop_front();
        }
        self.samples.push_back(sample);
    }

    pub fn latest(&self) -> Option<&TelemetrySnapshot> {
        self.samples.back()
    }

    pub fn len(&self) -> usize {
        self.samples.len()
    }

    pub fn is_empty(&self) -> bool {
        self.samples.is_empty()
    }
}
