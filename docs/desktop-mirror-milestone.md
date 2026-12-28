# Intermediate Display Milestone: Actual Windows Desktop Capture (Mirroring Prototype)

> **Important Distinction:** This milestone is an **intermediate live-video proof** showing real Windows desktop frames on the phone over USB. It is **NOT** the final extended-monitor feature — the final secondary extended Windows monitor **must** use the **`IddCx` UMDF 2.x indirect display driver** (`native/windows/display-idd`, Phase 5).

## Objective
```text
Actual Windows Desktop (D3D11 Texture)
  → D3D11 Video Processor (BGRA → NV12 + Scale to Negotiated Size, GPU-only)
  → Hardware H.264 Encoder (NVENC / QSV / AMF / HW MFT, Low-Latency, 0 B-frames)
  → MBP/1 Ch1 (16 KiB chunks, USB-Only)
  → Android HW H.264 Decoder (MediaCodec)
  → Fullscreen SurfaceView (exact aspect ratio, zero crop)
```
While **Camera** (`Ch2`) and **Microphone** (`Ch3`) continue running simultaneously over the same USB cable.

## Capture API Comparison (Windows 11)

| Criterion | DXGI Desktop Duplication (`IDXGIOutputDuplication`) | Windows Graphics Capture (`WGC`) |
| --- | --- | --- |
| **OS Support** | Windows 8+ | Windows 10 1903+ / Windows 11 |
| **GPU Texture Output** | Direct `ID3D11Texture2D` (BGRA8) | Direct `ID3D11Texture2D` (BGRA8 via `IDirect3DDxgiInterfaceAccess`) |
| **Dirty/Move Rects** | Native `GetFrameDirtyRects` / `GetFrameMoveRects` (great for idle skip!) | Frame-arrival driven |
| **Cursor Support** | Separate HW pointer shape + position (`DXGI_OUTDUPL_POINTER_SHAPE_INFO`) | Optional `IsCursorCaptureEnabled` (composited directly!) |
| **Capture Border Indicator** | None | Yellow border (removable via `IsBorderRequired = false` on Win11 with consent) |
| **Hybrid GPU / Laptop Quirks** | Must match adapter owning target desktop output; `E_ACCESSLOST` on UAC/lock/mode switch (easy recreate) | Handles hybrid GPU & individual window/monitor selection smoothly |
| **Recommended Choice** | **Primary for mirroring prototype** (lowest overhead, native dirty rects, zero extra WinRT boilerplate) | Fallback if hybrid-GPU adapter mismatch hits `E_ACCESSLOST` |

## Minimal Intermediate Build Plan
1. `tools/win-desktop-mirror/` (C++20, MSVC + Windows SDK `10.0.26100.0` — **no WDK required**):
   - Capture primary monitor via `IDXGIOutputDuplication::AcquireNextFrame` (BGRA `ID3D11Texture2D`).
   - Scale + convert BGRA → NV12 on GPU via `ID3D11VideoProcessor` (zero CPU pixel readback!).
   - Encode to low-latency H.264 Annex-B (`0` B-frames, GOP=30, repeat SPS/PPS before IDR) using Windows MF H.264 encoder (prefer HW MFT if present, fallback clearly logged).
   - Pipe raw Annex-B access units over local named pipe/stdout to `host/poc-runner` (`Ch1 DISPLAY`), keeping `Ch2 CAMERA` and `Ch3 AUDIO` simultaneous!
2. Android **Fullscreen Landscape Mode**:
   - Auto-offer landscape fullscreen display when user taps `Fullscreen Display` (immersive system bars hidden so the Windows desktop uses the full phone panel cleanly while preserving aspect ratio).
3. Exit Gate:
   - Live Windows desktop visibly rendered on the phone (moving mouse cursor, open window text readable, zero crop/distortion) **simultaneously** with Camera + Microphone over one USB cable.
   - Only **after** the final **`IddCx` extended monitor** is built & verified in Windows **Extend Mode** do we mark the Display feature complete.
