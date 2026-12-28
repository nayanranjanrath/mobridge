# ADR-0003: Multiplexed Protocol Chunk Interleaving & QoS

- **Status:** Accepted
- **Date:** 2026-12-25

## Context
Over a single USB stream pipe, large H.264 IDR keyframes (100–500 KiB) can cause head-of-line blocking that stalls 10 ms microphone audio packets and control messages.

## Decision
Define `MBP/1` with a fixed 16-byte header, 5 logical channels (`CONTROL`, `DISPLAY`, `CAMERA`, `AUDIO`, `TELEMETRY`), **16 KiB max video wire chunks**, bounded per-channel queues, and preemptive priority scheduling:
`CONTROL (P0) → AUDIO (P1) → CAMERA (P2) / DISPLAY (P3) → TELEMETRY (P4)`.
Video queues drop stale non-reference frames and request an IDR rather than growing latency.

## Consequences
- Audio jitter stays bounded to a single 16 KiB serialization window even under heavy video bursts.
- Slight framing overhead (< 0.1% for video chunks, 3.2% for 10 ms PCM packets), negligible against USB 2.0 bandwidth.
