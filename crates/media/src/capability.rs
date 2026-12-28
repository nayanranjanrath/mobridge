//! Universal, manufacturer-independent Android capability negotiation schema.
//!
//! No device model names, OEM checks, or hardcoded codec names exist here.
//! All options displayed by Windows must be derived from a live `DeviceCapabilityReport`
//! and validated/negotiated by the connected phone before activation.

use serde::{Deserialize, Serialize};

use crate::{compute_coded_dimensions, negotiate_supported_size, AudioFormatMode, CameraLens};

/// Explicit compatibility classification for every media configuration.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum CompatibilityLevel {
    /// Advertised by Camera2 / MediaCodecList individually (not yet tested together).
    HardwareSupported,
    /// Validated and accepted by the phone's codec/camera session negotiator.
    RuntimeNegotiated,
    /// Verified sustainable while Display + Camera + Microphone run simultaneously.
    ConcurrentlyTested,
    /// Outside reported/verified concurrent bounds; requires explicit user warning & opt-in.
    ExperimentalUnverified,
}

/// Top-level quality operating modes (thermal/hardware safety always remains active).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum QualityMode {
    Auto,
    PowerSaver,
    Balanced,
    HighQuality,
    CustomManual,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct VideoSizeOption {
    pub visible_width: u16,
    pub visible_height: u16,
    pub coded_width: u16,
    pub coded_height: u16,
    pub crop_right: u16,
    pub crop_bottom: u16,
    pub supported_fps: Vec<u16>,
    pub compatibility: CompatibilityLevel,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CodecCapability {
    pub name: String,
    pub mime: String,
    pub is_encoder: bool,
    pub is_hardware_accelerated: bool,
    pub width_alignment: u16,
    pub height_alignment: u16,
    pub min_width: u16,
    pub max_width: u16,
    pub min_height: u16,
    pub max_height: u16,
    pub max_instances: u16,
    pub performance_points: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct CameraCapability {
    pub camera_id: String,
    pub lens: CameraLens,
    pub hardware_level: String,
    pub sensor_orientation_deg: u16,
    pub fps_ranges: Vec<[u16; 2]>,
    pub sizes: Vec<VideoSizeOption>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct AudioCapability {
    pub sample_rates_hz: Vec<u32>,
    pub mono_supported: bool,
    pub stereo_supported: bool,
    pub opus_encoder_available: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct DeviceCapabilityReport {
    pub schema_version: u8,
    pub device_model: String,
    pub android_release: String,
    pub sdk_int: u32,
    pub total_ram_mb: u64,
    pub avail_ram_mb: u64,
    pub is_low_ram_device: bool,
    pub thermal_status: u8,
    pub battery_pct: i8,
    pub battery_charging: bool,
    pub usb_only_capable: bool,
    pub cameras: Vec<CameraCapability>,
    pub video_encoders: Vec<CodecCapability>,
    pub video_decoders: Vec<CodecCapability>,
    pub audio: AudioCapability,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct NegotiatedVideoConfig {
    pub visible_width: u16,
    pub visible_height: u16,
    pub coded_width: u16,
    pub coded_height: u16,
    pub crop_right: u16,
    pub crop_bottom: u16,
    pub fps: u16,
    pub bitrate_kbps: u32,
    pub codec_name: String,
    pub compatibility: CompatibilityLevel,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct NegotiatedAudioConfig {
    pub sample_rate_hz: u32,
    pub channels: u8,
    pub codec: AudioFormatMode,
    pub compatibility: CompatibilityLevel,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConfigAck<T> {
    pub accepted: bool,
    pub actual: Option<T>,
    pub warning: Option<String>,
    pub error: Option<String>,
}

/// Generic camera selector working on ANY Android phone's `DeviceCapabilityReport`.
/// Never checks device brand/model names; selects strictly from advertised hardware capabilities.
pub fn select_camera_profile(
    report: &DeviceCapabilityReport,
    preferred_lens: CameraLens,
    target_w: u16,
    target_h: u16,
    target_fps: u16,
    bitrate_kbps: u32,
    allow_experimental: bool,
) -> ConfigAck<NegotiatedVideoConfig> {
    let Some(encoder) = report
        .video_encoders
        .iter()
        .find(|c| c.mime.eq_ignore_ascii_case("video/avc") && c.is_hardware_accelerated)
    else {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some("No hardware H.264 encoder reported by device".into()),
        };
    };

    let cam = report
        .cameras
        .iter()
        .find(|c| c.lens == preferred_lens)
        .or_else(|| report.cameras.first());
    let Some(cam) = cam else {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some("No cameras reported by device".into()),
        };
    };

    let raw_sizes: Vec<(u16, u16)> = cam
        .sizes
        .iter()
        .map(|s| (s.visible_width, s.visible_height))
        .collect();
    let Some((sel_w, sel_h)) = negotiate_supported_size(target_w, target_h, &raw_sizes) else {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some("Camera reported no video output sizes".into()),
        };
    };

    let size_opt = cam
        .sizes
        .iter()
        .find(|s| s.visible_width == sel_w && s.visible_height == sel_h)
        .expect("negotiated size must exist");

    let coded = compute_coded_dimensions(
        sel_w,
        sel_h,
        encoder.width_alignment,
        encoder.height_alignment,
    );
    if coded.coded_width > encoder.max_width || coded.coded_height > encoder.max_height {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some(format!(
                "Coded size {}x{} exceeds encoder max {}x{}",
                coded.coded_width, coded.coded_height, encoder.max_width, encoder.max_height
            )),
        };
    }

    let fps_supported = size_opt.supported_fps.contains(&target_fps);
    let max_supported_fps = size_opt.supported_fps.iter().copied().max().unwrap_or(30);
    if !fps_supported && !allow_experimental {
        return ConfigAck {
            accepted: true,
            actual: Some(NegotiatedVideoConfig {
                visible_width: coded.visible_width,
                visible_height: coded.visible_height,
                coded_width: coded.coded_width,
                coded_height: coded.coded_height,
                crop_right: coded.crop_right,
                crop_bottom: coded.crop_bottom,
                fps: max_supported_fps.min(target_fps),
                bitrate_kbps,
                codec_name: encoder.name.clone(),
                compatibility: size_opt.compatibility,
            }),
            warning: Some(format!(
                "Requested {target_fps} FPS not advertised; negotiated {} FPS instead",
                max_supported_fps.min(target_fps)
            )),
            error: None,
        };
    }

    let (compat, warning) = if !fps_supported && allow_experimental {
        (
            CompatibilityLevel::ExperimentalUnverified,
            Some(format!(
                "Experimental: {target_fps} FPS is outside advertised camera range"
            )),
        )
    } else if sel_w != target_w || sel_h != target_h {
        (
            size_opt.compatibility,
            Some(format!(
                "Requested {target_w}x{target_h}; negotiated native {sel_w}x{sel_h} (coded {}x{})",
                coded.coded_width, coded.coded_height
            )),
        )
    } else {
        (size_opt.compatibility, None)
    };

    ConfigAck {
        accepted: true,
        actual: Some(NegotiatedVideoConfig {
            visible_width: coded.visible_width,
            visible_height: coded.visible_height,
            coded_width: coded.coded_width,
            coded_height: coded.coded_height,
            crop_right: coded.crop_right,
            crop_bottom: coded.crop_bottom,
            fps: target_fps,
            bitrate_kbps,
            codec_name: encoder.name.clone(),
            compatibility: compat,
        }),
        warning,
        error: None,
    }
}

/// Generic display decoder selector working on ANY Android phone's `DeviceCapabilityReport`.
pub fn select_display_profile(
    report: &DeviceCapabilityReport,
    target_w: u16,
    target_h: u16,
    target_fps: u16,
    bitrate_kbps: u32,
) -> ConfigAck<NegotiatedVideoConfig> {
    let Some(decoder) = report
        .video_decoders
        .iter()
        .find(|c| c.mime.eq_ignore_ascii_case("video/avc") && c.is_hardware_accelerated)
    else {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some("No hardware H.264 decoder reported by device".into()),
        };
    };

    let coded = compute_coded_dimensions(
        target_w,
        target_h,
        decoder.width_alignment,
        decoder.height_alignment,
    );
    if coded.coded_width > decoder.max_width || coded.coded_height > decoder.max_height {
        return ConfigAck {
            accepted: false,
            actual: None,
            warning: None,
            error: Some(format!(
                "Display {}x{} exceeds decoder max {}x{}",
                coded.coded_width, coded.coded_height, decoder.max_width, decoder.max_height
            )),
        };
    }

    ConfigAck {
        accepted: true,
        actual: Some(NegotiatedVideoConfig {
            visible_width: coded.visible_width,
            visible_height: coded.visible_height,
            coded_width: coded.coded_width,
            coded_height: coded.coded_height,
            crop_right: coded.crop_right,
            crop_bottom: coded.crop_bottom,
            fps: target_fps,
            bitrate_kbps,
            codec_name: decoder.name.clone(),
            compatibility: CompatibilityLevel::HardwareSupported,
        }),
        warning: None,
        error: None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_phone(max_fps: u16, sizes: Vec<(u16, u16)>, alignment: u16) -> DeviceCapabilityReport {
        DeviceCapabilityReport {
            schema_version: 1,
            device_model: "GenericTestPhone".into(),
            android_release: "14".into(),
            sdk_int: 34,
            total_ram_mb: 6144,
            avail_ram_mb: 3072,
            is_low_ram_device: false,
            thermal_status: 0,
            battery_pct: 90,
            battery_charging: true,
            usb_only_capable: true,
            cameras: vec![CameraCapability {
                camera_id: "0".into(),
                lens: CameraLens::Rear,
                hardware_level: "FULL".into(),
                sensor_orientation_deg: 90,
                fps_ranges: vec![[15, 15], [5, max_fps], [max_fps, max_fps]],
                sizes: sizes
                    .into_iter()
                    .map(|(w, h)| VideoSizeOption {
                        visible_width: w,
                        visible_height: h,
                        coded_width: w.div_ceil(alignment) * alignment,
                        coded_height: h.div_ceil(alignment) * alignment,
                        crop_right: (w.div_ceil(alignment) * alignment) - w,
                        crop_bottom: (h.div_ceil(alignment) * alignment) - h,
                        supported_fps: if max_fps >= 60 {
                            vec![15, 24, 30, 60]
                        } else {
                            vec![15, 24, 30]
                        },
                        compatibility: CompatibilityLevel::HardwareSupported,
                    })
                    .collect(),
            }],
            video_encoders: vec![CodecCapability {
                name: "generic.hw.avc.enc".into(),
                mime: "video/avc".into(),
                is_encoder: true,
                is_hardware_accelerated: true,
                width_alignment: alignment,
                height_alignment: alignment,
                min_width: 160,
                max_width: 2560,
                min_height: 160,
                max_height: 1440,
                max_instances: 8,
                performance_points: vec!["1920x1080@30".into()],
            }],
            video_decoders: vec![CodecCapability {
                name: "generic.hw.avc.dec".into(),
                mime: "video/avc".into(),
                is_encoder: false,
                is_hardware_accelerated: true,
                width_alignment: 16,
                height_alignment: 16,
                min_width: 64,
                max_width: 2560,
                min_height: 64,
                max_height: 1440,
                max_instances: 8,
                performance_points: vec!["1920x1080@30".into()],
            }],
            audio: AudioCapability {
                sample_rates_hz: vec![48_000, 44_100],
                mono_supported: true,
                stereo_supported: false,
                opus_encoder_available: true,
            },
        }
    }

    #[test]
    fn budget_phone_caps_fps_and_preserves_dimensions_without_hardcoding() {
        let budget = make_phone(30, vec![(800, 480), (1280, 720)], 16);
        let ack = select_camera_profile(&budget, CameraLens::Rear, 854, 480, 60, 900, false);
        assert!(ack.accepted);
        let actual = ack.actual.unwrap();
        assert_eq!(actual.visible_width, 1280);
        assert_eq!(actual.visible_height, 720);
        assert_eq!(actual.fps, 30);
        assert!(ack.warning.is_some());
    }

    #[test]
    fn flagship_phone_grants_1080p60_and_experimental_flag_marks_unverified() {
        let flagship = make_phone(60, vec![(1280, 720), (1920, 1080)], 16);
        let ack = select_camera_profile(&flagship, CameraLens::Rear, 1920, 1080, 60, 4000, false);
        assert!(ack.accepted);
        let actual = ack.actual.unwrap();
        assert_eq!(actual.fps, 60);
        assert_eq!(actual.compatibility, CompatibilityLevel::HardwareSupported);

        let budget = make_phone(30, vec![(800, 480), (1280, 720)], 16);
        let exp = select_camera_profile(&budget, CameraLens::Rear, 1280, 720, 60, 2000, true);
        assert!(exp.accepted);
        assert_eq!(
            exp.actual.unwrap().compatibility,
            CompatibilityLevel::ExperimentalUnverified
        );
    }
}
