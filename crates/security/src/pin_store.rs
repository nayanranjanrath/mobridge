//! OS-protected long-term paired-peer identity pin store.
//!
//! - On Windows: encrypts the peer list at rest using **Windows DPAPI**
//!   (`CryptProtectData` / `CryptUnprotectData`, scoped strictly to the current user).
//! - Refuses silent identity replacement: if an already-pinned `device_id` presents
//!   a different fingerprint, `PinError::FingerprintMismatch` is returned until the
//!   user explicitly revokes and re-pairs the device.
//! - Zero custom cryptography; zero plaintext credential files on disk.

use std::fs;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use thiserror::Error;

use crate::PairedDevice;

#[derive(Debug, Error)]
pub enum PinError {
    #[error("I/O error accessing pin store: {0}")]
    Io(#[from] std::io::Error),
    #[error("serialization error in pin store: {0}")]
    Serde(#[from] serde_json::Error),
    #[error("OS secret protection failed: {0}")]
    Protection(String),
    #[error("identity mismatch for paired device '{device_id}': pinned {expected}, got {got}")]
    FingerprintMismatch {
        device_id: String,
        expected: String,
        got: String,
    },
}

#[derive(Debug, Default, Serialize, Deserialize)]
struct PinFilePayload {
    version: u8,
    peers: Vec<PairedDevice>,
}

/// Manages explicitly authorized peer devices encrypted at rest with Windows DPAPI.
pub struct PeerPinStore {
    path: PathBuf,
    peers: Vec<PairedDevice>,
}

impl PeerPinStore {
    pub fn default_path() -> PathBuf {
        #[cfg(windows)]
        {
            if let Ok(local) = std::env::var("LOCALAPPDATA") {
                return PathBuf::from(local).join("MoBridge").join("paired_peers.dpapi");
            }
        }
        PathBuf::from("paired_peers.dpapi")
    }

    pub fn load_default() -> Result<Self, PinError> {
        Self::load(Self::default_path())
    }

    pub fn load(path: impl AsRef<Path>) -> Result<Self, PinError> {
        let path = path.as_ref().to_path_buf();
        if !path.exists() {
            return Ok(Self {
                path,
                peers: Vec::new(),
            });
        }
        let encrypted = fs::read(&path)?;
        if encrypted.is_empty() {
            return Ok(Self {
                path,
                peers: Vec::new(),
            });
        }
        let plaintext = dpapi_unprotect(&encrypted)?;
        let parsed: PinFilePayload = serde_json::from_slice(&plaintext)?;
        Ok(Self {
            path,
            peers: parsed.peers,
        })
    }

    pub fn save(&self) -> Result<(), PinError> {
        if let Some(parent) = self.path.parent() {
            if !parent.as_os_str().is_empty() {
                fs::create_dir_all(parent)?;
            }
        }
        let payload = PinFilePayload {
            version: 1,
            peers: self.peers.clone(),
        };
        let plaintext = serde_json::to_vec(&payload)?;
        let protected = dpapi_protect(&plaintext)?;
        let tmp = self.path.with_extension("dpapi.tmp");
        fs::write(&tmp, &protected)?;
        fs::rename(&tmp, &self.path)?;
        Ok(())
    }

    pub fn list(&self) -> &[PairedDevice] {
        &self.peers
    }

    pub fn is_trusted(&self, device_id: &str) -> bool {
        self.peers.iter().any(|p| p.device_id == device_id)
    }

    /// Checks whether a connecting device matches its pinned fingerprint.
    /// Returns:
    /// - `Ok(true)` if pinned and matching.
    /// - `Ok(false)` if not yet paired (caller must prompt user / require explicit Trust).
    /// - `Err(FingerprintMismatch)` if previously pinned with a DIFFERENT key.
    pub fn check_pin(&self, device_id: &str, fingerprint_hex: &str) -> Result<bool, PinError> {
        if let Some(existing) = self.peers.iter().find(|p| p.device_id == device_id) {
            if existing.pubkey_fingerprint_hex.eq_ignore_ascii_case(fingerprint_hex) {
                return Ok(true);
            }
            return Err(PinError::FingerprintMismatch {
                device_id: device_id.to_string(),
                expected: existing.pubkey_fingerprint_hex.clone(),
                got: fingerprint_hex.to_string(),
            });
        }
        Ok(false)
    }

    /// Explicitly trusts and pins a peer after user approval, persisting via DPAPI.
    pub fn trust_peer(
        &mut self,
        device_id: impl Into<String>,
        display_name: impl Into<String>,
        fingerprint_hex: impl Into<String>,
    ) -> Result<PairedDevice, PinError> {
        let device_id = device_id.into();
        let display_name = display_name.into();
        let fingerprint_hex = fingerprint_hex.into();
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);

        let entry = PairedDevice {
            device_id: device_id.clone(),
            display_name,
            pubkey_fingerprint_hex: fingerprint_hex,
            authorized_at_unix_s: now,
        };
        if let Some(slot) = self.peers.iter_mut().find(|p| p.device_id == device_id) {
            *slot = entry.clone();
        } else {
            self.peers.push(entry.clone());
        }
        self.save()?;
        Ok(entry)
    }

    /// Revokes a paired peer immediately and updates the DPAPI-protected store.
    pub fn revoke_peer(&mut self, device_id: &str) -> Result<bool, PinError> {
        let before = self.peers.len();
        self.peers.retain(|p| p.device_id != device_id);
        let removed = self.peers.len() != before;
        if removed {
            self.save()?;
        }
        Ok(removed)
    }
}

#[cfg(windows)]
mod win_dpapi {
    use std::ffi::c_void;
    use std::ptr;

    use super::PinError;

    const CRYPTPROTECT_UI_FORBIDDEN: u32 = 0x1;

    #[repr(C)]
    struct DataBlob {
        cb_data: u32,
        pb_data: *mut u8,
    }

    #[link(name = "crypt32")]
    extern "system" {
        fn CryptProtectData(
            p_data_in: *const DataBlob,
            sz_data_descr: *const u16,
            p_optional_entropy: *const DataBlob,
            pv_reserved: *mut c_void,
            p_prompt_struct: *mut c_void,
            dw_flags: u32,
            p_data_out: *mut DataBlob,
        ) -> i32;

        fn CryptUnprotectData(
            p_data_in: *const DataBlob,
            ppsz_data_descr: *mut *mut u16,
            p_optional_entropy: *const DataBlob,
            pv_reserved: *mut c_void,
            p_prompt_struct: *mut c_void,
            dw_flags: u32,
            p_data_out: *mut DataBlob,
        ) -> i32;
    }

    #[link(name = "kernel32")]
    extern "system" {
        fn LocalFree(h_mem: *mut c_void) -> *mut c_void;
    }

    fn entropy_blob() -> (Vec<u8>, DataBlob) {
        let mut ent = b"MoBridge-PeerPinStore-v1".to_vec();
        let blob = DataBlob {
            cb_data: ent.len() as u32,
            pb_data: ent.as_mut_ptr(),
        };
        (ent, blob)
    }

    pub fn protect(data: &[u8]) -> Result<Vec<u8>, PinError> {
        let mut input = data.to_vec();
        let in_blob = DataBlob {
            cb_data: input.len() as u32,
            pb_data: input.as_mut_ptr(),
        };
        let (_ent, ent_blob) = entropy_blob();
        let mut out_blob = DataBlob {
            cb_data: 0,
            pb_data: ptr::null_mut(),
        };
        let ok = unsafe {
            CryptProtectData(
                &in_blob,
                ptr::null(),
                &ent_blob,
                ptr::null_mut(),
                ptr::null_mut(),
                CRYPTPROTECT_UI_FORBIDDEN,
                &mut out_blob,
            )
        };
        if ok == 0 || out_blob.pb_data.is_null() {
            return Err(PinError::Protection("CryptProtectData failed".into()));
        }
        let slice = unsafe { std::slice::from_raw_parts(out_blob.pb_data, out_blob.cb_data as usize) };
        let res = slice.to_vec();
        unsafe {
            LocalFree(out_blob.pb_data as *mut c_void);
        }
        Ok(res)
    }

    pub fn unprotect(data: &[u8]) -> Result<Vec<u8>, PinError> {
        let mut input = data.to_vec();
        let in_blob = DataBlob {
            cb_data: input.len() as u32,
            pb_data: input.as_mut_ptr(),
        };
        let (_ent, ent_blob) = entropy_blob();
        let mut out_blob = DataBlob {
            cb_data: 0,
            pb_data: ptr::null_mut(),
        };
        let ok = unsafe {
            CryptUnprotectData(
                &in_blob,
                ptr::null_mut(),
                &ent_blob,
                ptr::null_mut(),
                ptr::null_mut(),
                CRYPTPROTECT_UI_FORBIDDEN,
                &mut out_blob,
            )
        };
        if ok == 0 || out_blob.pb_data.is_null() {
            return Err(PinError::Protection("CryptUnprotectData failed".into()));
        }
        let slice = unsafe { std::slice::from_raw_parts(out_blob.pb_data, out_blob.cb_data as usize) };
        let res = slice.to_vec();
        unsafe {
            LocalFree(out_blob.pb_data as *mut c_void);
        }
        Ok(res)
    }
}

#[cfg(windows)]
fn dpapi_protect(data: &[u8]) -> Result<Vec<u8>, PinError> {
    win_dpapi::protect(data)
}

#[cfg(windows)]
fn dpapi_unprotect(data: &[u8]) -> Result<Vec<u8>, PinError> {
    win_dpapi::unprotect(data)
}

#[cfg(not(windows))]
fn dpapi_protect(_data: &[u8]) -> Result<Vec<u8>, PinError> {
    Err(PinError::Protection(
        "DPAPI pin store is only supported on Windows hosts".into(),
    ))
}

#[cfg(not(windows))]
fn dpapi_unprotect(_data: &[u8]) -> Result<Vec<u8>, PinError> {
    Err(PinError::Protection(
        "DPAPI pin store is only supported on Windows hosts".into(),
    ))
}

#[cfg(test)]
#[cfg(windows)]
mod tests {
    use super::*;

    #[test]
    fn dpapi_roundtrip_pin_mismatch_and_revoke() {
        let dir = std::env::temp_dir().join(format!("mobridge_pin_test_{}", std::process::id()));
        let path = dir.join("paired_peers.dpapi");
        let _ = fs::remove_dir_all(&dir);

        {
            let mut store = PeerPinStore::load(&path).unwrap();
            assert!(!store.is_trusted("SERIAL-1"));
            assert_eq!(store.check_pin("SERIAL-1", "deadbeef").unwrap(), false);
            store
                .trust_peer("SERIAL-1", "Test Android", "deadbeef01020304")
                .unwrap();
            assert!(store.is_trusted("SERIAL-1"));
        }

        // File on disk must NOT contain plaintext device name/fingerprint.
        let raw = fs::read(&path).unwrap();
        let raw_text = String::from_utf8_lossy(&raw);
        assert!(!raw_text.contains("deadbeef01020304"));
        assert!(!raw_text.contains("Test Android"));

        // Reload and verify match + mismatch rejection + revoke.
        let mut reloaded = PeerPinStore::load(&path).unwrap();
        assert_eq!(
            reloaded.check_pin("SERIAL-1", "deadbeef01020304").unwrap(),
            true
        );
        assert!(matches!(
            reloaded.check_pin("SERIAL-1", "cafebabe99999999"),
            Err(PinError::FingerprintMismatch { .. })
        ));
        assert!(reloaded.revoke_peer("SERIAL-1").unwrap());
        assert!(!reloaded.is_trusted("SERIAL-1"));

        let _ = fs::remove_dir_all(&dir);
    }
}
