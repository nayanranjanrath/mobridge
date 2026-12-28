# 6. Media Pipeline Design

Each of the three media streams operates independently with bounded queues, reused buffers, hardware codecs where available, and explicit quality controls.

---

## 1. Display Pipeline (Windows → Android)

```text
Windows Desktop (Extend Mode)
  → IddCx UMDF 2.x SwapChain (ID3D11Texture2D, dirty-frame driven)
  → Shared DXGI NT Handle (triple-buffered GPU pool; staging fallback logged)
  → HW H.264 Encoder (NVENC / QSV / AMF / HW MFT; CBR/capped VBR, 0 B-frames, repeat SPS/PPS)
  → Rust Mux (Ch1, P3, 16 KiB chunks, droppable stale P-frames)
  → Single USB Cable
  → Android Demux (Ch1)
  → Bounded AU Reassembly Queue (max 2 frames / 1 MiB)
  → Android MediaCodec HW H.264 Decoder (KEY_LOW_LATENCY where supported)
  → Direct Output Surface (SurfaceView — zero CPU pixel copy!)
```

### Independent Display Quality Profiles

| Profile | Resolution | FPS | Suggested Initial Bitrate | Notes |
| --- | :---: | :---: | ---: | --- |
| **Power Saver** | `1280×720` | `30` | `1.5–2.5 Mbps` | Default safe profile for budget phones & sustained sessions |
| **Balanced** | `1920×1080` | `30` | `3.0–5.0 Mbps` | Crisp text, moderate decode & thermal load |
| **Smooth** | `1920×1080` | `60` | `6.0–10.0 Mbps` | Only offered when phone concurrent probe & USB verify support |
| **Custom** | User-selected | User-selected | User-selected | Constrained to negotiated `IddCx` + `MediaCodec` modes |

- **Aspect Ratio & Orientation:** `SurfaceView` scales with letterbox/fit preserving Windows monitor aspect ratio; supports portrait & landscape dynamically via `SURFACE_SCALING_MODE` / layout transform.
- **Latency Management:** Track `pts_us` and render time; if >2 frames back up, drop non-reference/stale frames until next IDR and emit `KEYFRAME_REQUEST`.
- **Static Desktop Optimization:** When `IddCx` produces no dirty rects, skip encoding duplicate frames to slash power, heat, and USB traffic.
- **Cleanup:** On `STOP` or USB disconnect, flush/stop/release `MediaCodec` immediately and keep no idle decoder instance.

---

## 2. Camera Pipeline (Android → Windows)

```text
Android Camera Sensor
  → CameraX (VideoCapture/SurfaceProvider) or Camera2 (when lower-level FPS/control needed)
  → Direct MediaCodec Input Surface (COLOR_FormatSurface — zero CPU YUV copy!)
    └─ Optional GPU EGL transform/scale ONLY when sensor native size ≠ target size
  → HW H.264 Encoder (low-latency, 0 B-frames, inline SPS/PPS, IDR on request)
  → Android Mux (Ch2, P2, 16 KiB chunks, droppable stale P-frames)
  → Single USB Cable
  → Rust Demux (Ch2)
  → Bounded AU Reassembly Queue (max 2 frames / 512 KiB)
  → Windows HW H.264 Decoder (MFT / D3D11 Video Acceleration)
  → Triple-Buffered NV12 Shared Frame Ring (shared-bridge, SDDL ACL for LocalService)
  → Media Foundation Virtual Camera Source (IMFMediaSource → Frame Server)
  → OBS / Zoom / Discord / Windows Camera
```

### Independent Camera Quality Control

| Quality | Target Resolution | Macroblock-Aligned Negotiation Note | Suggested Initial Bitrate Range |
| --- | :---: | --- | ---: |
| **360p** | `640×360` | Check `widthAlignment`/`heightAlignment` (e.g., `640×368` crop or `640×360` if aligned 8) | `0.3–0.8 Mbps` |
| **480p** | `854×480` | `854` is not ×16 aligned; negotiate native `848×480`/`864×480`/`640×480` or GPU crop | `0.5–1.2 Mbps` |
| **720p** | `1280×720` | ×16 aligned natively on almost all sensors | `1.0–3.0 Mbps` |
| **1080p** | `1920×1080` | Check `heightAlignment` (`1080` mod 16 = 8; standard H.264 encoders support via crop rect) | `2.0–6.0 Mbps` |

- **Selectable FPS:** `15`, `24`, `30`, `60` — filtered strictly to verified `CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES` + codec performance points.
- **Bitrate Presets:** `Low`, `Balanced`, `High`, or `Auto`.
- **Other Controls:** Front/Rear lens switch, orientation metadata (`0°/90°/180°/270°`), start/stop independent of Display and Mic.
- **UI Sync:** Any change made in Windows or Android emits `SERVICE_RECONFIG` / `SERVICE_STATE` on `CONTROL` (`Ch0`) with the **actual negotiated resolution & FPS** so both UIs always agree.
- **Safe Reconfiguration:** Switching resolution/lens transitions **only** Camera through `RECONFIGURING → ACTIVE`; Display and Microphone keep streaming uninterrupted.
- **No Unnecessary CPU Work:** Do **not** attach `ImageAnalysis` during streaming. Do **not** render the local camera preview when the Android app is backgrounded or when preview is toggled off.
- **Fallback Policy:** Hardware encoder is mandatory by default. If unavailable, report the limitation clearly and offer an explicit opt-in low-quality software fallback (`360p/480p @ 15 FPS` cap) only with a warning.

---

## 3. Microphone Pipeline (Android → Windows)

```text
Android Microphone
  → AudioRecord (48 kHz, Mono, PCM 16-bit, low-latency buffer ~10–20 ms)
    └─ Optional Noise Suppression / AGC (OFF by default to save CPU & preserve raw signal)
  → PCM s16le (dev/compat mode) OR Opus (optional bandwidth-saving mode)
  → Android Mux (Ch3, P1 — highest media priority, never blocked by video)
  → Single USB Cable
  → Rust Demux (Ch3)
  → Optional Opus Decoder (in native Rust/C++ helper)
  → Lock-Free SPSC Shared-Memory Ring Buffer (target fill 20–30 ms, drift compensated)
  → SYSVAD-Based WDM WaveRT Capture Driver ("MobileBridge Microphone")
  → WASAPI Capture (OBS / Zoom / Discord / Windows Sound)
```

### Audio Parameters
- **Default:** `48 kHz`, Mono, 16-bit PCM (`768 kbps` raw; `10 ms` packet = `960 bytes`).
- **Optional Opus:** `32–64 kbps` mono (great if link bandwidth is severely degraded, though adds ~1–2% CPU on budget phones — benchmark on TECNO Spark 10 5G before making default).
- **Optional Stereo:** Enabled only if the phone exposes reliable stereo capture and user selects it.
- **Buffering:** Reuse a fixed pool of `10 ms` byte buffers on Android (zero per-frame heap allocation).
- **Underrun / Overrun:** SYSVAD fades smoothly to zero on underrun and tracks atomic counters exposed in Diagnostics.

---

## 4. Adaptive Bandwidth Coordination

Monitors per-channel TX/RX throughput, send-queue occupancy, RTT (`PING/PONG`), and dropped frames every 500 ms while active:

1. **Preserve Microphone First** (`Ch3` is never throttled unless physically disconnected).
2. **Adjust Camera Bitrate** within its current tier range before dropping Camera FPS/resolution.
3. **Adjust Display Bitrate / FPS** if downlink queue occupancy stays elevated for >2 seconds.
4. **Hysteresis:** Require sustained headroom for ≥10 seconds before stepping bitrate back up, preventing oscillation.
5. **Never drop the whole session** due to temporary congestion.
