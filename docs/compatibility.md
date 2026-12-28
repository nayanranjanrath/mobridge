# 5. Android Runtime Capability-Detection Strategy

MoBridge **never assumes** a device's codecs, camera resolutions, frame rates, RAM, or simultaneous encode/decode capacity from marketing specs or hardcoded phone models. Every connected Android phone runs a lightweight runtime capability probe (`apps/android/capability/`) during connection handshake and produces a structured `CAP_REPORT`.

---

## 1. First Development Target: TECNO Spark 10 5G

> **Verification Status:** `PROBED ON DEVICE (2026-12-28)` — Raw dumps saved in [TECNO_KI8_20261228-191138.txt](device-reports/TECNO_KI8_20261228-191138.txt) and [TECNO_KI8_codecs_cameras_usb.txt](device-reports/TECNO_KI8_codecs_cameras_usb.txt). Simultaneous tri-stream streaming test is **NOT RUN YET** (next Phase 2 milestone).

| Property | Measured Value | Probe Source |
| --- | --- | --- |
| Model / Device | `TECNO KI8` (`TECNO-KI8`, `KI8-GL`) | `adb devices -l` / `getprop` |
| Android Version / API Level | **Android 13 (API 33)**, `arm64-v8a` | `getprop ro.build.version.*` |
| SoC / Hardware Platform | **`mt6833`** (MediaTek) | `ro.board.platform` / `ro.hardware` |
| Physical RAM / Available RAM (Idle) | **7,834,604 kB (~7.47 GiB)** / **4,002,320 kB (~3.82 GiB)** | `/proc/meminfo` |
| Rear Camera (`0`) Level / Orient / FPS | **`FULL`**, `PER_FRAME_CONTROL`, `90°`, flash `true`, FPS: `[10,10]`, `[15,15]`, `[5,20]`, `[15,20]`, `[20,20]`, `[5,30]`, **`[30,30]`** (max **30 FPS**) | `dumpsys media.camera` |
| Front Camera (`1`) Level / Orient / FPS | **`FULL`**, `PER_FRAME_CONTROL`, `270°`, flash `true`, FPS: `[10,10]`, `[15,15]`, `[5,20]`, `[15,20]`, `[20,20]`, `[5,30]`, **`[30,30]`** (max **30 FPS**) | `dumpsys media.camera` |
| HW H.264 Encoder | **`c2.mtk.avc.encoder`** (`OMX.MTK.VIDEO.ENCODER.AVC`), `160×160`–`2560×1440`, alignment **`16×16`**, `max=16` instances, **`1920×1080@30`** perf point | `/vendor/etc/media_codecs_c2.xml` |
| HW H.264 Decoder | **`c2.mtk.avc.decoder`** (`OMX.MTK.VIDEO.DECODER.AVC`), `64×64`–`2560×1440`, `max=32` instances, **`1920×1080@30`** perf point | `/vendor/etc/media_codecs_c2.xml` |
| Opus SW Encoder | `c2.android.opus.encoder` (up to `512 kbps`, CBR) | `/vendor/etc/media_codecs_c2.xml` |
| Simultaneous 720p30 Dec + 480p30 Enc | `PENDING — Phase 2 Live PoC` | Not run yet |
| Simultaneous 1080p30 Dec + 720p30 Enc | `PENDING — Phase 2 Live PoC` | Not run yet |
| USB Throughput (64 MiB bench) | **Push: 28.3 MB/s (212.9 Mbps wall)** · **Pull: 35.7 MB/s (188.9 Mbps wall)** | `adb push` / `adb pull` |
| USB Charging / AOA | `USB powered: true`, **`500 mA @ 5 V` (2.5 W SDP)**; `usb_accessory` AOA handshake event seen | `dumpsys battery` / `dumpsys usb` |
| Thermal HAL Baseline | **ThermalHAL 2.0**, `Status: 0 (NONE)`, `CPU 36.2°C`, `SKIN 35.8°C`, `BATTERY 32.8°C`; `SEVERE` at `SKIN 50°C` / `BATTERY 50°C` / `CPU 85°C` | `dumpsys thermalservice` |
| MoBridge App Idle Memory | **`TOTAL PSS: 73.7 MB`** (`Native Heap 16.7 MB`, `Dalvik Heap 2.7 MB`) | `dumpsys meminfo com.mobridge.android` |

---

## 2. Runtime Probe Modules

### 2.1 Codec Discovery (`MediaCodecList`)
Uses `MediaCodecList(MediaCodecList.REGULAR_CODECS)` and inspects every codec supporting `video/avc` (H.264):
- **Hardware check (API 29+):** `codecInfo.isHardwareAccelerated && !codecInfo.isSoftwareOnly` (on API < 29, fall back to prefix heuristics rejecting `OMX.google.*` and `c2.android.*` unless explicitly flagged as software fallback).
- **Capabilities:**
  - `VideoCapabilities.supportedWidths`, `supportedHeights`, `getSupportedFrameRatesFor(w, h)`, `bitrateRange`, `isSizeAndRateSupported(w, h, fps)`.
  - `VideoCapabilities.getSupportedPerformancePoints()` (API 29+): check whether a single hardware codec advertises a performance point covering the requested `(w, h, fps)`.
  - `CodecCapabilities.getMaxSupportedInstances()` (where reported).
  - Supported color formats (prefer `COLOR_FormatSurface` for zero-copy camera encoder input).
  - Low-latency decode support (API 30+): `FEATURE_LowLatency` / `KEY_LOW_LATENCY`.
- **Report limitation clearly:** Never enable software encoding by default on low-resource devices.

### 2.2 Camera Discovery (CameraX + Camera2 Interop)
Inspect every camera ID via `CameraManager.getCameraIdList()` and `CameraCharacteristics`:
- `LENS_FACING` (`FRONT` / `BACK` / `EXTERNAL`).
- `INFO_SUPPORTED_HARDWARE_LEVEL` (`LEGACY`, `LIMITED`, `FULL`, `LEVEL_3`).
- `SCALER_STREAM_CONFIGURATION_MAP`:
  - `getOutputSizes(SurfaceTexture::class.java)` / `MediaCodec::class.java` — prioritize sizes natively supported for zero-copy `Surface` recording.
  - `getOutputMinFrameDuration(MediaCodec::class.java, size)` to compute real maximum FPS per resolution.
- `CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES` to filter offered FPS choices (`15`, `24`, `30`, `60`) to **actually supported ranges**.
- `SENSOR_ORIENTATION` for accurate rotation metadata.
- **Stream combination check:** Validate that requested Camera + Preview (only when preview is visible!) fits within the hardware level's guaranteed stream combination table.

### 2.3 Memory, Thermal, and Audio Discovery
- **Memory:** `ActivityManager.MemoryInfo` (`totalMem`, `availMem`, `lowMemory`, `threshold`) and `isLowRamDevice`.
- **Thermal:** `PowerManager.getCurrentThermalStatus()` (API 29+) and `PowerManager.getThermalHeadroom()` (API 30+) if supported (note: OEMs may return `NaN` for headroom; handle gracefully).
- **Audio:** Test `AudioRecord.getMinBufferSize(48000, CHANNEL_IN_MONO, ENCODING_PCM_16BIT)` and stereo availability; check `AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE` / `PROPERTY_OUTPUT_FRAMES_PER_BUFFER` for buffer sizing hints.

---

## 3. Concurrent Hardware Codec Verification (Critical!)

Supporting H.264 decode at 1080p30 **and** H.264 encode at 720p30 *individually* does **not** prove a budget SoC can sustain both simultaneously without dropping frames or starving memory bandwidth.

During Phase 2 (and optional first-run Quick Calibration on unknown phones):

1. Start from the **conservative baseline**:
   - Display decode: `1280×720 @ 30 FPS`
   - Camera encode: `854×480 @ 30 FPS` (or nearest native 4:3/16:9 size if 854×480 is unsupported)
   - Microphone: `48 kHz mono 16-bit PCM`
2. Measure for 10 seconds: actual decode FPS, actual encode FPS, encoder queue latency, dropped frames, memory delta, and thermal status.
3. Cache the verified concurrent ceiling keyed by `(device model, Android SDK, codec names)` and only offer resolutions/FPS proven reliable in both the Windows and Android UIs.
4. Provide an explicit **"Re-run Hardware Check"** button if users want to test higher profiles.
5. Note on `854×480`: Many hardware H.264 encoders require dimensions aligned to multiples of **16**. Never silently crop `854×480` down to `848×480`: either negotiate a natively supported sensor size (exact match or smallest size `>= target` for GPU downscaling) or pad UP to coded dimensions (`864×480`) while preserving visible dimensions (`854×480`, `cropRight = 10`) via SPS crop metadata / display rect!
