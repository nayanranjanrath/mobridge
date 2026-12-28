# 1 & 2. System Architecture and Data Flow

## 1. Design Principles

MoBridge is a native cross-platform device bridge optimized for **sustained simultaneous operation** over a single physical USB cable, including on budget and mid-range Android devices (starting with the TECNO Spark 10 5G).

Core invariants:

1. **Independence of the Three Streams:** Display, Camera, and Microphone each own an isolated logical channel, bounded queue, worker lifecycle, and state machine. Starting, stopping, reconfiguring, or recovering one service never tears down the other two.
2. **All 7 Active Combinations Are First-Class:** No mutually exclusive mode flags exist anywhere in the protocol, session manager, UI, or drivers.
3. **Zero-Copy First:** Raw video frames stay on the GPU or inside hardware media surfaces (`ID3D11Texture2D` / `AHardwareBuffer` / `MediaCodec` input & output `Surface`) wherever possible. The control plane and UI (React/JavaScript) never touch raw video or audio samples.
4. **Control Plane vs. Media Plane Separation:** The Rust session manager orchestrates lifecycle, negotiation, thermal feedback, and diagnostics, while media frames travel directly along dedicated bounded queues between transport workers and native codecs/drivers.
5. **Transport-Independent Protocol:** The multiplexed binary protocol runs unchanged over ADB-over-USB (dev), USB tethering (NCM/RNDIS), or Android Open Accessory (AOA v2). Wi-Fi is never used silently when USB-only mode is selected.
6. **Minimal Idle Footprint:** When disconnected or idle, zero encoders, zero decoders, zero `AudioRecord` handles, and zero polling loops run.

---

## 2. High-Level System Architecture

```mermaid
flowchart TB
    subgraph WIN["Windows Laptop"]
        direction TB
        UI["MoBridge Desktop UI<br/>(React + TypeScript + Vite + Tauri 2)"]
        IPC_UI["Tauri IPC<br/>(Commands + Throttled Telemetry Events)"]

        subgraph HOST["MoBridge Rust Host Process (Low-overhead Native Service)"]
            direction TB
            SM["Session Manager<br/>(Global + 3 Independent FSMs)"]
            BM["Adaptive Bandwidth &<br/>Thermal Policy Coordinator"]
            CM["Connection Manager<br/>(Pairing, Auth, TLS 1.3/AEAD, Reconnect)"]
            MUX_W["Multiplexed USB Transport<br/>(Priority Scheduler + Bounded Queues)"]
            DIAG["Telemetry & Diagnostics<br/>(Metrics Ring, Logs — No Media)"]
        end

        subgraph NATIVE["Windows Native Media & Driver Layer (C++ / WDK / SDK)"]
            direction TB
            subgraph DISP_W["Display Path (Win → Android)"]
                IDD["IddCx UMDF 2.x Driver<br/>(Session 0 Virtual Monitor)"]
                SH_DISP["Shared DXGI Handle /<br/>D3D11 Frame Broker"]
                ENC_W["HW H.264 Encoder<br/>(NVENC / QSV / AMF / MFT)"]
            end

            subgraph CAM_W["Camera Path (Android → Win)"]
                DEC_W["HW H.264 Decoder<br/>(MFT / D3D11 Video)"]
                SH_CAM["Shared Frame Queue<br/>(Triple-Buffered NV12/D3D11)"]
                MFCAM["MF Virtual Camera Source<br/>(IMFMediaSource — 'MobileBridge Camera')"]
            end

            subgraph AUD_W["Audio Path (Android → Win)"]
                ADEC_W["PCM Pass-Through /<br/>Opus Decoder"]
                SH_AUD["Lock-Free SPSC Ring Buffer<br/>(Shared Memory Section)"]
                SYSVAD["SYSVAD-Based WDM Driver<br/>(WaveRT — 'MobileBridge Microphone')"]
            end
        end

        APPS_W["Windows Consumer Apps<br/>(Extend Desktop / OBS / Zoom / Discord / Sound)"]
    end

    USB[("ONE Physical USB Cable<br/>(ADB / USB Tethering / AOA v2)")]

    subgraph AND["Android Smartphone (Kotlin + Jetpack Compose)"]
        direction TB
        UI_A["Compose UI<br/>(Auth Prompt, Status, Controls, Preview)"]
        FGS["Foreground Service Host<br/>(connectedDevice | camera | microphone)"]

        subgraph CORE_A["Android Core Managers"]
            direction TB
            SM_A["Session & Capability Manager<br/>(MediaCodecList + Camera2/X Probe)"]
            THM_A["Thermal & Power Monitor<br/>(PowerManager Thermal API + Battery)"]
            MUX_A["Multiplexed USB Transport<br/>(Priority Scheduler + Bounded Queues)"]
        end

        subgraph MEDIA_A["Android Independent Media Pipelines"]
            direction TB
            DISP_A["Display Receiver<br/>(MediaCodec HW H.264 → SurfaceView)"]
            CAM_A["Camera Sender<br/>(CameraX/2 → Input Surface → HW H.264)"]
            MIC_A["Microphone Sender<br/>(AudioRecord 48kHz Mono → PCM/Opus)"]
        end
    end

    UI <--> IPC_UI <--> SM
    SM --- CM --- MUX_W
    SM --- BM
    SM --- DIAG
    MUX_W <--> USB <--> MUX_A

    IDD -->|"DXGI Shared Texture / Notify"| SH_DISP --> ENC_W -->|"H.264 Ch1"| MUX_W
    MUX_W -->|"H.264 Ch2"| DEC_W --> SH_CAM --> MFCAM
    MUX_W -->|"PCM/Opus Ch3"| ADEC_W --> SH_AUD --> SYSVAD

    APPS_W -.->|"Desktop Composition"| IDD
    MFCAM -.->|"Frame Server"| APPS_W
    SYSVAD -.->|"WASAPI Capture"| APPS_W

    MUX_A -->|"H.264 Ch1"| DISP_A
    CAM_A -->|"H.264 Ch2"| MUX_A
    MIC_A -->|"PCM/Opus Ch3"| MUX_A

    UI_A <--> FGS
    FGS --- SM_A --- MUX_A
    FGS --- THM_A --- SM_A
    SM_A --- DISP_A
    SM_A --- CAM_A
    SM_A --- MIC_A
```

---

## 3. Component Boundaries & Responsibilities

| Component | Language / Tech | Primary Responsibility | Explicitly NOT Responsible For |
| --- | --- | --- | --- |
| Desktop UI | React, TS, Vite, Tauri 2 | Controls, device status, quality presets, telemetry charts | Media decoding/encoding, USB I/O, driver lifecycle |
| Rust Host Service | Rust (Tokio) | Transport framing, auth/crypto, session FSMs, adaptive policy, IPC orchestration | Pixel conversion, audio DSP inside UI, driver kernel calls |
| `shared-bridge` | C++ (Win32 / DXGI) | Named shared-memory sections, lock-free SPSC ring buffers, waitable events, DXGI handle exchange | Networking, protocol parsing, UI state |
| `display-idd` | C++ (UMDF 2.x, `IddCx`) | Expose virtual monitor, report modes, receive swap-chain surfaces, share frames to user-session broker | Network/USB sockets, heavy H.264 encoding inside driver callbacks |
| `camera-source` | C++ (Media Foundation) | Register `MobileBridge Camera` via `MFCreateVirtualCamera`, serve `IMFMediaSource` samples to Frame Server | USB framing, session authorization |
| `audio-sysvad` | C++ (WDM / WaveRT) | Expose `MobileBridge Microphone` capture endpoint, drain lock-free shared-memory PCM ring buffer | Opus decoding, blocking IPC, memory allocation in real-time callback |
| Android UI | Kotlin, Jetpack Compose | Authorization dialog, active indicators, quality controls, local thermal/battery warnings | Holding camera/codec lifetimes across config changes |
| Android Core & Media | Kotlin, Coroutines, CameraX/2, `MediaCodec`, `AudioRecord` | Hardware probe, FGS lifecycle, 3 independent media pipelines, thermal throttling | Software video encoding by default, background polling |

### Why Display Encoding Runs in a User-Session Helper Instead of Inside `IddCx`

`IddCx` runs as a **UMDF 2.x driver in Session 0**. Keeping H.264 encoding (NVENC/QSV/AMF/MFT) and USB networking out of the UMDF host process provides three major advantages:
- Driver crash isolation (an encoder hiccup cannot bring down the Windows display adapter).
- Clean access to per-adapter hardware video encoders in user space.
- Zero blocking network operations or large codec allocations inside `IddCx` swap-chain callbacks.

A dedicated user-session Media Broker inside the host service opens the shared DXGI texture (or fallback staging ring only when cross-adapter/Session-0 restrictions require it) and feeds the encoder directly. Details and fallback verification are in [driver-development.md](driver-development.md).

---

## 4. End-to-End Data Flow

### 4.1 Simultaneous Tri-Stream Flow (Single USB Cable)

```mermaid
sequenceDiagram
    autonumber
    participant WIN_APP as Windows Apps<br/>(Desktop / OBS / DAW)
    participant DRV_WIN as Windows Native<br/>(IddCx / MFCam / SYSVAD)
    participant HOST as Rust Host + Mux<br/>(Priority Scheduler)
    participant USB as Single USB Cable
    participant AND_MUX as Android Mux<br/>(Priority Scheduler)
    participant AND_MEDIA as Android Pipelines<br/>(Decoder / Cam / Mic)

    Note over HOST,AND_MUX: Channel 0 — CONTROL (Highest reliability, ordered)
    HOST->>USB: AUTH_HELLO / CAP_REQ / STREAM_START(DISP,CAM,MIC)
    USB->>AND_MUX: Deliver Ch0
    AND_MUX-->>USB: CAP_REPORT / STREAM_ACK (negotiated params)
    USB-->>HOST: Deliver Ch0

    par Stream 1 — DISPLAY (Ch1, Windows → Android, Latency-bounded)
        WIN_APP->>DRV_WIN: Desktop frame in IddCx SwapChain
        DRV_WIN->>HOST: Shared DXGI → HW H.264 AU + PTS + seq
        HOST->>USB: Mux Frame (Ch1, droppable on stale P-frame)
        USB->>AND_MUX: Demux Ch1
        AND_MUX->>AND_MEDIA: MediaCodec HW Decode → SurfaceView
    and Stream 2 — CAMERA (Ch2, Android → Windows, Latency-bounded)
        AND_MEDIA->>AND_MUX: CameraX/2 → Input Surface → HW H.264 AU
        AND_MUX->>USB: Mux Frame (Ch2, droppable on stale P-frame)
        USB->>HOST: Demux Ch2
        HOST->>DRV_WIN: HW Decode → NV12/D3D11 → MF Virtual Camera
        DRV_WIN->>WIN_APP: IMFMediaSource sample
    and Stream 3 — AUDIO (Ch3, Android → Windows, Real-Time Highest Media Priority)
        AND_MEDIA->>AND_MUX: AudioRecord 48kHz mono PCM / Opus packet (10ms)
        AND_MUX->>USB: Mux Frame (Ch3, strict priority over Ch1/Ch2)
        USB->>HOST: Demux Ch3
        HOST->>DRV_WIN: Decode if Opus → Lock-free Ring Buffer → WaveRT
        DRV_WIN->>WIN_APP: WASAPI capture buffer
    end
```

### 4.2 Supported Service Combinations (Independent Bitmask)

| Bitmask (`D\|C\|M`) | Display | Camera | Microphone | Mode |
| :---: | :---: | :---: | :---: | --- |
| `000` | OFF | OFF | OFF | `CONNECTED_IDLE` (Zero media threads active) |
| `100` | ON | OFF | OFF | Display only |
| `010` | OFF | ON | OFF | Camera only |
| `001` | OFF | OFF | ON | Microphone only |
| `110` | ON | ON | OFF | Display + Camera |
| `101` | ON | OFF | ON | Display + Microphone |
| `011` | OFF | ON | ON | Camera + Microphone |
| `111` | ON | ON | ON | **All at once (Primary Acceptance Test)** |

---

## 5. Session & Per-Service State Machines

### 5.1 Global Session State Machine

```mermaid
stateDiagram-v2
    [*] --> DISCONNECTED
    DISCONNECTED --> DISCOVERED: USB device attached
    DISCOVERED --> AUTHENTICATING: Handshake / user prompt
    AUTHENTICATING --> CONNECTED_IDLE: Explicit authorization + keys verified
    AUTHENTICATING --> DISCONNECTED: Rejected / timeout / unplugged
    CONNECTED_IDLE --> ACTIVE_PARTIAL: 1 or 2 services ACTIVE
    CONNECTED_IDLE --> ACTIVE_ALL: All 3 services ACTIVE
    ACTIVE_PARTIAL --> ACTIVE_ALL: Remaining service(s) ACTIVE
    ACTIVE_ALL --> ACTIVE_PARTIAL: 1 or 2 services STOPPED/ERROR
    ACTIVE_PARTIAL --> CONNECTED_IDLE: All services STOPPED
    ACTIVE_ALL --> CONNECTED_IDLE: Disable All
    ACTIVE_PARTIAL --> RECOVERING: Transient USB glitch
    ACTIVE_ALL --> RECOVERING: Transient USB glitch
    CONNECTED_IDLE --> RECOVERING: Transient USB glitch
    RECOVERING --> CONNECTED_IDLE: Reconnected (restore prior intents)
    RECOVERING --> DISCONNECTED: Grace timeout expired
    CONNECTED_IDLE --> DISCONNECTING: User disconnect
    ACTIVE_PARTIAL --> DISCONNECTING: User disconnect
    ACTIVE_ALL --> DISCONNECTING: User disconnect
    DISCONNECTING --> DISCONNECTED: All resources released
```

### 5.2 Independent Service State Machine (Identical for Display, Camera, Microphone)

```mermaid
stateDiagram-v2
    [*] --> STOPPED
    STOPPED --> STARTING: Start command (peer ack + local init)
    STARTING --> ACTIVE: First valid buffer/surface ready
    STARTING --> ERROR: Codec/device/permission failure
    ACTIVE --> RECONFIGURING: Resolution/FPS/Camera switch
    RECONFIGURING --> ACTIVE: Rebuilt & IDR/buffer ready
    RECONFIGURING --> ERROR: Reconfig failed
    ACTIVE --> STOPPED: Stop command / thermal safety stop
    ACTIVE --> ERROR: Runtime fatal error
    ERROR --> STARTING: Manual/auto independent restart
    ERROR --> STOPPED: Clear / Disable
```

**Isolation Guarantee:** If Camera transitions `ACTIVE → RECONFIGURING` (e.g., 480p→720p switch) or `ACTIVE → ERROR`, Display and Microphone stay in `ACTIVE` without interruption. The global state simply reflects `ACTIVE_PARTIAL` if one service enters `ERROR` or `STOPPED`.

---

## 6. Key Unresolved Phase 0 Questions

1. **TECNO Spark 10 5G exact hardware:** SoC variant, RAM capacity, hardware H.264 simultaneous encode+decode limit, supported `getSupportedPerformancePoints()`, and actual USB PHY speed (USB 2.0 vs 3.x — budget 5G phones are frequently USB 2.0 High-Speed 480 Mbps).
2. **Windows 11 Build 26300 GPU & driver environment:** Exact GPU vendor/model for HW H.264 encoding (NVENC path likely given NVIDIA directory on PATH), plus WDK/SDK build target compatibility.
3. **Production USB transport selection:** Whether USB tethering (zero custom USB driver, cross-OEM behavior to test on HiOS/TECNO) or AOA v2 (no tethering UI, requires WinUSB driver & explicit host mode handling) provides better consumer UX without USB debugging.
