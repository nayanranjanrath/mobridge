# ADR-0004: Runtime Capability & Thermal-Driven Adaptation

- **Status:** Accepted
- **Date:** 2026-12-25

## Context
Budget and mid-range phones (e.g., TECNO Spark 10 5G) vary significantly in RAM, camera FPS ranges, hardware codec concurrency, macroblock alignment, and thermal throttling behavior. Hardcoding model presets or Celsius thresholds causes crashes or oscillation.

## Decision
1. Probe actual codecs, cameras, alignment, memory, and performance points at runtime (`MediaCodecList`, `CameraCharacteristics`, `VideoCapabilities.getSupportedPerformancePoints()`).
2. Verify **concurrent** H.264 encode + decode rather than trusting individual codec specs.
3. Drive Automatic Smart Thermal Mode from Android `PowerManager.OnThermalStatusChangedListener` using a 6-step adaptation ladder with debounce, cooldown, and slow step-up recovery, preserving microphone continuity whenever possible.

## Consequences
- Works reliably across unknown OEM hardware without maintaining fragile device databases.
- Quality degrades gracefully under sustained heat while keeping emergency safeguards active even in Manual Mode.
