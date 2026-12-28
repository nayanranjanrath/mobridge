# 10. Development Milestone Checklist

Every phase has explicit exit criteria. **Do not** proceed to full driver implementation (Phases 3–5) until Phase 2 proves simultaneous tri-stream media flow on the physical **TECNO Spark 10 5G**.

---

## Phase 0 — Technical Feasibility & Environment Setup *(Current)*

- [x] Inspect workspace (`c:\Users\Nayan\Documents\CODE FILES\mobridge` — clean greenfield repo).
- [x] Audit installed Windows dev toolchains & record missing SDKs.
- [x] Write complete system architecture & data-flow diagrams (`docs/architecture.md`).
- [x] Write multiplexed protocol specification (`docs/protocol.md`).
- [x] Write USB transport comparison (`docs/usb-transport.md`).
- [x] Write Windows driver feasibility report (`docs/driver-development.md`).
- [x] Write Android capability-detection strategy (`docs/compatibility.md`).
- [x] Write media pipeline design (`docs/media-pipeline.md`).
- [x] Write thermal management policy (`docs/thermal-management.md`).
- [x] Write low-memory & battery optimization strategy (`docs/optimization.md`).
- [x] Write driver installation & signing plan (`docs/installation.md`).
- [x] Write security & privacy design (`docs/security.md`).
- [x] Record Architectural Decision Records (`docs/adr/`).
- [x] **Install missing toolchains (Phase 0–2 set, NO WDK yet):** Rust (`rustup 1.29.3`, `rustc`/`cargo 1.101.0` MSVC), VS 2022 Build Tools (`MSVC 14.44.35207`, `Windows SDK 10.0.26100.0`), CMake `4.5.2`, WebView2 `159.0.4402.78`, Android Studio `2026.2.3.7`, Temurin JDK `17.0.21.1+2`, Gradle `8.11.1`, Android SDK `cmdline-tools`, `platform-tools` (`adb 37.0.4`), `platforms;android-35`, `build-tools;35.0.0` (and `34.0.0`).
- [ ] **Inspect physical TECNO Spark 10 5G** using `scripts/probe-android-device.ps1` and fill measured values into `docs/compatibility.md` (currently blocked: no phone attached to `adb devices -l`).
- [ ] **Verify Windows GPU / NVENC encoder** capability on this host.

## Phase 1 — Connection Foundation *(Compiled & Unit-Tested — Live USB Test Pending Device)*

- [x] Initialize Cargo workspace (`crates/protocol`, `crates/transport`, `crates/session`, `crates/security`, `crates/telemetry`, `crates/media`, `host/session-manager`).
- [x] `cargo fmt --all -- --check`, `cargo check --workspace`, and `cargo test --workspace` passing (**12/12 unit tests**, 0 failed).
- [x] Security/review fixes: X25519 + HKDF-SHA256 + ChaCha20-Poly1305 AEAD (`crates/security`), lossless ceiling-padded coded dimensions (`crates/media`, desktop TS, Android Kotlin), explicit prototype ADB vs production USB transport distinction (`crates/transport`), byte + frame caps on `PriorityMuxQueue` (`crates/protocol`).
- [x] Desktop React + TypeScript + Vite build (`tsc --noEmit && vite build`) and `node --test` (**3/3 passed**).
- [x] Windows C++ `shared-bridge` CMake build (`MSVC 19.44`) and `ctest` (`ring_buffer_test` **1/1 passed**).
- [x] Android Gradle debug build (`:app:assembleDebug` with Gradle `8.11.1` + Temurin JDK `17` → `app-debug.apk`).
- [ ] Connect TECNO Spark 10 5G, run `adb devices -l` + `scripts/probe-android-device.ps1`, save report under `docs/device-reports/`, and verify live USB control channel + pairing + `CAP_REPORT`.

## Phase 2 — Simultaneous Media Pipeline Proof *(Initial 4.4s Live Proof Passed — Sustained Soak Pending)*

- [x] Universal device-independent capability negotiation (`crates/media/src/capability.rs` + upgraded `DeviceCapabilityProbe.kt` JSON report, 0 hardcoded OEM/codec checks).
- [x] Android Display Receiver (`MediaCodec` HW H.264 → `SurfaceView`), Camera2 Sender (`createInputSurface()` → HW H.264), Microphone Sender (`AudioRecord` 48 kHz mono PCM) wired in `TriStreamUsbServer.kt`.
- [x] Windows MF H.264 test display generator (`tools/display-test-gen/gen_h264.cpp` → `sample_720p30.h264`, 708 KB) + Rust `host/poc-runner` (USB-only `adb forward`, zero Wi-Fi).
- [x] **Full 20.0s live simultaneous 3-stream PASS on `TECNO KI8`** (report: `docs/device-reports/TECNO_KI8_phase2_20s_PASS_20261228.txt`, `POC_EXIT=0`, 0 disconnects, 0 crashes): Display `600` sent / `573` HW-decoded (`~30.2 FPS`), Camera `583` recv (`29.1 FPS` avg / `~30.1 FPS` steady, `20` IDRs), Mic `1,974` pkts (`758 kbps`, `avg_rms=0.00146`, `max_gap=46.4 ms`), `TOTAL PSS 81.4 MB`, `Thermal Status: 0`.
- [x] **End-to-end encrypted live desktop mirror + Camera + Mic (`20.0s`, USB-only):** X25519 + HKDF-SHA256 + ChaCha20-Poly1305 live between Rust (`x25519-dalek`/`chacha20poly1305`) and Android (`bcprov-jdk18on:1.79`), verified exact **`SAS=239685`** match, DXGI cursor compositing (`GetCursorInfo`/`DrawIconEx`), immersive landscape fullscreen (`SurfaceView` preserved across rotation), Display `565` sent / `534` HW-decoded, Camera `587` recv (`29.3 FPS`), Mic `1,990` pkts (`763 kbps`), `Thermal Status: 0`. Screenshot: `docs/device-reports/TECNO_KI8_encrypted_live_mirror.png`.
- [ ] Run **15-min sustained thermal/battery soak** + build **Phase 3 Virtual Camera (`MFCreateVirtualCamera`)** → **Phase 4 Virtual Mic (`SYSVAD`)** → **Phase 5 Extended Monitor (`IddCx`)**.

## Phase 3 — Virtual Camera (`MobileBridge Camera`)

- [ ] Implement `native/windows/shared-bridge` (SDDL-ACL triple-buffered NV12 ring buffer).
- [ ] Implement `native/windows/camera-source` (`MFCreateVirtualCamera`, `IMFMediaSourceEx`, `IMFMediaStream2`).
- [ ] Wire Rust host HW H.264 decoder → `shared-bridge` → virtual camera.
- [ ] Verify in Windows Camera, OBS Studio, Discord, and Zoom (including multi-consumer test & clean teardown).

## Phase 4 — Virtual Microphone (`MobileBridge Microphone`)

- [ ] Fork minimal WDM WaveRT capture-only driver from Microsoft `SYSVAD` into `native/windows/audio-sysvad`.
- [ ] Replace simulated buffer feed with lock-free shared-memory ring buffer + underrun fade-to-zero + drift compensation.
- [ ] Test-sign on isolated dev environment and verify in Windows Sound Settings, Voice Recorder, and OBS.

## Phase 5 — Virtual Display (`MobileBridge Display`)

- [ ] Implement `native/windows/display-idd` (`IddCx` UMDF 2.x driver, Session 0).
- [ ] Implement DXGI shared-texture broker (with logged staging fallback) and HW H.264 encoder (NVENC/QSV/AMF/MFT).
- [ ] Verify Windows **Extend Mode**, independent resolutions/refresh rates, static-screen skip, and hot plug/unplug.

## Phase 6 — Performance, Quality Controls & Thermal Adaptation

- [ ] Independent Camera quality UI & live reconfiguration (`360p`–`1080p`, `15`–`60` FPS as supported, bitrate presets).
- [ ] Independent Display quality UI (`Power Saver` / `Balanced` / `Smooth` / `Custom`).
- [ ] Smart Thermal Mode (`PowerManager.OnThermalStatusChangedListener`, 6-step ladder, hysteresis & recovery).
- [ ] Adaptive bandwidth controller & battery/power-saving modes.
- [ ] Benchmark USB Tethering (NCM/RNDIS) vs AOA v2 on TECNO Spark 10 5G for production transport decision.
- [ ] Run 2-hour sustained soak test, memory-leak audit, and all-7-combinations matrix test.

## Phase 7 — Complete Simultaneous Integration

- [ ] Pass primary acceptance test: **One USB cable → Enable All → Extended Desktop + OBS Webcam + Windows Microphone simultaneously**.
- [ ] Test all 7 active combinations + stop/start/error/recovery isolation tests (killing one stream leaves other two alive).
- [ ] Test laptop restart, app restart, phone lock/backgrounding, cable unplug/replug.

## Phase 8 — Final Product & Distribution

- [ ] Polished React + Tauri UI and Android Compose UI (simple defaults, Advanced panel separated).
- [ ] Production driver signing (EV + Attestation/WHQL) and signed installer + clean zero-phantom uninstaller.
- [ ] Release Android APK/AAB with zero USB-debugging requirement for end users.
- [ ] Complete compatibility matrix across budget, mid-range, and flagship devices.
- [ ] User & troubleshooting documentation.
