# MoBridge Indirect Display Driver (`MobileBridge Display`)

UMDF 2.x indirect display driver built on Microsoft `IddCx` (`ROOT\MoBridgeDisplay`).

## Status
- **Design & Session-0 Boundary Spec:** Ready ([docs/driver-development.md](../../../docs/driver-development.md)).
- **Build & Hardware Test:** Pending Visual Studio 2022 C++ Build Tools, Windows 11 SDK, matching WDK, and isolated test-signing target.

## Hard Architectural Rules
1. Never perform H.264 encoding or USB/network I/O inside `IddCx` swap-chain callbacks.
2. Share acquired `ID3D11Texture2D` surfaces with the user-session Media Broker via `D3D11_RESOURCE_MISC_SHARED_NTHANDLE` (log explicitly if staging fallback is used).
3. Support clean `IddCxMonitorArrival` / `IddCxMonitorDeparture` and independent resolutions/refresh rates (`720p30`, `1080p30`, `1080p60`).
