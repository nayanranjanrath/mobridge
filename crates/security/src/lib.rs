//! Authenticated pairing and encrypted session transport primitives.
//!
//! Security model:
//! - Key agreement: Ephemeral **X25519** Diffie-Hellman (`x25519-dalek`) with OS CSPRNG.
//! - Key derivation: **HKDF-SHA256** deriving separate directional TX/RX keys + nonce salts
//!   bound to both peers' handshake transcript and session nonce.
//! - Session encryption: **ChaCha20-Poly1305** AEAD (`chacha20poly1305`) with strict
//!   per-direction monotonic 64-bit packet counters (prevents reordering/replay).
//! - Out-of-band pairing verification: The 6-digit SAS code is derived from the full
//!   handshake transcript ONLY so the user can visually confirm no MITM occurred during
//!   initial pairing. **It is NEVER used as a password, key, or encryption mechanism.**
//! - Long-term peer identity pinning is persisted via Android Keystore / Windows DPAPI
//!   outside this crate.
//! - Zero custom cryptographic algorithms are implemented here.

use chacha20poly1305::aead::{Aead, KeyInit, Payload};
use chacha20poly1305::{ChaCha20Poly1305, Nonce};
use hkdf::Hkdf;
use rand_core::{OsRng, RngCore};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use thiserror::Error;
use x25519_dalek::{PublicKey, StaticSecret};
use zeroize::{Zeroize, ZeroizeOnDrop};

pub mod pin_store;

pub const PUBLIC_KEY_LEN: usize = 32;
pub const NONCE_SALT_LEN: usize = 4;
pub const SESSION_NONCE_LEN: usize = 32;
pub const AEAD_TAG_LEN: usize = 16;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PeerRole {
    /// Windows host initiating the connection.
    Initiator,
    /// Android phone responding to the connection.
    Responder,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PairedDevice {
    pub device_id: String,
    pub display_name: String,
    /// SHA-256 truncated fingerprint of the peer's pinned public identity key.
    pub pubkey_fingerprint_hex: String,
    pub authorized_at_unix_s: u64,
}

#[derive(Debug, Error)]
pub enum SecurityError {
    #[error("invalid peer public key")]
    InvalidPublicKey,
    #[error("AEAD encryption failed")]
    EncryptFailed,
    #[error("AEAD authentication/decryption failed")]
    DecryptFailed,
    #[error("sequence counter exhausted; session must rekey")]
    CounterExhausted,
    #[error("unexpected or replayed packet sequence number: expected {expected}, got {got}")]
    ReplayOrReorder { expected: u64, got: u64 },
    #[error("HKDF key derivation failed")]
    KeyDerivationFailed,
}

/// Ephemeral handshake state for one side of the X25519 key exchange.
pub struct EphemeralHandshake {
    role: PeerRole,
    secret: StaticSecret,
    public: PublicKey,
    local_nonce: [u8; SESSION_NONCE_LEN],
}

impl EphemeralHandshake {
    pub fn new(role: PeerRole) -> Self {
        let secret = StaticSecret::random_from_rng(OsRng);
        let public = PublicKey::from(&secret);
        let mut local_nonce = [0u8; SESSION_NONCE_LEN];
        OsRng.fill_bytes(&mut local_nonce);
        Self {
            role,
            secret,
            public,
            local_nonce,
        }
    }

    pub fn public_key_bytes(&self) -> [u8; PUBLIC_KEY_LEN] {
        self.public.to_bytes()
    }

    pub fn local_nonce(&self) -> [u8; SESSION_NONCE_LEN] {
        self.local_nonce
    }

    /// Completes the X25519 exchange, derives directional AEAD session keys,
    /// and returns a transcript-bound 6-digit SAS code for visual MITM verification.
    pub fn complete(
        self,
        peer_public_bytes: [u8; PUBLIC_KEY_LEN],
        peer_nonce: [u8; SESSION_NONCE_LEN],
    ) -> Result<SessionCipherState, SecurityError> {
        let peer_pk = PublicKey::from(peer_public_bytes);
        let shared = self.secret.diffie_hellman(&peer_pk);

        // Reject all-zero low-order shared secret per RFC 7748.
        if shared.as_bytes().iter().all(|&b| b == 0) {
            return Err(SecurityError::InvalidPublicKey);
        }

        // Build deterministic transcript ordered (Initiator, Responder).
        let (init_pk, resp_pk, init_nonce, resp_nonce) = match self.role {
            PeerRole::Initiator => (
                self.public.to_bytes(),
                peer_public_bytes,
                self.local_nonce,
                peer_nonce,
            ),
            PeerRole::Responder => (
                peer_public_bytes,
                self.public.to_bytes(),
                peer_nonce,
                self.local_nonce,
            ),
        };

        let mut salt_hasher = Sha256::new();
        salt_hasher.update(b"MOBRIDGE-MBP1-X25519-HKDF-V1");
        salt_hasher.update(init_pk);
        salt_hasher.update(resp_pk);
        salt_hasher.update(init_nonce);
        salt_hasher.update(resp_nonce);
        let transcript_hash = salt_hasher.finalize();

        let hk = Hkdf::<Sha256>::new(Some(&transcript_hash), shared.as_bytes());
        let mut init_key = [0u8; 32];
        let mut resp_key = [0u8; 32];
        let mut init_salt = [0u8; NONCE_SALT_LEN];
        let mut resp_salt = [0u8; NONCE_SALT_LEN];
        let mut sas_bytes = [0u8; 4];

        hk.expand(b"initiator-to-responder-key", &mut init_key)
            .map_err(|_| SecurityError::KeyDerivationFailed)?;
        hk.expand(b"responder-to-initiator-key", &mut resp_key)
            .map_err(|_| SecurityError::KeyDerivationFailed)?;
        hk.expand(b"initiator-nonce-salt", &mut init_salt)
            .map_err(|_| SecurityError::KeyDerivationFailed)?;
        hk.expand(b"responder-nonce-salt", &mut resp_salt)
            .map_err(|_| SecurityError::KeyDerivationFailed)?;
        hk.expand(b"oob-sas-verification", &mut sas_bytes)
            .map_err(|_| SecurityError::KeyDerivationFailed)?;

        let sas_code = format!("{:06}", u32::from_be_bytes(sas_bytes) % 1_000_000);

        let (tx_key, rx_key, tx_salt, rx_salt) = match self.role {
            PeerRole::Initiator => (init_key, resp_key, init_salt, resp_salt),
            PeerRole::Responder => (resp_key, init_key, resp_salt, init_salt),
        };

        let tx_cipher = ChaCha20Poly1305::new((&tx_key).into());
        let rx_cipher = ChaCha20Poly1305::new((&rx_key).into());

        // Clear raw derived key material copies from stack.
        init_key.zeroize();
        resp_key.zeroize();

        Ok(SessionCipherState {
            tx_cipher,
            rx_cipher,
            tx_salt,
            rx_salt,
            tx_counter: 0,
            expected_rx_counter: 0,
            sas_code,
        })
    }
}

/// Authenticated encryption state for an established USB session.
/// Separate directional keys + monotonic 64-bit counters prevent reflection and replay.
#[derive(ZeroizeOnDrop)]
pub struct SessionCipherState {
    #[zeroize(skip)]
    tx_cipher: ChaCha20Poly1305,
    #[zeroize(skip)]
    rx_cipher: ChaCha20Poly1305,
    tx_salt: [u8; NONCE_SALT_LEN],
    rx_salt: [u8; NONCE_SALT_LEN],
    tx_counter: u64,
    expected_rx_counter: u64,
    #[zeroize(skip)]
    sas_code: String,
}

impl SessionCipherState {
    /// Human-verifiable 6-digit SAS code bound to the X25519 handshake transcript.
    /// Show on both screens ONLY during first-time explicit pairing so the user can
    /// detect MITM attacks. Must NOT be used as an encryption key or sole auth check.
    pub fn verification_sas(&self) -> &str {
        &self.sas_code
    }

    /// Encrypts `plaintext` with `aad` (e.g. framed MBP/1 header).
    /// Returns `(packet_counter, ciphertext_with_tag)`.
    pub fn seal(&mut self, aad: &[u8], plaintext: &[u8]) -> Result<(u64, Vec<u8>), SecurityError> {
        let counter = self.tx_counter;
        self.tx_counter = self
            .tx_counter
            .checked_add(1)
            .ok_or(SecurityError::CounterExhausted)?;
        let nonce_bytes = build_nonce(&self.tx_salt, counter);
        let nonce = Nonce::from_slice(&nonce_bytes);
        let ct = self
            .tx_cipher
            .encrypt(
                nonce,
                Payload {
                    msg: plaintext,
                    aad,
                },
            )
            .map_err(|_| SecurityError::EncryptFailed)?;
        Ok((counter, ct))
    }

    /// Decrypts and authenticates `ciphertext_with_tag` with strict monotonic counter order.
    pub fn open(
        &mut self,
        counter: u64,
        aad: &[u8],
        ciphertext: &[u8],
    ) -> Result<Vec<u8>, SecurityError> {
        if counter != self.expected_rx_counter {
            return Err(SecurityError::ReplayOrReorder {
                expected: self.expected_rx_counter,
                got: counter,
            });
        }
        let nonce_bytes = build_nonce(&self.rx_salt, counter);
        let nonce = Nonce::from_slice(&nonce_bytes);
        let pt = self
            .rx_cipher
            .decrypt(
                nonce,
                Payload {
                    msg: ciphertext,
                    aad,
                },
            )
            .map_err(|_| SecurityError::DecryptFailed)?;
        self.expected_rx_counter = self
            .expected_rx_counter
            .checked_add(1)
            .ok_or(SecurityError::CounterExhausted)?;
        Ok(pt)
    }
}

fn build_nonce(salt: &[u8; NONCE_SALT_LEN], counter: u64) -> [u8; 12] {
    let mut n = [0u8; 12];
    n[..NONCE_SALT_LEN].copy_from_slice(salt);
    n[NONCE_SALT_LEN..].copy_from_slice(&counter.to_le_bytes());
    n
}

pub fn fingerprint_hex(pubkey_bytes: &[u8]) -> String {
    let digest = Sha256::digest(pubkey_bytes);
    hex::encode(&digest[..16])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn x25519_handshake_derives_matching_sas_and_aead_session() {
        let init = EphemeralHandshake::new(PeerRole::Initiator);
        let resp = EphemeralHandshake::new(PeerRole::Responder);

        let init_pk = init.public_key_bytes();
        let init_nonce = init.local_nonce();
        let resp_pk = resp.public_key_bytes();
        let resp_nonce = resp.local_nonce();

        let mut init_sess = init.complete(resp_pk, resp_nonce).unwrap();
        let mut resp_sess = resp.complete(init_pk, init_nonce).unwrap();

        assert_eq!(init_sess.verification_sas(), resp_sess.verification_sas());
        assert_eq!(init_sess.verification_sas().len(), 6);

        let aad = b"MBP1-HDR";
        let msg = b"hello secure usb bridge";
        let (seq, ct) = init_sess.seal(aad, msg).unwrap();
        assert_ne!(ct.as_slice(), msg);
        let pt = resp_sess.open(seq, aad, &ct).unwrap();
        assert_eq!(pt, msg);
    }

    #[test]
    fn rejects_tampered_ciphertext_aad_and_replay() {
        let init = EphemeralHandshake::new(PeerRole::Initiator);
        let resp = EphemeralHandshake::new(PeerRole::Responder);
        let (ipk, inonce) = (init.public_key_bytes(), init.local_nonce());
        let (rpk, rnonce) = (resp.public_key_bytes(), resp.local_nonce());
        let mut init_sess = init.complete(rpk, rnonce).unwrap();
        let mut resp_sess = resp.complete(ipk, inonce).unwrap();

        let (seq, mut ct) = init_sess.seal(b"aad-1", b"secret").unwrap();
        // Wrong AAD rejected
        assert!(matches!(
            resp_sess.open(seq, b"aad-2", &ct),
            Err(SecurityError::DecryptFailed)
        ));
        // Tampered byte rejected
        ct[0] ^= 0xFF;
        assert!(matches!(
            resp_sess.open(seq, b"aad-1", &ct),
            Err(SecurityError::DecryptFailed)
        ));
        // Valid open succeeds once, replay is rejected
        ct[0] ^= 0xFF;
        assert_eq!(resp_sess.open(seq, b"aad-1", &ct).unwrap(), b"secret");
        assert!(matches!(
            resp_sess.open(seq, b"aad-1", &ct),
            Err(SecurityError::ReplayOrReorder { .. })
        ));
    }

    #[test]
    fn rejects_low_order_zero_public_key() {
        let init = EphemeralHandshake::new(PeerRole::Initiator);
        let res = init.complete([0u8; PUBLIC_KEY_LEN], [1u8; SESSION_NONCE_LEN]);
        assert!(matches!(res, Err(SecurityError::InvalidPublicKey)));
    }
}
