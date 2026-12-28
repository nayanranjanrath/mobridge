# ADR-0001: Transport-Independent USB Abstraction

- **Status:** Accepted
- **Date:** 2026-12-25

## Context
MoBridge must work over **one physical USB cable** without requiring USB debugging in the final consumer product, while enabling rapid iteration on real devices (starting with TECNO Spark 10 5G) during development.

## Decision
Isolate all transport I/O behind a `UsbTransport` trait in Rust (`crates/transport/`) and an equivalent Kotlin interface on Android.
- **Dev (Phases 0–2):** ADB-over-USB (`adb forward`/`reverse`).
- **Production Evaluation (Phase 2→6):** Benchmark **USB Tethering (NCM/RNDIS)** and **Android Open Accessory (AOA v2)** directly on the TECNO Spark 10 5G and additional OEMs before selecting the default.
- Enforce an explicit **USB-only** policy: never fall back silently to Wi-Fi.

## Consequences
- Protocol, session manager, drivers, and media pipelines remain unchanged across transport backends.
- Slightly more upfront interface design, offset by zero rework when dropping ADB for production.
