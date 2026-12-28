# 4. Windows Driver Feasibility Report

MoBridge exposes **three real Windows devices** using Microsoft-documented APIs with zero third-party virtual-device dependencies:

1. **Display:** `IddCx` UMDF 2.x Indirect Display Driver (`native/windows/display-idd`)
2. **Camera:** Media Foundation Virtual Camera (`native/windows/camera-source`)
3. **Microphone:** `SYSVAD`-derived WDM WaveRT Virtual Audio Driver (`native/windows/audio-sysvad`)

---

## 1. Feasibility Overview

| Device | Windows Architecture | Mode | Kernel Driver Required? | Primary Risk | Overall Feasibility |
| --- | --- | --- | :---: | --- | :---: |
| **Virtual Display** (`MobileBridge Display`) | `IddCx` 1.4+ / UMDF 2.x | **User-Mode Driver** (Session 0) | No | Session 0 ↔ User-session GPU texture sharing & adapter selection | **High** (Microsoft reference sample exists) |
| **Virtual Camera** (`MobileBridge Camera`) | `MFCreateVirtualCamera` + `IMFMediaSource` (COM DLL) | **User-Mode COM** (Frame Server) | No | COM registration, Frame Server lifecycle, multi-consumer negotiation | **High** (Windows 11 native API) |
| **Virtual Microphone** (`MobileBridge Microphone`) | `SYSVAD` WDM Audio (WaveRT / PortCls) | **Kernel-Mode Driver** | **Yes** (narrow, isolated) | Kernel signing (EV + HLK/Attestation), real-time buffer underrun safety | **Medium-High** (Proven sample, requires careful real-time ring buffer) |

> **Why One Kernel Driver Is Unavoidable:** Windows does not provide a production user-mode-only virtual audio capture device API equivalent to `MFCreateVirtualCamera` or `IddCx` for exposing a standard system-wide microphone endpoint to WASAPI/Zoom/OBS without third-party software. Keeping the kernel footprint strictly limited to a tiny, isolated WaveRT audio miniport satisfies the rule to avoid *unnecessary* kernel drivers.

---

## 2. Virtual Display — `IddCx` UMDF 2.x

- **Official references:** [Indirect Display Driver Model Overview](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview), [Windows-driver-samples/video/IndirectDisplay](https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay).
- **Target OS:** Windows 11 (`10.0.26300.0` dev host). Verify exact `IddCx` version supported by the installed WDK once VS Build Tools + WDK are installed.

### Core Design
1. **Monitor Lifecycle:** Register adapter via `IddCxAdapterInitAsync`; expose virtual monitor handle via `IddCxMonitorCreate` / `IddCxMonitorArrival` when the user enables Display, and remove cleanly via `IddCxMonitorDeparture` when stopped/disconnected.
2. **Mode Reporting:** Implement `EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION` and `EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES` to advertise valid resolutions/refresh rates independent of the laptop's primary display:
   - `1280×720` @ 30 Hz / 60 Hz
   - `1920×1080` @ 30 Hz / 60 Hz
   - Custom negotiated modes matching phone decoder capabilities.
3. **Frame Acquisition (Swap Chain):**
   - `EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN` creates the swap-chain processing thread.
   - Loop calls `IddCxSwapChainReleaseAndAcquireBuffer`, retrieves the `ID3D11Texture2D`, and signals our user-session Media Broker **without** performing network I/O or H.264 encoding inside the driver callback.
4. **Session 0 ↔ User-Session Frame Sharing Strategy (To Benchmark in Phase 5):**
   - **Preferred (Zero-Copy GPU):** Copy/blit the acquired `ID3D11Texture2D` into a small pool (triple-buffered) of `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` textures on the same hardware DXGI adapter (`IDXGIFactory::EnumAdapters1` matching the physical GPU). Pass NT handles to the user-session encoder process over a restricted named pipe / DeviceIoControl (`DuplicateHandle` across Session 0 boundary with proper ACLs targeting the interactive user SID).
   - **Fallback (if cross-adapter or GPU-share restriction occurs):** Bounded shared-memory double/triple buffer in `shared-bridge` using a staging texture (`D3D11_USAGE_STAGING`) — explicitly logged in Diagnostics because it adds CPU readback overhead.
5. **Hardware Encoding in User-Session Media Broker:**
   - Probe NVENC (`NVIDIA`), Intel Quick Sync (`QSV`), AMD AMF, or Windows Media Foundation H.264 HW MFT.
   - Enforce low-latency config: CBR/VBR-capped, zero B-frames, infinite GOP with on-demand `KEYFRAME_REQUEST` IDR, `repeat-headers` (SPS/PPS before IDR).
   - Output H.264 Annex-B chunks directly to the Rust host's `DISPLAY` channel.

### Key Risks & Mitigations
- **Cursor Handling:** Hardware cursor shape updates (`IddCxMonitorQueryHardwareCursor`) or software-composited cursor — start with desktop-composited cursor if needed, then enable HW cursor metadata for snappier responsiveness.
- **Idle Screen Changes:** `IddCx` only delivers frames on dirty desktop updates; implement a low-overhead keep-refresh timer (or skip sending identical frames) so static desktops consume near-zero USB bandwidth and battery!
- **Session 0 Security:** Validate client process ACLs and restrict device interface access to the signed/local MoBridge host process.

---

## 3. Virtual Camera — Media Foundation Virtual Camera

- **Official references:** [`MFCreateVirtualCamera`](https://learn.microsoft.com/en-us/windows/win32/api/mfvirtualcamera/nf-mfvirtualcamera-mfcreatevirtualcamera), [MF Virtual Camera API](https://learn.microsoft.com/en-us/windows/win32/api/mfvirtualcamera/).
- **OS Requirement:** Windows 11 (Build 22000+) — natively supported on this `10.0.26300.0` host.

### Core Design
1. **Registration:** Host calls `MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session /* or System */, MFVirtualCameraAccess_CurrentUser, L"MobileBridge Camera", CLSID_MoBridgeCamSource, ...)` when Camera is enabled (or persistent install registered via signed DLL).
   - Using `MFVirtualCameraLifetime_Session` ensures **zero phantom cameras** when the app exits, OR `System` lifetime tied to clean uninstall if apps like OBS require persistent device IDs between sessions. Evaluate both in Phase 3; default to clean enable/disable lifecycle without leaving stale entries.
2. **COM Media Source (`IMFMediaSourceEx` + `IMFMediaStream2`):**
   - Exposes `IMFMediaType` list derived from the phone's actual negotiated capabilities (`NV12` primary format for Frame Server efficiency; sizes matching 360p/480p/720p/1080p and FPS 15/24/30/60).
   - Implements `IMFAttributes` with required Frame Server attributes (`MF_DEVICESTREAM_STREAM_CATEGORY = PINNAME_VIDEO_CAPTURE`, `MF_DEVICESTREAM_STREAM_ID`, etc.).
3. **IPC from Host Service to COM Source (Loaded inside `FrameServer.exe`):**
   - `FrameServer.exe` runs in a service account (`NT AUTHORITY\LocalService`), so shared-memory section names (`Global\` vs `Local\`), ACLs (SDDL granting read to `LocalService` and write to MoBridge Host), and waitable events must be designed explicitly in `native/windows/shared-bridge`.
   - Rust host decodes incoming H.264 `CAMERA` frames via hardware MFT/D3D11 (or passes decoded `NV12` frames) into a **triple-buffered shared-memory frame ring** with sequence number, dimensions, rotation, and timestamp (`100 ns` HNS units).
   - `IMFMediaStream` reads the latest complete frame lock-free without ever blocking on USB I/O.
4. **Multi-Consumer Support:** Windows Camera Frame Server natively multiplexes a single `IMFMediaSource` across multiple apps (e.g., OBS + Discord + Windows Camera simultaneously).
5. **Reconfiguration:** When camera resolution changes (e.g., 480p→720p), keep the stream alive and either renegotiate media type or cleanly scale into the active consumer's negotiated format via D3D11 Video Processor so OBS/Zoom never crash or freeze.

### Key Risks & Mitigations
- **Frame Server Isolation / Security Descriptor:** `FrameServer.exe` cannot open un-ACL'd objects created by a normal user process. Mitigate with an explicit minimal SDDL descriptor in `shared-bridge` and test under non-admin user accounts.
- **Timestamp Monotonicity:** Convert Android `pts_us` to `LONGLONG` 100-ns ticks anchored to `MFGetSystemTime()` with smooth drift correction so OBS/Zoom do not drop frames or desync A/V.

---

## 4. Virtual Microphone — `SYSVAD`-Based WDM WaveRT Driver

- **Official references:** [Windows-driver-samples/audio/sysvad](https://github.com/microsoft/Windows-driver-samples/tree/main/audio/sysvad), [SYSVAD Overview](https://learn.microsoft.com/en-us/samples/microsoft/windows-driver-samples/sysvad-virtual-audio-device-driver-sample/).

### Core Design
1. **Minimal Fork of SYSVAD:** Strip all unnecessary sample endpoints (speaker, HDMI, Bluetooth, tablet, keyword detector, simulated sine-wave generator) and retain **only one WaveRT capture endpoint**: **`MobileBridge Microphone`**.
2. **Supported Formats:**
   - Primary: `48 kHz`, `16-bit PCM`, **Mono** (matches Android target).
   - Secondary: `48 kHz`, `16-bit PCM`, **Stereo** (dual-mono or true stereo when phone supports it).
3. **Real Audio Injection (Replacing Simulated Data):**
   - Implement a custom kernel control interface (`IOCTL_MOBRIDGE_AUDIO_SUBMIT` or mapped kernel-safe double-buffered MDL ring buffer allocated by the driver and mapped into the single authorized host service process).
   - **Recommended:** **Lock-free SPSC ring buffer** backed by a driver-allocated non-paged pool section mapped cleanly (read-only/read-write with strict ownership checks) or batched `IOCTL` writes every 10 ms into a pre-allocated non-paged circular buffer.
   - **Real-Time DPC/WaveRT Callback Rules:**
     - Zero `ExAllocatePool` allocations.
     - Zero blocking waits, mutexes, or I/O calls.
     - Read available samples via atomic head/tail indices.
     - On **underrun**, output smooth fade-to-zero silence and increment an atomic underrun counter (never loop stale audio, which causes buzz/glitches).
     - On **overrun**, drop oldest samples gently with a short crossfade and increment an overrun counter.
4. **Clock Drift Handling:** The phone's audio ADC oscillator and Windows' system clock will drift by ~10–100 ppm. The user-session audio bridge maintains a target fill depth (e.g., 20–30 ms) and performs ultra-lightweight linear sample-rate drift adjustment (or occasional single-sample slip/insert at zero-crossings) only when fill depth drifts outside `[10 ms, 50 ms]`.

### Key Risks & Mitigations
- **Driver Signing:** Kernel-mode WDM driver requires EV Code Signing + Microsoft Hardware Dev Center attestation/WHQL signing for production end users. Development uses an isolated test-signing VM/machine only (see [installation.md](installation.md)).
- **Suspend/Resume & Device Removal:** Cleanly drain/zero ring buffers and unmap user buffers on `IRP_MN_CLOSE` / `IRP_MN_REMOVE_DEVICE` to guarantee zero BSODs.

---

## 5. Toolchain Prerequisites Not Yet Installed

To begin building Phases 3–5, install:
1. Visual Studio 2022 Build Tools (Desktop development with C++ workload, MSVC v143, CMake tools).
2. Windows 11 SDK (matching host `10.0.26100+` or latest compatible with `26300`).
3. Windows Driver Kit (WDK) for Windows 11 (matching the exact Windows SDK version) + VS WDK extension.
