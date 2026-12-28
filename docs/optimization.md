# 8. Low-Memory, CPU, and Battery Optimization Strategy

MoBridge must run comfortably on budget and mid-range phones (e.g., TECNO Spark 10 5G) and modest Windows laptops without draining batteries or accumulating memory during multi-hour sessions.

---

## 1. Idle Resource Contract (When Disconnected)

| Resource | Required Idle State |
| --- | --- |
| Video Encoders (Win & And) | **0 active** (released, not paused) |
| Video Decoders (Win & And) | **0 active** (released, not paused) |
| `AudioRecord` / WaveRT Feed | **0 active** |
| Media Processing Threads | **0 running** |
| Polling Timers | **0 periodic media/USB polls** (event-driven attach notifications only) |
| Network Listeners | **0** when USB-only |
| React UI | Static idle view; telemetry event stream paused |
| Wake Locks (Android) | **0 held** |

---

## 2. Android Optimizations

- **Pure Native UI:** Jetpack Compose only — zero WebView, zero Flutter/React Native/Electron overhead.
- **Zero-Copy Video:**
  - Display: `MediaCodec` decodes directly into `SurfaceView` (no `TextureView` extra GPU composite pass when not transforming, no CPU readback).
  - Camera: CameraX/Camera2 feeds `MediaCodec.createInputSurface()` directly. Avoid `ImageAnalysis` during streaming.
- **Foreground Services (Android 14+ Compliant):**
  - Declare only the applicable service types: `connectedDevice`, `camera`, `microphone` (`FOREGROUND_SERVICE_CONNECTED_DEVICE`, `FOREGROUND_SERVICE_CAMERA`, `FOREGROUND_SERVICE_MICROPHONE`).
  - Start camera/microphone FGS types strictly from eligible visible user interactions after runtime permissions (`CAMERA`, `RECORD_AUDIO`, `POST_NOTIFICATIONS`) are granted.
  - Persistent notification displays which of the 3 services are active plus a one-tap **Stop** action.
  - Stop FGS immediately when session ends.
- **Screen & Battery Saving:**
  - Offer **Display Dim / Screen-Off Mode** (when Display is OFF and only Camera+Mic run, allow screen to turn off or drop brightness to minimum configurable level).
  - Show real charging state & battery level (`BATTERY_STATUS`) so users immediately see whether USB charging keeps up with draw.
- **Memory Discipline:**
  - Fixed-size reusable buffer pools for audio packets and mux chunks (`16 KiB`).
  - Bounded coroutine channels (`Channel.BUFFERED` with explicit small capacity, `DROP_OLDEST` only on droppable video paths).
  - No static references to `Activity`, `Surface`, or `Camera` across lifecycles.
  - Leak checks during Phase 6 sustained testing (Heap dumps / Android Studio Profiler).

---

## 3. Windows Host & UI Optimizations

- **Tauri 2 instead of Electron:** Minimal RAM & disk footprint; uses system WebView2 strictly for the control UI.
- **No Raw Media in JS:** React never receives raw frames, encoded bitstreams, or PCM buffers. Tauri pushes throttled JSON telemetry snapshots at **1–2 Hz** only when the window is visible (0 Hz when minimized to tray).
- **Single Lightweight Rust Host Process:** Combines connection manager, session manager, mux scheduler, and policy coordinator using Tokio async I/O without spawning redundant helper daemons.
- **Direct Hardware Acceleration:** GPU-based D3D11 scaling/color conversion and HW H.264 encode/decode (NVENC/QSV/AMF/MFT).
- **Driver Real-Time Hygiene:**
  - `IddCx`: No encoding, no blocking network calls inside swap-chain callbacks.
  - `camera-source`: Lock-free triple-buffer reads inside `IMFMediaStream`.
  - `audio-sysvad`: Zero allocations, zero waits, zero I/O inside WaveRT DPC/real-time callbacks.

---

## 4. Target Resource Budgets (To Validate in Phase 6 Benchmarks)

These are **engineering target ceilings** (not yet measured; actual numbers will be recorded in Phase 6):

| Metric | Target (Simultaneous All-On, 720p30 Disp + 480p30 Cam + 48kHz Mic) |
| --- | --- |
| Windows Host Service RSS (excluding driver/GPU VRAM) | ≤ 60 MB |
| Android App PSS (active all-on, excluding system codec memory) | ≤ 150 MB |
| Windows Host CPU (with HW encode/decode active) | ≤ 8% of total system CPU |
| Memory growth over 2-hour soak test | Flat (0 unbounded leaks) |
| Audio end-to-end latency | ≤ 45 ms |
| Display / Camera glass-to-glass latency (target) | ≤ 80–120 ms |
