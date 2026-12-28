# ADR-0002: Native Windows Virtual Device APIs

- **Status:** Accepted
- **Date:** 2026-12-25

## Context
MoBridge must expose three real Windows devices — extended display, webcam, and microphone — without mandatory third-party virtual-device software (e.g., VB-Cable) and while minimizing kernel-mode exposure.

## Decision
1. **Virtual Display:** `IddCx` UMDF 2.x indirect display driver (user-mode, Session 0). Encoding runs in a user-session helper process, not inside driver callbacks.
2. **Virtual Camera:** Windows 11 Media Foundation virtual camera (`MFCreateVirtualCamera` + `IMFMediaSourceEx` COM DLL loaded by Frame Server; user-mode, no kernel driver).
3. **Virtual Microphone:** Minimal capture-only fork of Microsoft `SYSVAD` WDM WaveRT driver (narrow kernel-mode footprint required because Windows has no built-in user-mode-only virtual capture endpoint API equivalent).

## Consequences
- Clean separation of concerns and zero third-party runtime dependencies.
- Requires EV Code Signing + Microsoft Attestation/WHQL signing for production distribution of `IddCx` and `SYSVAD`.
