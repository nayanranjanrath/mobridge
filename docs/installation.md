# 9. Driver Installation, Signing, Update & Removal Plan

MoBridge distributes three Windows device integrations without relying on any third-party virtual-device software (no VB-Cable, no OBS Virtual Cam plugin, no third-party display drivers).

---

## 1. Driver Signing Strategy

Reference: [Microsoft Driver Signing Documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/develop/signing-a-driver).

| Environment | Signing Method | Secure Boot / DSE Policy |
| --- | --- | --- |
| **Development (Local VM / Dedicated Test PC)** | Self-signed test certificate + `bcdedit /set testsigning on` **only** on isolated dev test target | **Never** instruct end users to disable Secure Boot or DSE permanently |
| **Internal Beta / CI** | EV Code Signing cert + Microsoft Hardware Dev Center **Attestation Signing** (Windows 10/11 compatible) | Standard Secure Boot ON |
| **Public Production Release** | EV Code Signing cert + **WHQL / HLK Certification** via Microsoft Hardware Dev Center (recommended for seamless Windows Update & zero SmartScreen friction) | Standard Secure Boot ON |

Component signing breakdown:
- **`display-idd` (`IddCx` UMDF 2.x):** Signed driver package (`.inf`, `.cat`, `.dll`). Attestation/WHQL signed for production.
- **`audio-sysvad` (WDM WaveRT kernel driver):** Signed driver package (`.inf`, `.cat`, `.sys`). **Mandatory** Microsoft kernel-mode signing (Attestation or WHQL) for Windows 11 Secure Boot machines.
- **`camera-source` (MF Virtual Camera COM DLL):** Authenticode-signed user-mode DLL (registered with `MFCreateVirtualCamera`; no kernel signing required).
- **Optional AOA v2 USB Driver (`WinUSB`):** Microsoft OS 2.0 descriptors or signed WinUSB `.inf` package targeting only the MoBridge AOA VID/PID.

---

## 2. Clean Installation & Registration Flow

Installer (WiX Toolset MSI / signed installer) executes elevated **only once** during install/update/uninstall — normal daily use runs **without administrator privileges**.

1. **Pre-Flight Check:**
   - Verify Windows version (Windows 11 Build 22000+ for `MFCreateVirtualCamera`).
   - Verify architecture (`x64` / `ARM64` planned later).
   - Check for existing older MoBridge driver versions or stuck services.
2. **Driver Package Staging & Install (`pnputil` / SetupAPI):**
   - Install `display-idd` INF (`pnputil /add-driver ... /install`) using deterministic hardware ID (`ROOT\MoBridgeDisplay`).
   - Install `audio-sysvad` INF (`pnputil /add-driver ... /install`) using deterministic hardware ID (`ROOT\MoBridgeAudio`).
   - Verify single devnode per component (prevent duplicate/phantom devices!).
3. **Virtual Camera Registration:**
   - Register Authenticode-signed `camera-source.dll` CLSID + Frame Server attributes cleanly.
4. **Health Check:**
   - Confirm each installed device reports status `Started` (`CM_PROB_NONE`), record exact driver versions in registry/manifest.
   - If any step fails: **atomic rollback** removes newly added devnodes and driver packages cleanly and logs exact Win32/SetupAPI error code.

---

## 3. Updates & Clean Uninstallation

- **Upgrade Flow:**
  1. Signal MoBridge host to stop all active streams and close driver handles gracefully.
  2. Stop host service cleanly.
  3. Upgrade driver packages via versioned INFs (`DriverVer` monotonically incremented) and verify zero reboot requirement where PnP permits; prompt restart clearly only if a file is locked by the OS.
- **Uninstall Flow:**
  1. Stop host & disconnect active devices.
  2. Unregister `MobileBridge Camera` (`IMFVirtualCamera::Remove` + COM unregister).
  3. Remove `ROOT\MoBridgeDisplay` and `ROOT\MoBridgeAudio` devnodes explicitly.
  4. Delete driver packages from driver store (`pnputil /delete-driver <oemXX.inf> /uninstall /force`).
  5. Verify **zero phantom devices** remain in Device Manager, Display Settings, Camera apps, or Sound Settings.
  6. Preserve or optionally remove user pairing keys upon explicit prompt.
