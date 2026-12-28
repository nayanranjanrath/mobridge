# ADR-0005: Zero-Copy Media Pipelines & Tauri Desktop Shell

- **Status:** Accepted
- **Date:** 2026-12-25

## Context
Sending raw frames through JavaScript, Electron, CPU pixel-conversion loops, or Android `ImageAnalysis` burns CPU, memory bandwidth, and battery on both devices, destroying simultaneous streaming stability.

## Decision
1. Use **Tauri 2 + React** for UI control/telemetry only — zero media payloads cross JS IPC.
2. Keep **Android Display** on `MediaCodec → SurfaceView` and **Android Camera** on `CameraX/2 → MediaCodec Input Surface`.
3. Keep **Windows Display** on `IddCx → DXGI Shared NT Handle → HW Encoder` (with explicitly logged staging fallback if needed).
4. Keep **Windows Audio** on a lock-free SPSC shared-memory ring buffer between host and WaveRT driver.

## Consequences
- Dramatically lower CPU usage, RAM footprint, heat, and latency.
- Higher initial engineering discipline (SDDL ACLs, DXGI shared handles, macroblock alignment), documented in `docs/driver-development.md` and `docs/media-pipeline.md`.
