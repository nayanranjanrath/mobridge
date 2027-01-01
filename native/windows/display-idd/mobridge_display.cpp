/*++
 * MoBridge Extended Virtual Display — Minimal UMDF 2.x `IddCx 1.6` Indirect Display Driver
 *
 * Build & Validation Status (Safe-Driver-Development Policy):
 *   - Built & validated (infverif /v /u + Inf2Cat) directly on the dev laptop.
 *   - NEVER installed on the primary laptop while unsigned / test-signed.
 *   - Requires Microsoft WHQL/Attestation signing (production) or dedicated isolated
 *     test hardware for live Windows Extend-mode testing.
 *
 * Architecture:
 *   - Registers virtual display adapter via IddCxAdapterInitAsync.
 *   - Creates & arrives a virtual monitor exposing independent Extend-mode resolutions:
 *       1280x720 @ 30/60 Hz, 1920x1080 @ 30/60 Hz.
 *   - Acquires swap-chain GPU frames via IddCxSwapChainReleaseAndAcquireBuffer on a
 *     dedicated worker thread (zero encoding or network I/O inside driver callbacks).
 --*/

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wdf.h>
#include <iddcx.h>
#include <d3d11_2.h>
#include <dxgi1_3.h>
#include <sddl.h>
#include <wrl/client.h>

#include "mobridge_display_shared.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

using Microsoft::WRL::ComPtr;
using namespace mobridge::display;

// Unique virtual connector/monitor container ID:
// {5C1A8D34-9E2B-4F71-B0D2-7E4A3C8F1960}
static const GUID kMonitorContainerId = {
    0x5c1a8d34, 0x9e2b, 0x4f71, { 0xb0, 0xd2, 0x7e, 0x4a, 0x3c, 0x8f, 0x19, 0x60 }
};

struct DisplayModeSpec {
    UINT32 Width;
    UINT32 Height;
    UINT32 VSyncHz;
};

static const DisplayModeSpec kSupportedModes[] = {
    { 1920, 1080, 60 },
    { 1920, 1080, 30 },
    { 1280,  720, 60 },
    { 1280,  720, 30 },
};

// Minimal valid 128-byte EDID describing "MoBridge Disp" (1920x1080 preferred).
static const BYTE kSampleEdid[128] = {
    0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00,0x34,0x82,0x01,0x00,0x01,0x00,0x00,0x00,
    0x01,0x22,0x01,0x04,0xB5,0x22,0x13,0x78,0x02,0xEE,0x95,0xA3,0x54,0x4C,0x99,0x26,
    0x0F,0x50,0x54,0x00,0x00,0x00,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x02,0x3A,0x80,0x18,0x71,0x38,0x2D,0x40,0x58,0x2C,
    0x45,0x00,0x56,0xBE,0x10,0x00,0x00,0x1E,0x00,0x00,0x00,0xFD,0x00,0x1E,0x3C,0x1E,
    0x5A,0x1E,0x00,0x0A,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xFC,0x00,0x4D,
    0x6F,0x42,0x72,0x69,0x64,0x67,0x65,0x20,0x44,0x69,0x73,0x70,0x00,0x00,0x00,0x10,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
};

struct SharedTextureProducer {
    HANDLE                  hMap = nullptr;
    DisplayBrokerControl*   ctrl = nullptr;
    HANDLE                  hEvent = nullptr;
    HANDLE                  hSharedTex = nullptr;
    ComPtr<ID3D11Texture2D> sharedTex;
    ComPtr<IDXGIKeyedMutex> keyedMutex;
    UINT32                  width = 0;
    UINT32                  height = 0;
    DXGI_FORMAT             format = DXGI_FORMAT_UNKNOWN;
    UINT32                  generation = 0;
    bool                    ownsKeyZero = true;

    void ReleaseTextureOnly() {
        if (hSharedTex) { CloseHandle(hSharedTex); hSharedTex = nullptr; }
        keyedMutex.Reset();
        sharedTex.Reset();
        width = 0;
        height = 0;
        format = DXGI_FORMAT_UNKNOWN;
    }

    void Close() {
        if (ctrl) {
            ctrl->active.store(0, std::memory_order_release);
        }
        ReleaseTextureOnly();
        if (ctrl) { UnmapViewOfFile(ctrl); ctrl = nullptr; }
        if (hMap) { CloseHandle(hMap); hMap = nullptr; }
        if (hEvent) { CloseHandle(hEvent); hEvent = nullptr; }
    }

    bool InitControl() {
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, FALSE };
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(kBrokerSddl, SDDL_REVISION_1, &sd, nullptr)) {
            sa.lpSecurityDescriptor = sd;
        }
        if (!hMap) {
            hMap = CreateFileMappingW(
                INVALID_HANDLE_VALUE, sd ? &sa : nullptr, PAGE_READWRITE,
                0, sizeof(DisplayBrokerControl), kBrokerMapName);
            if (hMap) {
                ctrl = static_cast<DisplayBrokerControl*>(
                    MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DisplayBrokerControl)));
            }
        }
        if (!hEvent) {
            hEvent = CreateEventW(sd ? &sa : nullptr, FALSE, FALSE, kBrokerEventName);
        }
        if (sd) LocalFree(sd);
        if (!ctrl) return false;
        ctrl->magic = kBrokerMagic;
        ctrl->version = kBrokerVersion;
        wcscpy_s(ctrl->texture_name, kBrokerTexName);
        return true;
    }

    bool EnsureTexture(ID3D11Device* d3d, ID3D11Texture2D* src) {
        if (!d3d || !src || !ctrl) return false;
        D3D11_TEXTURE2D_DESC sdDesc{};
        src->GetDesc(&sdDesc);
        if (sharedTex && width == sdDesc.Width && height == sdDesc.Height && format == sdDesc.Format) {
            return true;
        }

        ReleaseTextureOnly();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = sdDesc.Width;
        td.Height = sdDesc.Height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = sdDesc.Format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &sharedTex))) return false;
        if (FAILED(sharedTex.As(&keyedMutex))) { ReleaseTextureOnly(); return false; }

        ComPtr<IDXGIResource1> dxgiRes;
        if (FAILED(sharedTex.As(&dxgiRes))) { ReleaseTextureOnly(); return false; }

        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, FALSE };
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(kBrokerSddl, SDDL_REVISION_1, &sd, nullptr)) {
            sa.lpSecurityDescriptor = sd;
        }
        HRESULT hr = dxgiRes->CreateSharedHandle(
            sd ? &sa : nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
            kBrokerTexName, &hSharedTex);
        if (sd) LocalFree(sd);
        if (FAILED(hr)) { ReleaseTextureOnly(); return false; }

        width = sdDesc.Width;
        height = sdDesc.Height;
        format = sdDesc.Format;
        generation++;

        // Publish adapter LUID so consumer opens the texture on the exact matching GPU.
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC adDesc{};
        if (SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
            SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&adDesc))) {
            ctrl->adapter_luid_low.store(adDesc.AdapterLuid.LowPart, std::memory_order_relaxed);
            ctrl->adapter_luid_high.store(adDesc.AdapterLuid.HighPart, std::memory_order_relaxed);
        }

        ctrl->width.store(width, std::memory_order_relaxed);
        ctrl->height.store(height, std::memory_order_relaxed);
        ctrl->dxgi_format.store(static_cast<uint32_t>(format), std::memory_order_relaxed);
        ctrl->generation.store(generation, std::memory_order_release);
        ctrl->active.store(1, std::memory_order_release);
        ownsKeyZero = true;
        return true;
    }

    void PublishSurface(ID3D11Device* d3d, ID3D11DeviceContext* ctx, IDXGIResource* srcRes) {
        if (!d3d || !ctx || !srcRes || !ctrl) return;
        ComPtr<ID3D11Texture2D> srcTex;
        if (FAILED(srcRes->QueryInterface(IID_PPV_ARGS(&srcTex)))) return;
        if (!EnsureTexture(d3d, srcTex.Get()) || !keyedMutex) return;

        LARGE_INTEGER t0{}, t1{}, freq{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        // Non-blocking 2 ms timeout: NEVER stall Windows DWM if the encoder lags.
        const HRESULT acqHr = keyedMutex->AcquireSync(kKeyProducer, 2);
        if (acqHr == WAIT_TIMEOUT || acqHr == WAIT_ABANDONED || FAILED(acqHr)) {
            ctrl->frames_dropped_busy.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        ctx->CopyResource(sharedTex.Get(), srcTex.Get());
        ctx->Flush();

        QueryPerformanceCounter(&t1);
        const uint64_t copyUs = freq.QuadPart > 0
            ? static_cast<uint64_t>(((t1.QuadPart - t0.QuadPart) * 1000000ULL) / freq.QuadPart)
            : 0;
        ctrl->last_copy_us.store(copyUs, std::memory_order_relaxed);
        ctrl->pts_hns.store(static_cast<uint64_t>(t1.QuadPart), std::memory_order_relaxed);
        ctrl->frame_sequence.fetch_add(1, std::memory_order_release);
        ctrl->frames_published.fetch_add(1, std::memory_order_relaxed);

        keyedMutex->ReleaseSync(kKeyConsumer);
        if (hEvent) SetEvent(hEvent);
    }
};

struct SwapChainState {
    IDDCX_SWAPCHAIN       hSwapChain = nullptr;
    HANDLE                hAvailableEvent = nullptr;
    HANDLE                hStopEvent = nullptr;
    HANDLE                hThread = nullptr;
    UINT64                FramesAcquired = 0;
    SharedTextureProducer Broker{};
};

struct DeviceContext {
    WDFDEVICE     WdfDevice = nullptr;
    IDDCX_ADAPTER Adapter = nullptr;
    IDDCX_MONITOR Monitor = nullptr;
    SwapChainState Swap{};
};

struct MonitorContext {
    DeviceContext* Device = nullptr;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, GetDeviceContext);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MonitorContext, GetMonitorContext);

static void FillVideoSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& sig, const DisplayModeSpec& m) {
    sig.pixelRate = (UINT64)m.Width * m.Height * m.VSyncHz;
    sig.hSyncFreq = { m.VSyncHz * m.Height, 1 };
    sig.vSyncFreq = { m.VSyncHz, 1 };
    sig.activeSize = { m.Width, m.Height };
    sig.totalSize = { m.Width, m.Height };
    sig.AdditionalSignalInfo.videoStandard = 255;
    sig.AdditionalSignalInfo.vSyncFreqDivider = 0;
    sig.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

static DWORD CALLBACK SwapChainWorkerProc(LPVOID param) {
    auto* sc = static_cast<SwapChainState*>(param);
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &d3d, &fl, &d3dCtx);
    if (SUCCEEDED(hr) && SUCCEEDED(d3d.As(&dxgiDev))) {
        IDARG_IN_SWAPCHAINSETDEVICE setDev{};
        setDev.pDevice = dxgiDev.Get();
        IddCxSwapChainSetDevice(sc->hSwapChain, &setDev);
        sc->Broker.InitControl();
    }

    HANDLE waits[2] = { sc->hAvailableEvent, sc->hStopEvent };
    for (;;) {
        DWORD w = WaitForMultipleObjects(2, waits, FALSE, 100);
        if (w == WAIT_OBJECT_0 + 1) break;
        if (w != WAIT_OBJECT_0) continue;

        IDARG_OUT_RELEASEANDACQUIREBUFFER outBuf{};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(sc->hSwapChain, &outBuf);
        if (SUCCEEDED(hr)) {
            sc->FramesAcquired++;
            if (d3d && d3dCtx && outBuf.MetaData.pSurface) {
                sc->Broker.PublishSurface(d3d.Get(), d3dCtx.Get(), outBuf.MetaData.pSurface);
            }
            IddCxSwapChainFinishedProcessingFrame(sc->hSwapChain);
        } else if (hr == E_PENDING) {
            continue;
        } else {
            break;
        }
    }
    sc->Broker.Close();
    return 0;
}

static void StopSwapChain(SwapChainState& sc) {
    if (sc.hStopEvent) SetEvent(sc.hStopEvent);
    if (sc.hThread) {
        WaitForSingleObject(sc.hThread, 2000);
        CloseHandle(sc.hThread);
        sc.hThread = nullptr;
    }
    if (sc.hStopEvent) { CloseHandle(sc.hStopEvent); sc.hStopEvent = nullptr; }
    if (sc.hSwapChain) {
        WdfObjectDelete(sc.hSwapChain);
        sc.hSwapChain = nullptr;
    }
    sc.hAvailableEvent = nullptr;
}

static NTSTATUS EvtIddCxAdapterInitFinished(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    if (!NT_SUCCESS(pInArgs->AdapterInitStatus)) return STATUS_SUCCESS;

    DeviceContext* dc = GetDeviceContext(AdapterObject);
    IDDCX_MONITOR_INFO monInfo{};
    monInfo.Size = sizeof(monInfo);
    monInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    monInfo.ConnectorIndex = 0;
    monInfo.MonitorDescription.Size = sizeof(monInfo.MonitorDescription);
    monInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    monInfo.MonitorDescription.DataSize = sizeof(kSampleEdid);
    monInfo.MonitorDescription.pData = const_cast<BYTE*>(kSampleEdid);
    monInfo.MonitorContainerId = kMonitorContainerId;

    WDF_OBJECT_ATTRIBUTES monAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&monAttrs, MonitorContext);
    IDARG_IN_MONITORCREATE mc{};
    mc.ObjectAttributes = &monAttrs;
    mc.pMonitorInfo = &monInfo;
    IDARG_OUT_MONITORCREATE mcOut{};
    NTSTATUS st = IddCxMonitorCreate(AdapterObject, &mc, &mcOut);
    if (NT_SUCCESS(st)) {
        GetMonitorContext(mcOut.MonitorObject)->Device = dc;
        if (dc) dc->Monitor = mcOut.MonitorObject;
        IDARG_OUT_MONITORARRIVAL arrOut{};
        st = IddCxMonitorArrival(mcOut.MonitorObject, &arrOut);
    }
    return st;
}

static NTSTATUS EvtIddCxParseMonitorDescription(
    const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs,
    IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
    pOutArgs->MonitorModeBufferOutputCount = ARRAYSIZE(kSupportedModes);
    pOutArgs->PreferredMonitorModeIdx = 0;
    if (pInArgs->MonitorModeBufferInputCount < ARRAYSIZE(kSupportedModes)) {
        return (pInArgs->MonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    for (UINT i = 0; i < ARRAYSIZE(kSupportedModes); ++i) {
        auto& mm = pInArgs->pMonitorModes[i];
        mm.Size = sizeof(mm);
        mm.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        FillVideoSignalInfo(mm.MonitorVideoSignalInfo, kSupportedModes[i]);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EvtIddCxMonitorGetDefaultDescriptionModes(
    IDDCX_MONITOR,
    const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs) {
    pOutArgs->DefaultMonitorModeBufferOutputCount = ARRAYSIZE(kSupportedModes);
    pOutArgs->PreferredMonitorModeIdx = 0;
    if (pInArgs->DefaultMonitorModeBufferInputCount < ARRAYSIZE(kSupportedModes)) {
        return (pInArgs->DefaultMonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    for (UINT i = 0; i < ARRAYSIZE(kSupportedModes); ++i) {
        auto& mm = pInArgs->pDefaultMonitorModes[i];
        mm.Size = sizeof(mm);
        mm.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        FillVideoSignalInfo(mm.MonitorVideoSignalInfo, kSupportedModes[i]);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EvtIddCxMonitorQueryTargetModes(
    IDDCX_MONITOR,
    const IDARG_IN_QUERYTARGETMODES* pInArgs,
    IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
    pOutArgs->TargetModeBufferOutputCount = ARRAYSIZE(kSupportedModes);
    if (pInArgs->TargetModeBufferInputCount < ARRAYSIZE(kSupportedModes)) {
        return (pInArgs->TargetModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    for (UINT i = 0; i < ARRAYSIZE(kSupportedModes); ++i) {
        auto& tm = pInArgs->pTargetModes[i];
        tm.Size = sizeof(tm);
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.pixelRate =
            (UINT64)kSupportedModes[i].Width * kSupportedModes[i].Height * kSupportedModes[i].VSyncHz;
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.hSyncFreq =
            { kSupportedModes[i].VSyncHz * kSupportedModes[i].Height, 1 };
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.vSyncFreq =
            { kSupportedModes[i].VSyncHz, 1 };
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.activeSize =
            { kSupportedModes[i].Width, kSupportedModes[i].Height };
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.totalSize =
            { kSupportedModes[i].Width, kSupportedModes[i].Height };
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.AdditionalSignalInfo.videoStandard = 255;
        tm.TargetVideoSignalInfo.targetVideoSignalInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EvtIddCxMonitorAssignSwapChain(
    IDDCX_MONITOR MonitorObject,
    const IDARG_IN_SETSWAPCHAIN* pInArgs) {
    DeviceContext* dc = GetMonitorContext(MonitorObject)->Device;
    if (!dc) return STATUS_INVALID_DEVICE_STATE;
    StopSwapChain(dc->Swap);
    dc->Swap.hSwapChain = pInArgs->hSwapChain;
    dc->Swap.hAvailableEvent = pInArgs->hNextSurfaceAvailable;
    dc->Swap.hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dc->Swap.hThread = CreateThread(nullptr, 0, SwapChainWorkerProc, &dc->Swap, 0, nullptr);
    return dc->Swap.hThread ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS EvtIddCxMonitorUnassignSwapChain(IDDCX_MONITOR MonitorObject) {
    DeviceContext* dc = GetMonitorContext(MonitorObject)->Device;
    if (dc) StopSwapChain(dc->Swap);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtIddCxAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES*) {
    return STATUS_SUCCESS;
}

static NTSTATUS EvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE) {
    DeviceContext* dc = GetDeviceContext(Device);
    if (dc->Adapter) return STATUS_SUCCESS;

    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof(caps);
    caps.MaxMonitorsSupported = 1;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"MobileBridge Display";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"MoBridge";
    caps.EndPointDiagnostics.pEndPointModelName = L"MB-Display-1";
    static IDDCX_ENDPOINT_VERSION kVer = { sizeof(IDDCX_ENDPOINT_VERSION), 1, 0, 0, 0 };
    caps.EndPointDiagnostics.pFirmwareVersion = &kVer;
    caps.EndPointDiagnostics.pHardwareVersion = &kVer;

    WDF_OBJECT_ATTRIBUTES adapterAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttrs, DeviceContext);
    IDARG_IN_ADAPTER_INIT init{};
    init.WdfDevice = Device;
    init.pCaps = &caps;
    init.ObjectAttributes = &adapterAttrs;

    IDARG_OUT_ADAPTER_INIT initOut{};
    NTSTATUS st = IddCxAdapterInitAsync(&init, &initOut);
    if (NT_SUCCESS(st)) {
        dc->Adapter = initOut.AdapterObject;
        *GetDeviceContext(initOut.AdapterObject) = *dc;
    }
    return st;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT DeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp{};
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = EvtDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    IDD_CX_CLIENT_CONFIG cfg{};
    IDD_CX_CLIENT_CONFIG_INIT(&cfg);
    cfg.EvtIddCxAdapterInitFinished = EvtIddCxAdapterInitFinished;
    cfg.EvtIddCxParseMonitorDescription = EvtIddCxParseMonitorDescription;
    cfg.EvtIddCxMonitorGetDefaultDescriptionModes = EvtIddCxMonitorGetDefaultDescriptionModes;
    cfg.EvtIddCxMonitorQueryTargetModes = EvtIddCxMonitorQueryTargetModes;
    cfg.EvtIddCxAdapterCommitModes = EvtIddCxAdapterCommitModes;
    cfg.EvtIddCxMonitorAssignSwapChain = EvtIddCxMonitorAssignSwapChain;
    cfg.EvtIddCxMonitorUnassignSwapChain = EvtIddCxMonitorUnassignSwapChain;

    NTSTATUS st = IddCxDeviceInitConfig(DeviceInit, &cfg);
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DeviceContext);
    WDFDEVICE device = nullptr;
    st = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(st)) return st;

    DeviceContext* dc = GetDeviceContext(device);
    dc->WdfDevice = device;
    return IddCxDeviceInitialize(device);
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObj, PUNICODE_STRING RegPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(DriverObj, RegPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
