# Security & Privacy Design

MoBridge operates **100% locally over one physical USB cable** with zero cloud backend, zero telemetry upload, and zero custom cryptographic algorithms.

---

## 1. Threat Model

1. **Unauthorized USB Host:** Plugging the phone into an untrusted laptop/kiosk must never expose camera, microphone, or pairing keys without explicit user approval on the phone.
2. **Untrusted / Malformed Packets:** A buggy or hostile peer sending oversized frames or invalid channel messages must not crash the host, Android app, or Windows drivers (OOM / buffer overflow).
3. **Cross-Process Windows Access:** Because `IddCx` (Session 0), `FrameServer.exe` (`LocalService`), and the user-session host interact via shared memory/handles, unauthorized local users/processes must not inject fake video/audio frames or hijack display output.
4. **Silent Privacy Violation:** Camera and microphone activity must always be unmistakable on both Windows and Android, with instant independent emergency stop.

---

## 2. Authentication, Pairing & Encryption

- **Explicit First-Time Pairing:**
  - When a new Windows host connects, the Android app displays a clear authorization prompt showing the computer name and a **6-digit verification code / SAS fingerprint** derived from the key exchange.
  - Nothing streams until the user taps **Allow** on the phone.
  - Users can view and **revoke** remembered computers anytime.
- **Transport Encryption & Handshake (`crates/security`):**
  - Ephemeral **X25519** key agreement (`x25519-dalek`, RFC 7748 low-order point check) + OS CSPRNG (`OsRng`).
  - **HKDF-SHA256** derives separate directional TX/RX keys and nonce salts bound to the full handshake transcript.
  - **ChaCha20-Poly1305** AEAD (`chacha20poly1305`) protects payloads and frame headers (AAD) with strict monotonic 64-bit per-direction counters to reject replay and reordering.
  - The 6-digit SAS code is derived strictly from the X25519 transcript as a visual out-of-band MITM check during initial pairing — **never** as a password, key, or encryption mechanism by itself.
  - Never implement custom crypto primitives.
- **Key Storage:**
  - **Android:** Android Keystore (hardware-backed Ed25519/ECDSA or AES key wrapping stored pairing tokens).
  - **Windows:** Windows DPAPI (`CryptProtectData`) scoped to the interactive user account.

---

## 3. Protocol & Driver Hardening

- **Strict Bounds Checking:** Every frame header checks `magic`, `version`, `channel_id`, `session_id`, and `payload_len <= MAX_CHANNEL_PAYLOAD` before allocating/copying.
- **Rate & Memory Caps:** Fixed bounded queues drop stale frames rather than growing memory.
- **Minimal Windows ACLs (SDDL):**
  - `shared-bridge` audio/display IPC objects restrict write access strictly to the MoBridge host process SID / interactive user SID.
  - `camera-source` shared ring grants read-only access to `NT AUTHORITY\LocalService` (`FrameServer.exe`) and read-write only to the MoBridge host.
- **Privacy Indicators & Emergency Stop:**
  - Android persistent foreground notification displays active services (`Display` / `Camera` / `Microphone`) + immediate **Stop All** button.
  - Android 14+ system green camera/mic indicator remains untouched and active.
  - Windows desktop UI displays clear live indicators per service + independent instant stop toggles.
  - Logs record state transitions, metrics, and errors **only** — never raw frames, audio samples, or private pairing keys.
