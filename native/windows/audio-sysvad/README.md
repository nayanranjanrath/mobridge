# MoBridge Virtual Microphone (`MobileBridge Microphone`)

Minimal capture-only WDM WaveRT audio driver derived from Microsoft `SYSVAD` (`ROOT\MoBridgeAudio`).

## Status
- **Lock-Free IPC Contract:** Ready (`mobridge::bridge::SpscAudioRing` in `native/windows/shared-bridge/include/mobridge_ring.hpp`).
- **Build & Signing:** Pending Visual Studio 2022 C++ Build Tools, Windows 11 SDK, matching WDK, and EV + Attestation/WHQL signing for production.

## Hard Real-Time Rules
1. Replace SYSVAD simulated sine/noise capture with `SpscAudioRing::read()` (48 kHz, 16-bit PCM, mono default / stereo optional).
2. Zero `ExAllocatePool`, zero mutexes, zero blocking waits, and zero I/O inside WaveRT DPC/real-time callbacks.
3. Fade/fill silence cleanly on underrun and expose atomic underrun/overrun counters to Diagnostics.
