//! MBP/1 — MoBridge Multiplexed Binary Protocol.
//!
//! Fixed 16-byte little-endian header:
//! - `[0..2]`   Magic: `0x4D, 0x42` ("MB")
//! - `[2]`      Version: `0x01`
//! - `[3]`      Flags bitfield
//! - `[4]`      ChannelId (`0x00`..`0x04`)
//! - `[5]`      MsgType
//! - `[6..8]`   Reserved (`0x0000`)
//! - `[8..12]`  Sequence Number (`u32` LE, per-channel)
//! - `[12..16]` Payload Length (`u32` LE, bounded per channel)

use bytes::{Buf, BufMut, Bytes, BytesMut};
use serde::{Deserialize, Serialize};
use thiserror::Error;

pub const MAGIC: [u8; 2] = [0x4D, 0x42];
pub const PROTOCOL_VERSION: u8 = 0x01;
pub const HEADER_LEN: usize = 16;

/// Max wire chunk for video payloads to prevent head-of-line blocking over USB.
pub const MAX_VIDEO_CHUNK_LEN: usize = 16 * 1024;
pub const MAX_CONTROL_PAYLOAD_LEN: usize = 64 * 1024;
pub const MAX_AUDIO_PAYLOAD_LEN: usize = 16 * 1024;
pub const MAX_VIDEO_AU_LEN: usize = 2 * 1024 * 1024;
pub const MAX_TELEMETRY_PAYLOAD_LEN: usize = 16 * 1024;

pub const VIDEO_SUBHEADER_LEN: usize = 22;
pub const AUDIO_SUBHEADER_LEN: usize = 16;

pub mod flags {
    pub const KEYFRAME: u8 = 0x01;
    pub const CONFIG: u8 = 0x02;
    pub const END_OF_FRAME: u8 = 0x04;
    pub const PRIORITY: u8 = 0x08;
    pub const DROPPABLE: u8 = 0x10;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[repr(u8)]
pub enum ChannelId {
    Control = 0x00,
    Display = 0x01,
    Camera = 0x02,
    Audio = 0x03,
    Telemetry = 0x04,
}

impl ChannelId {
    pub fn from_u8(v: u8) -> Result<Self, ProtocolError> {
        match v {
            0x00 => Ok(Self::Control),
            0x01 => Ok(Self::Display),
            0x02 => Ok(Self::Camera),
            0x03 => Ok(Self::Audio),
            0x04 => Ok(Self::Telemetry),
            other => Err(ProtocolError::UnknownChannel(other)),
        }
    }

    pub const fn max_payload_len(self) -> usize {
        match self {
            Self::Control => MAX_CONTROL_PAYLOAD_LEN,
            Self::Display | Self::Camera => VIDEO_SUBHEADER_LEN + MAX_VIDEO_CHUNK_LEN,
            Self::Audio => MAX_AUDIO_PAYLOAD_LEN,
            Self::Telemetry => MAX_TELEMETRY_PAYLOAD_LEN,
        }
    }

    /// Lower number = higher preemptive scheduling priority.
    pub const fn priority(self) -> u8 {
        match self {
            Self::Control => 0,
            Self::Audio => 1,
            Self::Camera => 2,
            Self::Display => 3,
            Self::Telemetry => 4,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum ControlMsgType {
    Hello = 0x01,
    PairRequest = 0x02,
    PairResponse = 0x03,
    SessionInit = 0x04,
    SessionAck = 0x05,
    CapRequest = 0x10,
    CapReport = 0x11,
    ServiceStart = 0x20,
    ServiceStop = 0x21,
    ServiceState = 0x22,
    ServiceReconfig = 0x23,
    KeyframeRequest = 0x30,
    BitrateHint = 0x31,
    Ping = 0x40,
    Pong = 0x41,
    ThermalStatus = 0x50,
    BatteryStatus = 0x51,
    Error = 0x60,
    Disconnect = 0x70,
}

impl ControlMsgType {
    pub fn from_u8(v: u8) -> Result<Self, ProtocolError> {
        use ControlMsgType::*;
        match v {
            0x01 => Ok(Hello),
            0x02 => Ok(PairRequest),
            0x03 => Ok(PairResponse),
            0x04 => Ok(SessionInit),
            0x05 => Ok(SessionAck),
            0x10 => Ok(CapRequest),
            0x11 => Ok(CapReport),
            0x20 => Ok(ServiceStart),
            0x21 => Ok(ServiceStop),
            0x22 => Ok(ServiceState),
            0x23 => Ok(ServiceReconfig),
            0x30 => Ok(KeyframeRequest),
            0x31 => Ok(BitrateHint),
            0x40 => Ok(Ping),
            0x41 => Ok(Pong),
            0x50 => Ok(ThermalStatus),
            0x51 => Ok(BatteryStatus),
            0x60 => Ok(Error),
            0x70 => Ok(Disconnect),
            other => Err(ProtocolError::UnknownControlType(other)),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum AudioCodec {
    PcmS16Le = 0,
    Opus = 1,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FrameHeader {
    pub version: u8,
    pub flags: u8,
    pub channel: ChannelId,
    pub msg_type: u8,
    pub sequence: u32,
    pub payload_len: u32,
}

impl FrameHeader {
    pub fn encode(&self, dst: &mut BytesMut) {
        dst.reserve(HEADER_LEN);
        dst.put_slice(&MAGIC);
        dst.put_u8(self.version);
        dst.put_u8(self.flags);
        dst.put_u8(self.channel as u8);
        dst.put_u8(self.msg_type);
        dst.put_u16_le(0);
        dst.put_u32_le(self.sequence);
        dst.put_u32_le(self.payload_len);
    }

    pub fn decode(src: &[u8]) -> Result<Self, ProtocolError> {
        if src.len() < HEADER_LEN {
            return Err(ProtocolError::IncompleteHeader(src.len()));
        }
        if src[0..2] != MAGIC {
            return Err(ProtocolError::BadMagic([src[0], src[1]]));
        }
        let version = src[2];
        if version != PROTOCOL_VERSION {
            return Err(ProtocolError::UnsupportedVersion(version));
        }
        let flags = src[3];
        let channel = ChannelId::from_u8(src[4])?;
        let msg_type = src[5];
        let mut cursor = &src[8..16];
        let sequence = cursor.get_u32_le();
        let payload_len = cursor.get_u32_le();

        let max = channel.max_payload_len();
        if payload_len as usize > max {
            return Err(ProtocolError::PayloadTooLarge {
                channel,
                len: payload_len as usize,
                max,
            });
        }

        Ok(Self {
            version,
            flags,
            channel,
            msg_type,
            sequence,
            payload_len,
        })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Frame {
    pub header: FrameHeader,
    pub payload: Bytes,
}

impl Frame {
    pub fn new(
        channel: ChannelId,
        msg_type: u8,
        flags_val: u8,
        sequence: u32,
        payload: Bytes,
    ) -> Result<Self, ProtocolError> {
        let max = channel.max_payload_len();
        if payload.len() > max {
            return Err(ProtocolError::PayloadTooLarge {
                channel,
                len: payload.len(),
                max,
            });
        }
        Ok(Self {
            header: FrameHeader {
                version: PROTOCOL_VERSION,
                flags: flags_val,
                channel,
                msg_type,
                sequence,
                payload_len: payload.len() as u32,
            },
            payload,
        })
    }

    pub fn encode(&self) -> Bytes {
        let mut buf = BytesMut::with_capacity(HEADER_LEN + self.payload.len());
        self.header.encode(&mut buf);
        buf.put_slice(&self.payload);
        buf.freeze()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VideoChunkMeta {
    pub frame_id: u32,
    pub pts_us: u64,
    pub width: u16,
    pub height: u16,
    pub rotation_deg: u16,
    pub frag_offset: u16,
    pub frag_count: u16,
}

impl VideoChunkMeta {
    pub fn encode(&self, dst: &mut BytesMut) {
        dst.reserve(VIDEO_SUBHEADER_LEN);
        dst.put_u32_le(self.frame_id);
        dst.put_u64_le(self.pts_us);
        dst.put_u16_le(self.width);
        dst.put_u16_le(self.height);
        dst.put_u16_le(self.rotation_deg);
        dst.put_u16_le(self.frag_offset);
        dst.put_u16_le(self.frag_count);
    }
}

/// Segments an H.264 access unit into wire chunks capped at `max_chunk_len`
/// so large IDR frames cannot block 10 ms microphone audio packets.
pub fn chunk_video_au(
    channel: ChannelId,
    frame_id: u32,
    pts_us: u64,
    width: u16,
    height: u16,
    rotation_deg: u16,
    is_keyframe: bool,
    au_data: &[u8],
    seq_start: &mut u32,
    max_chunk_len: usize,
) -> Result<Vec<Frame>, ProtocolError> {
    if !matches!(channel, ChannelId::Display | ChannelId::Camera) {
        return Err(ProtocolError::InvalidMediaChannel(channel));
    }
    if au_data.len() > MAX_VIDEO_AU_LEN {
        return Err(ProtocolError::PayloadTooLarge {
            channel,
            len: au_data.len(),
            max: MAX_VIDEO_AU_LEN,
        });
    }
    let chunk_cap = max_chunk_len.clamp(512, MAX_VIDEO_CHUNK_LEN);
    let slices: Vec<&[u8]> = if au_data.is_empty() {
        vec![&[]]
    } else {
        au_data.chunks(chunk_cap).collect()
    };
    let total = slices.len() as u16;
    let mut frames = Vec::with_capacity(slices.len());

    for (idx, chunk) in slices.into_iter().enumerate() {
        let mut f = if is_keyframe {
            flags::KEYFRAME
        } else {
            flags::DROPPABLE
        };
        if idx + 1 == total as usize {
            f |= flags::END_OF_FRAME;
        }
        let mut payload = BytesMut::with_capacity(VIDEO_SUBHEADER_LEN + chunk.len());
        payload.put_u32_le(frame_id);
        payload.put_u64_le(pts_us);
        payload.put_u16_le(width);
        payload.put_u16_le(height);
        payload.put_u16_le(rotation_deg);
        payload.put_u16_le(idx as u16);
        payload.put_u16_le(total);
        payload.put_slice(chunk);

        let seq = *seq_start;
        *seq_start = seq_start.wrapping_add(1);
        frames.push(Frame::new(channel, 0x01, f, seq, payload.freeze())?);
    }
    Ok(frames)
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum ProtocolError {
    #[error("incomplete frame header: got {0} bytes, need {HEADER_LEN}")]
    IncompleteHeader(usize),
    #[error("bad magic bytes: {0:02X?}")]
    BadMagic([u8; 2]),
    #[error("unsupported protocol version: {0}")]
    UnsupportedVersion(u8),
    #[error("unknown channel id: {0}")]
    UnknownChannel(u8),
    #[error("unknown control message type: {0}")]
    UnknownControlType(u8),
    #[error("payload too large on {channel:?}: {len} > {max}")]
    PayloadTooLarge {
        channel: ChannelId,
        len: usize,
        max: usize,
    },
    #[error("channel {0:?} is not a video channel")]
    InvalidMediaChannel(ChannelId),
}

pub mod mux;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_roundtrip() {
        let hdr = FrameHeader {
            version: PROTOCOL_VERSION,
            flags: flags::PRIORITY | flags::KEYFRAME,
            channel: ChannelId::Camera,
            msg_type: 1,
            sequence: 42,
            payload_len: 1024,
        };
        let mut buf = BytesMut::new();
        hdr.encode(&mut buf);
        let decoded = FrameHeader::decode(&buf).unwrap();
        assert_eq!(hdr, decoded);
    }

    #[test]
    fn rejects_oversized_control_payload() {
        let mut buf = BytesMut::new();
        let hdr = FrameHeader {
            version: PROTOCOL_VERSION,
            flags: 0,
            channel: ChannelId::Control,
            msg_type: 1,
            sequence: 1,
            payload_len: (MAX_CONTROL_PAYLOAD_LEN + 1) as u32,
        };
        hdr.encode(&mut buf);
        assert!(matches!(
            FrameHeader::decode(&buf),
            Err(ProtocolError::PayloadTooLarge { .. })
        ));
    }

    #[test]
    fn chunks_large_idr_without_exceeding_wire_cap() {
        let mut seq = 0;
        let big = vec![0xAAu8; 40_000];
        let frames = chunk_video_au(
            ChannelId::Display,
            7,
            123_456,
            1280,
            720,
            0,
            true,
            &big,
            &mut seq,
            MAX_VIDEO_CHUNK_LEN,
        )
        .unwrap();
        assert_eq!(frames.len(), 3);
        assert_eq!(seq, 3);
        assert_eq!(
            frames[2].header.flags & flags::END_OF_FRAME,
            flags::END_OF_FRAME
        );
        for f in &frames {
            assert!(f.payload.len() <= VIDEO_SUBHEADER_LEN + MAX_VIDEO_CHUNK_LEN);
        }
    }
}
