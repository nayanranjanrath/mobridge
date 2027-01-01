//! Independent media profile types and lossless codec dimension alignment.

pub mod capability;

use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum CameraLens {
    Front,
    Rear,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum BitratePreset {
    Auto,
    Low,
    Balanced,
    High,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum DisplayPreset {
    PowerSaver, // 1280x720 @ 30
    Balanced,   // 1920x1080 @ 30
    Smooth,     // 1920x1080 @ 60
    Custom,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum AudioFormatMode {
    PcmS16Le,
    Opus,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct CodedVideoDimensions {
    /// Visible frame dimensions that the user and receiver must preserve.
    pub visible_width: u16,
    pub visible_height: u16,
    /// Padded dimensions submitted to the hardware codec (always >= visible).
    pub coded_width: u16,
    pub coded_height: u16,
    /// Right/bottom padding pixels to crop out via SPS frame cropping / display rect.
    pub crop_right: u16,
    pub crop_bottom: u16,
}

/// Computes padded coded dimensions without silently cropping visible pixels.
///
/// Example: `854×480` on a `16×16`-aligned hardware encoder yields:
/// - `coded_width = 864`, `coded_height = 480`
/// - `visible_width = 854`, `visible_height = 480`
/// - `crop_right = 10`, `crop_bottom = 0`
pub fn compute_coded_dimensions(
    visible_width: u16,
    visible_height: u16,
    width_alignment: u16,
    height_alignment: u16,
) -> CodedVideoDimensions {
    let w_align = width_alignment.max(1);
    let h_align = height_alignment.max(1);
    let coded_width = visible_width.div_ceil(w_align) * w_align;
    let coded_height = visible_height.div_ceil(h_align) * h_align;
    CodedVideoDimensions {
        visible_width,
        visible_height,
        coded_width,
        coded_height,
        crop_right: coded_width - visible_width,
        crop_bottom: coded_height - visible_height,
    }
}

/// Selects the best natively supported camera output size without silent cropping:
/// 1. Exact match to target `(w, h)`.
/// 2. Smallest supported size >= target `(w, h)` (for GPU downscaling).
/// 3. Largest supported size <= target `(w, h)` as fallback.
pub fn negotiate_supported_size(
    target_w: u16,
    target_h: u16,
    supported: &[(u16, u16)],
) -> Option<(u16, u16)> {
    if supported.is_empty() {
        return None;
    }
    if let Some(&exact) = supported
        .iter()
        .find(|&&(w, h)| w == target_w && h == target_h)
    {
        return Some(exact);
    }
    let upscaled = supported
        .iter()
        .copied()
        .filter(|&(w, h)| w >= target_w && h >= target_h)
        .min_by_key(|&(w, h)| u32::from(w) * u32::from(h));
    if upscaled.is_some() {
        return upscaled;
    }
    supported
        .iter()
        .copied()
        .max_by_key(|&(w, h)| u32::from(w) * u32::from(h))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
pub enum DisplayScaleMode {
    #[default]
    Smart,
    Full,
    Fit,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DisplayConfig {
    pub preset: DisplayPreset,
    pub width: u16,
    pub height: u16,
    pub fps: u16,
    pub bitrate_kbps: u32,
    pub adaptive: bool,
    #[serde(default)]
    pub scale_mode: DisplayScaleMode,
}

impl Default for DisplayConfig {
    fn default() -> Self {
        Self {
            preset: DisplayPreset::PowerSaver,
            width: 1280,
            height: 720,
            fps: 30,
            bitrate_kbps: 2000,
            adaptive: true,
            scale_mode: DisplayScaleMode::Smart,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CameraConfig {
    pub lens: CameraLens,
    pub width: u16,
    pub height: u16,
    pub fps: u16,
    pub bitrate_kbps: u32,
    pub bitrate_preset: BitratePreset,
    pub auto_quality: bool,
    #[serde(default = "default_smooth_fps")]
    pub smooth_fps: bool,
    pub rotation_deg: u16,
}

fn default_smooth_fps() -> bool {
    true
}

impl Default for CameraConfig {
    fn default() -> Self {
        Self {
            lens: CameraLens::Rear,
            width: 854,
            height: 480,
            fps: 30,
            bitrate_kbps: 900,
            bitrate_preset: BitratePreset::Balanced,
            auto_quality: true,
            smooth_fps: true,
            rotation_deg: 0,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AudioConfig {
    pub sample_rate_hz: u32,
    pub channels: u8,
    pub codec: AudioFormatMode,
    pub gain_db: f32,
    pub noise_suppression: bool,
}

impl Default for AudioConfig {
    fn default() -> Self {
        Self {
            sample_rate_hz: 48_000,
            channels: 1,
            codec: AudioFormatMode::PcmS16Le,
            gain_db: 0.0,
            noise_suppression: false,
        }
    }
}

/// Suggested bitrate ranges (kbps) matching the MoBridge camera spec.
pub fn camera_bitrate_range_kbps(height: u16) -> (u32, u32) {
    match height {
        0..=360 => (300, 800),
        361..=480 => (500, 1200),
        481..=720 => (1000, 3000),
        _ => (2000, 6000),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pads_854x480_instead_of_silently_cropping() {
        let d = compute_coded_dimensions(854, 480, 16, 16);
        assert_eq!(d.visible_width, 854);
        assert_eq!(d.visible_height, 480);
        assert_eq!(d.coded_width, 864);
        assert_eq!(d.coded_height, 480);
        assert_eq!(d.crop_right, 10);
        assert_eq!(d.crop_bottom, 0);
    }

    #[test]
    fn negotiates_smallest_covering_native_size_when_exact_missing() {
        let sizes = [(640, 480), (1280, 720), (1920, 1080)];
        assert_eq!(
            negotiate_supported_size(854, 480, &sizes),
            Some((1280, 720))
        );
        assert_eq!(
            negotiate_supported_size(1280, 720, &sizes),
            Some((1280, 720))
        );
    }
}
