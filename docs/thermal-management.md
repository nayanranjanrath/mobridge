# 7. Thermal Management Policy

Budget and mid-range smartphones running **simultaneous H.264 decode + camera capture + H.264 encode + audio capture + USB charging** will accumulate heat during long sessions. MoBridge treats thermal management as a core stability feature, **never** relying on a hardcoded Celsius threshold because OEM sensor calibration varies widely.

---

## 1. Signal Sources

1. **Primary:** Android [`PowerManager.OnThermalStatusChangedListener`](https://developer.android.com/reference/android/os/PowerManager.OnThermalStatusChangedListener) (API 29+)
   - `THERMAL_STATUS_NONE` (0)
   - `THERMAL_STATUS_LIGHT` (1)
   - `THERMAL_STATUS_MODERATE` (2)
   - `THERMAL_STATUS_SEVERE` (3)
   - `THERMAL_STATUS_CRITICAL` (4)
   - `THERMAL_STATUS_EMERGENCY` (5)
   - `THERMAL_STATUS_SHUTDOWN` (6)
2. **Supplemental (when supported):**
   - `PowerManager.getThermalHeadroom(forecastSeconds)` (API 30+; gracefully ignore `NaN`).
   - Sustained FPS vs target FPS ratio (detects silent vendor DVFS clock throttling before status jumps).
   - Dropped frame rate & encoder latency trend.
   - Battery temperature trend & charging state (informational/diagnostics only — never hardcoded universal trip point).

Every thermal status change emits a `THERMAL_STATUS` message (`Ch0`) to Windows so both UIs show the exact state and any active mitigation reason.

---

## 2. Operating Modes

### Manual Mode
- User controls Display & Camera resolution, FPS, and bitrate independently.
- **Safety floor remains active:** Emergency thermal safeguards (`SEVERE` / `CRITICAL` / `EMERGENCY` / `SHUTDOWN`) **always** engage to protect the phone and respect OS thermal limits.

### Automatic Mode (Smart Thermal Mode — Default)
Gradually reduces workloads along a deterministic **6-step adaptation ladder**, preserving **Microphone continuity** at every possible step:

| Thermal Tier | Trigger | Adaptation Action (Cumulative) | Services Affected |
| :---: | --- | --- | --- |
| **T0 (Nominal)** | `NONE` (cooled) | User's requested profiles | None |
| **T1 (Gentle)** | `LIGHT` sustained ≥ 15 s or sustained FPS drop > 10% | Disable optional preview/DSP/audio NR; cap dim screen brightness hint | Minimal UI/DSP |
| **T2 (Bitrate Trim)** | `MODERATE` | Reduce Camera bitrate by ~30%; reduce Display bitrate by ~20% | Bitrate only (seamless, no reset) |
| **T3 (Camera FPS)** | `MODERATE` sustained ≥ 30 s or `SEVERE` entry | Step Camera FPS down one tier (`60→30→24→15`) | Camera |
| **T4 (Camera Res)** | `SEVERE` sustained ≥ 20 s | Step Camera resolution down one tier (`1080p→720p→480p→360p`) | Camera (brief reconfig) |
| **T5 (Display Trim)** | `SEVERE` sustained ≥ 45 s or `CRITICAL` entry | Step Display FPS down (`60→30→15`), then Display resolution (`1080p→720p`) | Display |
| **T6 (Safety Stop)** | `CRITICAL` sustained / `EMERGENCY` / `SHUTDOWN` | Stop Camera encoder first, then Display decoder if required; keep **Mic** if OS permits; alert user prominently | Video stopped; emergency alert |

> **Never stop all three services** just because one video pipeline struggles, and **never attempt to override or defeat Android OS thermal limits**.

---

## 3. Hysteresis, Cooldown, and Recovery

To prevent jarring quality oscillation ("ping-ponging"):

- **Step-Down Debounce:**
  - `NONE → LIGHT` / `MODERATE`: wait **15 s** before stepping down (unless DVFS drop is severe).
  - `SEVERE` / `CRITICAL` / `EMERGENCY`: act **immediately** (0–2 s) for safety.
- **Step-Down Cooldown:** At least **20 s** between consecutive non-emergency reductions.
- **Step-Up (Recovery) Policy:**
  - Require thermal status to remain strictly better than the tier trigger for **60 s continuous** before recovering **one single tier** (e.g., `T4 → T3`, never jumping straight `T4 → T0`).
  - Wait **45 s** between consecutive upward steps.
- **User Visibility:** Show a non-blocking banner/notification on both Android and Windows whenever Automatic Mode changes quality (e.g., *"Camera lowered 720p30 → 480p30 due to phone thermal status: MODERATE"*), with a quick info view.
