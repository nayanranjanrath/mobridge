# MoBridge Virtual Microphone (`MobileBridge Microphone`) — Phase 4

Capture-only WDM WaveRT virtual audio endpoint derived from Microsoft `SYSVAD` (`ROOT\MoBridgeAudio`).

## Current Status
- **User-mode shared-memory ring bridge (`native/windows/audio-bridge/mobridge_audio_host.exe`):** Built & verified! Maps `C:\ProgramData\MoBridge\audio_ring.bin` (128 KiB lock-free `SpscAudioRing`, least-privilege SDDL `SY`/`BA`/current user SID + read-only `LS`, symlink refusal).
- **Live phone mic audio verification (`--monitor`):** Plays real 48 kHz / 44.1 kHz / 16 kHz phone PCM through WASAPI shared mode before driver installation.
- **Kernel WaveRT reader header (`mobridge_wavert_bridge.h`):** Ready (`DISPATCH_LEVEL` safe, zero heap allocs, zero locks, zero-fill silence on underrun).
- **SYSVAD `.sys` compilation & installation:** **Blocked pending WDK installation** (`wdm.h` not installed yet — intentionally deferred to keep your everyday Windows PC unmodified until you approve a WDK/test-signing environment).

## Exact SYSVAD Integration Steps (once WDK is installed)
1. Clone Microsoft's `Windows-driver-samples/audio/sysvad` (check MIT/MS-PL license terms) into a separate build folder.
2. Keep only one capture endpoint renamed to `"MobileBridge Microphone"` (48 kHz, 16-bit PCM, mono default / stereo optional).
3. Include `mobridge_wavert_bridge.h` and map `MOBRIDGE_AUDIO_RING_PATH_NT` via `ZwOpenFile` + `ZwCreateSection` + `MmMapViewInSystemSpace` during `PASSIVE_LEVEL` device start (never inside DPC/callback!).
4. Replace SYSVAD's simulated sine/noise capture buffer copy inside the WaveRT capture stream update routine with:
   ```c
   MoBridgeAudioReadPcm(g_Ring, pBuffer, cbRequested);
   ```
5. Release the mapped view and section handle cleanly on `PASSIVE_LEVEL` device stop/remove.
6. Test first in a **Windows VM or dedicated test-signing dev machine** (do not permanently disable Secure Boot on an everyday laptop). For public distribution, sign with EV + Microsoft Hardware Dev Center attestation/WHQL signing.

## Hard Real-Time Rules
1. Zero `ExAllocatePool`, zero mutexes, zero blocking waits, and zero I/O inside WaveRT DPC callbacks.
2. Always zero-fill silence on underrun and increment atomic `Underruns`.
3. Never require third-party virtual audio cables as a permanent dependency.
