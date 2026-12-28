//! Bounded preemptive priority mux scheduler (enforces both frame AND byte caps).
//!
//! Scheduling order: CONTROL (P0) -> AUDIO (P1) -> CAMERA (P2) <-> DISPLAY (P3) -> TELEMETRY (P4).
//! Bounded queues drop stale droppable video frames rather than accumulating latency.

use std::collections::VecDeque;

use crate::{flags, ChannelId, Frame};

#[derive(Debug, Clone)]
pub struct MuxLimits {
    pub control_cap: usize,
    pub control_max_bytes: usize,
    pub audio_cap: usize,
    pub audio_max_bytes: usize,
    pub camera_cap: usize,
    pub camera_max_bytes: usize,
    pub display_cap: usize,
    pub display_max_bytes: usize,
    pub telemetry_cap: usize,
    pub telemetry_max_bytes: usize,
}

impl Default for MuxLimits {
    fn default() -> Self {
        Self {
            control_cap: 64,
            control_max_bytes: 256 * 1024,
            audio_cap: 16,              // ~160 ms ceiling @ 10 ms packets
            audio_max_bytes: 64 * 1024, // hard byte ceiling
            camera_cap: 64,             // ~2-4 chunked frames
            camera_max_bytes: 512 * 1024,
            display_cap: 64, // ~2-4 chunked frames
            display_max_bytes: 1024 * 1024,
            telemetry_cap: 8,
            telemetry_max_bytes: 32 * 1024,
        }
    }
}

#[derive(Debug, Default, Clone, Copy)]
pub struct MuxStats {
    pub audio_drops: u64,
    pub camera_drops: u64,
    pub display_drops: u64,
    pub telemetry_drops: u64,
    pub control_overflows: u64,
    pub video_keyframe_needed_camera: bool,
    pub video_keyframe_needed_display: bool,
}

#[derive(Default)]
struct BoundedChannel {
    queue: VecDeque<Frame>,
    bytes: usize,
}

impl BoundedChannel {
    fn push_back(&mut self, frame: Frame) {
        self.bytes += frame.payload.len();
        self.queue.push_back(frame);
    }

    fn pop_front(&mut self) -> Option<Frame> {
        let f = self.queue.pop_front()?;
        self.bytes = self.bytes.saturating_sub(f.payload.len());
        Some(f)
    }

    fn remove_droppable(&mut self) -> bool {
        if let Some(pos) = self
            .queue
            .iter()
            .position(|f| f.header.flags & flags::DROPPABLE != 0)
        {
            if let Some(removed) = self.queue.remove(pos) {
                self.bytes = self.bytes.saturating_sub(removed.payload.len());
                return true;
            }
        }
        false
    }

    fn would_exceed(&self, incoming_len: usize, cap: usize, max_bytes: usize) -> bool {
        self.queue.len() >= cap || self.bytes.saturating_add(incoming_len) > max_bytes
    }

    fn is_empty(&self) -> bool {
        self.queue.is_empty()
    }
}

pub struct PriorityMuxQueue {
    limits: MuxLimits,
    control: BoundedChannel,
    audio: BoundedChannel,
    camera: BoundedChannel,
    display: BoundedChannel,
    telemetry: BoundedChannel,
    prefer_camera_next: bool,
    pub stats: MuxStats,
}

impl PriorityMuxQueue {
    pub fn new(limits: MuxLimits) -> Self {
        Self {
            limits,
            control: BoundedChannel::default(),
            audio: BoundedChannel::default(),
            camera: BoundedChannel::default(),
            display: BoundedChannel::default(),
            telemetry: BoundedChannel::default(),
            prefer_camera_next: true,
            stats: MuxStats::default(),
        }
    }

    pub fn push(&mut self, frame: Frame) -> bool {
        let incoming = frame.payload.len();
        match frame.header.channel {
            ChannelId::Control => {
                if self.control.would_exceed(
                    incoming,
                    self.limits.control_cap,
                    self.limits.control_max_bytes,
                ) {
                    self.stats.control_overflows += 1;
                    return false;
                }
                self.control.push_back(frame);
                true
            }
            ChannelId::Audio => {
                if incoming > self.limits.audio_max_bytes {
                    self.stats.audio_drops += 1;
                    return false;
                }
                while self.audio.would_exceed(
                    incoming,
                    self.limits.audio_cap,
                    self.limits.audio_max_bytes,
                ) {
                    self.audio.pop_front();
                    self.stats.audio_drops += 1;
                }
                self.audio.push_back(frame);
                true
            }
            ChannelId::Camera => {
                if incoming > self.limits.camera_max_bytes {
                    self.stats.camera_drops += 1;
                    return false;
                }
                while self.camera.would_exceed(
                    incoming,
                    self.limits.camera_cap,
                    self.limits.camera_max_bytes,
                ) {
                    if !self.camera.remove_droppable() {
                        self.camera.pop_front();
                    }
                    self.stats.camera_drops += 1;
                    self.stats.video_keyframe_needed_camera = true;
                }
                self.camera.push_back(frame);
                true
            }
            ChannelId::Display => {
                if incoming > self.limits.display_max_bytes {
                    self.stats.display_drops += 1;
                    return false;
                }
                while self.display.would_exceed(
                    incoming,
                    self.limits.display_cap,
                    self.limits.display_max_bytes,
                ) {
                    if !self.display.remove_droppable() {
                        self.display.pop_front();
                    }
                    self.stats.display_drops += 1;
                    self.stats.video_keyframe_needed_display = true;
                }
                self.display.push_back(frame);
                true
            }
            ChannelId::Telemetry => {
                if incoming > self.limits.telemetry_max_bytes {
                    self.stats.telemetry_drops += 1;
                    return false;
                }
                while self.telemetry.would_exceed(
                    incoming,
                    self.limits.telemetry_cap,
                    self.limits.telemetry_max_bytes,
                ) {
                    self.telemetry.pop_front();
                    self.stats.telemetry_drops += 1;
                }
                self.telemetry.push_back(frame);
                true
            }
        }
    }

    pub fn pop_next(&mut self) -> Option<Frame> {
        if let Some(f) = self.control.pop_front() {
            return Some(f);
        }
        if let Some(f) = self.audio.pop_front() {
            return Some(f);
        }
        if self.prefer_camera_next {
            if let Some(f) = self.camera.pop_front() {
                self.prefer_camera_next = false;
                return Some(f);
            }
            if let Some(f) = self.display.pop_front() {
                self.prefer_camera_next = true;
                return Some(f);
            }
        } else {
            if let Some(f) = self.display.pop_front() {
                self.prefer_camera_next = true;
                return Some(f);
            }
            if let Some(f) = self.camera.pop_front() {
                self.prefer_camera_next = false;
                return Some(f);
            }
        }
        self.telemetry.pop_front()
    }

    pub fn queued_bytes(&self, channel: ChannelId) -> usize {
        match channel {
            ChannelId::Control => self.control.bytes,
            ChannelId::Display => self.display.bytes,
            ChannelId::Camera => self.camera.bytes,
            ChannelId::Audio => self.audio.bytes,
            ChannelId::Telemetry => self.telemetry.bytes,
        }
    }

    pub fn is_empty(&self) -> bool {
        self.control.is_empty()
            && self.audio.is_empty()
            && self.camera.is_empty()
            && self.display.is_empty()
            && self.telemetry.is_empty()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use bytes::Bytes;

    #[test]
    fn audio_and_control_preempt_video() {
        let mut q = PriorityMuxQueue::new(MuxLimits::default());
        q.push(
            Frame::new(
                ChannelId::Display,
                1,
                flags::DROPPABLE,
                1,
                Bytes::from_static(b"d"),
            )
            .unwrap(),
        );
        q.push(
            Frame::new(
                ChannelId::Camera,
                1,
                flags::DROPPABLE,
                1,
                Bytes::from_static(b"c"),
            )
            .unwrap(),
        );
        q.push(
            Frame::new(
                ChannelId::Audio,
                1,
                flags::PRIORITY,
                1,
                Bytes::from_static(b"a"),
            )
            .unwrap(),
        );
        q.push(
            Frame::new(
                ChannelId::Control,
                1,
                flags::PRIORITY,
                1,
                Bytes::from_static(b"k"),
            )
            .unwrap(),
        );

        assert_eq!(q.pop_next().unwrap().header.channel, ChannelId::Control);
        assert_eq!(q.pop_next().unwrap().header.channel, ChannelId::Audio);
        assert_eq!(q.pop_next().unwrap().header.channel, ChannelId::Camera);
        assert_eq!(q.pop_next().unwrap().header.channel, ChannelId::Display);
    }

    #[test]
    fn video_byte_cap_drops_stale_p_frames_and_keeps_audio_unharmed() {
        let limits = MuxLimits {
            display_cap: 100,
            display_max_bytes: 2048,
            ..MuxLimits::default()
        };
        let mut q = PriorityMuxQueue::new(limits);
        let chunk = Bytes::from(vec![0x5Au8; 1024]);
        for seq in 0..5 {
            assert!(q.push(
                Frame::new(ChannelId::Display, 1, flags::DROPPABLE, seq, chunk.clone()).unwrap()
            ));
        }
        assert!(q.queued_bytes(ChannelId::Display) <= 2048);
        assert!(q.stats.display_drops >= 3);
        assert!(q.stats.video_keyframe_needed_display);

        // Push audio after flood — audio must dequeue immediately first.
        q.push(
            Frame::new(
                ChannelId::Audio,
                1,
                flags::PRIORITY,
                0,
                Bytes::from(vec![0x01u8; 960]),
            )
            .unwrap(),
        );
        assert_eq!(q.pop_next().unwrap().header.channel, ChannelId::Audio);
    }
}
