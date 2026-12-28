# MoBridge Virtual Camera Source (`MobileBridge Camera`)

Implements the Windows 11 Media Foundation virtual camera integration using `MFCreateVirtualCamera` and a user-mode COM `IMFMediaSourceEx` / `IMFMediaStream2` source loaded by `FrameServer.exe`.

## Status
- **Architecture & IPC contract:** Ready (`native/windows/shared-bridge/include/mobridge_ring.hpp`).
- **Build & Runtime Test:** Pending installation of Visual Studio 2022 C++ Build Tools + Windows 11 SDK.

## Key Implementation Files (Phase 3)
1. `CameraSource.h/.cpp` — COM `IMFMediaSourceEx` + `IMFMediaStream2` reading `VideoFrameSlotHeader` + NV12 triple buffer with SDDL ACL `kCameraSharedMemSddl`.
2. `VirtualCameraHost.cpp` — calls `MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, ..., L"MobileBridge Camera", CLSID_MoBridgeCamSource, ...)`.
3. Verify in Windows Camera, OBS Studio, Discord, and Zoom after Phase 2 concurrent media gate passes.
