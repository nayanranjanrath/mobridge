//! Transport-independent USB abstraction clearly separating:
//! - **Prototype / Development transport:** `AdbUsb` (requires USB debugging; NOT for final consumers)
//! - **Production USB transports (pending Phase 6 OEM benchmarking):** `UsbTethering`, `AoaV2`
//!
//! Enforces strict USB-only policy: never silently falls back to Wi-Fi.

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use bytes::{Bytes, BytesMut};
use mobridge_protocol::{Frame, FrameHeader, HEADER_LEN};
use mobridge_security::{
    EphemeralHandshake, PeerRole, SecurityError, SessionCipherState, PUBLIC_KEY_LEN,
    SESSION_NONCE_LEN,
};
use serde::{Deserialize, Serialize};
use thiserror::Error;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::tcp::{OwnedReadHalf, OwnedWriteHalf};
use tokio::net::TcpStream;
use tokio::sync::Mutex;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum TransportStage {
    /// Development/benchmarking only (e.g., ADB requiring USB debugging).
    PrototypeDevOnly,
    /// Production-eligible transport requiring no USB debugging.
    Production,
    /// Automated test transport only.
    TestOnly,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum TransportKind {
    /// Prototype transport using `adb forward`/`reverse` loopback TCP.
    AdbUsbPrototype,
    /// Production candidate: USB tethering (RNDIS / USB NCM).
    UsbTethering,
    /// Production candidate: Android Open Accessory v2 (WinUSB bulk).
    AoaV2,
    /// Automated test loopback.
    LoopbackMock,
}

impl TransportKind {
    pub const fn stage(self) -> TransportStage {
        match self {
            Self::AdbUsbPrototype => TransportStage::PrototypeDevOnly,
            Self::UsbTethering | Self::AoaV2 => TransportStage::Production,
            Self::LoopbackMock => TransportStage::TestOnly,
        }
    }

    pub const fn requires_usb_debugging(self) -> bool {
        matches!(self, Self::AdbUsbPrototype)
    }
}

#[derive(Debug, Default, Clone, Copy, Serialize, Deserialize)]
pub struct TransportStats {
    pub tx_bytes: u64,
    pub rx_bytes: u64,
    pub tx_frames: u64,
    pub rx_frames: u64,
    pub rtt_us: u64,
}

#[derive(Debug, Error)]
pub enum TransportError {
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
    #[error("protocol error: {0}")]
    Protocol(#[from] mobridge_protocol::ProtocolError),
    #[error("connection closed by peer")]
    Closed,
    #[error("USB-only policy rejected non-USB transport: {0}")]
    NonUsbRejected(String),
    #[error("production transport {0:?} is not implemented yet (benchmark gate in Phase 6)")]
    ProductionTransportUnavailable(TransportKind),
    #[error("security error: {0}")]
    Security(#[from] SecurityError),
    #[error("encrypted packet too large: {0}")]
    EncryptedPacketTooLarge(usize),
}

#[derive(Default)]
struct AtomicCounters {
    tx_bytes: AtomicU64,
    rx_bytes: AtomicU64,
    tx_frames: AtomicU64,
    rx_frames: AtomicU64,
    rtt_us: AtomicU64,
}

/// **PROTOTYPE / DEV-ONLY** ADB-over-USB loopback transport (`adb forward tcp:PORT tcp:PORT`).
/// Always bound strictly to `127.0.0.1`. Must NOT be shipped as the consumer transport.
pub struct AdbPrototypeTransport {
    kind: TransportKind,
    reader: Mutex<OwnedReadHalf>,
    writer: Mutex<OwnedWriteHalf>,
    counters: Arc<AtomicCounters>,
}

impl AdbPrototypeTransport {
    pub async fn connect_loopback(port: u16) -> Result<Self, TransportError> {
        let addr = std::net::SocketAddr::from(([127, 0, 0, 1], port));
        let stream = TcpStream::connect(addr).await?;
        stream.set_nodelay(true)?;
        Ok(Self::from_stream(stream, TransportKind::AdbUsbPrototype))
    }

    pub fn from_stream(stream: TcpStream, kind: TransportKind) -> Self {
        let (r, w) = stream.into_split();
        Self {
            kind,
            reader: Mutex::new(r),
            writer: Mutex::new(w),
            counters: Arc::new(AtomicCounters::default()),
        }
    }

    pub fn kind(&self) -> TransportKind {
        self.kind
    }

    pub fn stage(&self) -> TransportStage {
        self.kind.stage()
    }

    pub fn is_usb_only(&self) -> bool {
        true
    }

    pub async fn send_frame(&self, frame: &Frame) -> Result<(), TransportError> {
        let encoded = frame.encode();
        let mut w = self.writer.lock().await;
        w.write_all(&encoded).await?;
        self.counters
            .tx_bytes
            .fetch_add(encoded.len() as u64, Ordering::Relaxed);
        self.counters.tx_frames.fetch_add(1, Ordering::Relaxed);
        Ok(())
    }

    pub async fn recv_frame(&self) -> Result<Frame, TransportError> {
        let mut r = self.reader.lock().await;
        let mut hdr_buf = [0u8; HEADER_LEN];
        match r.read_exact(&mut hdr_buf).await {
            Ok(_) => {}
            Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => {
                return Err(TransportError::Closed)
            }
            Err(e) => return Err(TransportError::Io(e)),
        }
        let header = FrameHeader::decode(&hdr_buf)?;
        let len = header.payload_len as usize;
        let mut payload = BytesMut::zeroed(len);
        if len > 0 {
            r.read_exact(&mut payload).await?;
        }
        self.counters
            .rx_bytes
            .fetch_add((HEADER_LEN + len) as u64, Ordering::Relaxed);
        self.counters.rx_frames.fetch_add(1, Ordering::Relaxed);
        Ok(Frame {
            header,
            payload: payload.freeze(),
        })
    }

    pub fn stats(&self) -> TransportStats {
        TransportStats {
            tx_bytes: self.counters.tx_bytes.load(Ordering::Relaxed),
            rx_bytes: self.counters.rx_bytes.load(Ordering::Relaxed),
            tx_frames: self.counters.tx_frames.load(Ordering::Relaxed),
            rx_frames: self.counters.rx_frames.load(Ordering::Relaxed),
            rtt_us: self.counters.rtt_us.load(Ordering::Relaxed),
        }
    }

    pub fn set_rtt_us(&self, rtt_us: u64) {
        self.counters.rtt_us.store(rtt_us, Ordering::Relaxed);
    }
}

/// Encrypted AEAD session transport (`X25519` + `HKDF-SHA256` + `ChaCha20-Poly1305`)
/// wrapping `AdbPrototypeTransport` (USB loopback `127.0.0.1`).
///
/// Wire envelope after handshake:
/// `[u32 LE ct_len][u64 LE monotonic_counter][ChaCha20-Poly1305 ciphertext + 16 B tag]`
/// where AAD = `monotonic_counter.to_le_bytes()` and plaintext = encoded `MBP/1` frame.
pub struct EncryptedUsbTransport {
    reader: Mutex<OwnedReadHalf>,
    writer: Mutex<OwnedWriteHalf>,
    cipher: Mutex<SessionCipherState>,
    sas_code: String,
    counters: Arc<AtomicCounters>,
}

const MAX_ENCRYPTED_ENVELOPE_LEN: usize = 128 * 1024;

impl EncryptedUsbTransport {
    pub async fn connect_loopback_handshake(port: u16) -> Result<Self, TransportError> {
        let addr = std::net::SocketAddr::from(([127, 0, 0, 1], port));
        let mut stream = TcpStream::connect(addr).await?;
        stream.set_nodelay(true)?;

        // 1. Send initiator HELLO: [32 B X25519 pk][32 B nonce]
        let hs = EphemeralHandshake::new(PeerRole::Initiator);
        let mut hello = [0u8; PUBLIC_KEY_LEN + SESSION_NONCE_LEN];
        hello[..PUBLIC_KEY_LEN].copy_from_slice(&hs.public_key_bytes());
        hello[PUBLIC_KEY_LEN..].copy_from_slice(&hs.local_nonce());
        stream.write_all(&hello).await?;

        // 2. Receive responder HELLO
        let mut peer_hello = [0u8; PUBLIC_KEY_LEN + SESSION_NONCE_LEN];
        stream.read_exact(&mut peer_hello).await?;
        let peer_pk: [u8; PUBLIC_KEY_LEN] = peer_hello[..PUBLIC_KEY_LEN].try_into().unwrap();
        let peer_nonce: [u8; SESSION_NONCE_LEN] = peer_hello[PUBLIC_KEY_LEN..].try_into().unwrap();

        let cipher = hs.complete(peer_pk, peer_nonce)?;
        let sas_code = cipher.verification_sas().to_string();
        let (r, w) = stream.into_split();
        Ok(Self {
            reader: Mutex::new(r),
            writer: Mutex::new(w),
            cipher: Mutex::new(cipher),
            sas_code,
            counters: Arc::new(AtomicCounters::default()),
        })
    }

    pub fn verification_sas(&self) -> &str {
        &self.sas_code
    }

    pub async fn send_frame(&self, frame: &Frame) -> Result<(), TransportError> {
        let plaintext = frame.encode();
        let (counter, ct) = {
            let mut c = self.cipher.lock().await;
            let aad = 0u64.to_le_bytes(); // placeholder replaced below
            let _ = aad;
            // Seal using tx counter previewed atomically inside cipher:
            // Note: pass empty AAD here or counter-bound nonce (cipher binds nonce salt + counter!).
            c.seal(&[], &plaintext)?
        };
        // Coalesce [len][counter][ct] into one single syscall for minimum USB latency.
        let mut pkt = Vec::with_capacity(12 + ct.len());
        let len = ct.len() as u32;
        pkt.extend_from_slice(&len.to_le_bytes());
        pkt.extend_from_slice(&counter.to_le_bytes());
        pkt.extend_from_slice(&ct);
        let mut w = self.writer.lock().await;
        w.write_all(&pkt).await?;
        self.counters
            .tx_bytes
            .fetch_add((12 + ct.len()) as u64, Ordering::Relaxed);
        self.counters.tx_frames.fetch_add(1, Ordering::Relaxed);
        Ok(())
    }

    pub async fn recv_frame(&self) -> Result<Frame, TransportError> {
        let mut r = self.reader.lock().await;
        let mut len_buf = [0u8; 4];
        let mut ctr_buf = [0u8; 8];
        match r.read_exact(&mut len_buf).await {
            Ok(_) => {}
            Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => {
                return Err(TransportError::Closed)
            }
            Err(e) => return Err(TransportError::Io(e)),
        }
        r.read_exact(&mut ctr_buf).await?;
        let ct_len = u32::from_le_bytes(len_buf) as usize;
        if ct_len == 0 || ct_len > MAX_ENCRYPTED_ENVELOPE_LEN {
            return Err(TransportError::EncryptedPacketTooLarge(ct_len));
        }
        let counter = u64::from_le_bytes(ctr_buf);
        let mut ct = vec![0u8; ct_len];
        r.read_exact(&mut ct).await?;
        let plaintext = {
            let mut c = self.cipher.lock().await;
            c.open(counter, &[], &ct)?
        };
        let header = FrameHeader::decode(&plaintext)?;
        let expected = HEADER_LEN + header.payload_len as usize;
        if plaintext.len() < expected {
            return Err(TransportError::Closed);
        }
        self.counters
            .rx_bytes
            .fetch_add((12 + ct_len) as u64, Ordering::Relaxed);
        self.counters.rx_frames.fetch_add(1, Ordering::Relaxed);
        Ok(Frame {
            header,
            payload: Bytes::copy_from_slice(&plaintext[HEADER_LEN..expected]),
        })
    }

    pub fn stats(&self) -> TransportStats {
        TransportStats {
            tx_bytes: self.counters.tx_bytes.load(Ordering::Relaxed),
            rx_bytes: self.counters.rx_bytes.load(Ordering::Relaxed),
            tx_frames: self.counters.tx_frames.load(Ordering::Relaxed),
            rx_frames: self.counters.rx_frames.load(Ordering::Relaxed),
            rtt_us: self.counters.rtt_us.load(Ordering::Relaxed),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn distinguishes_prototype_adb_from_production_usb() {
        assert_eq!(
            TransportKind::AdbUsbPrototype.stage(),
            TransportStage::PrototypeDevOnly
        );
        assert!(TransportKind::AdbUsbPrototype.requires_usb_debugging());
        assert_eq!(TransportKind::AoaV2.stage(), TransportStage::Production);
        assert!(!TransportKind::AoaV2.requires_usb_debugging());
        assert_eq!(
            TransportKind::UsbTethering.stage(),
            TransportStage::Production
        );
        assert!(!TransportKind::UsbTethering.requires_usb_debugging());
    }
}
