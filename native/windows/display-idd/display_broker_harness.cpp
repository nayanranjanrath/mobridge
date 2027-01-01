// Safe user-mode verification harness for the Phase 5 Keyed-Mutex NT Texture Broker contract.
// Runs entirely in user mode on the real GPU using `Local\` kernel objects — ZERO driver install!

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_2.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include "mobridge_display_shared.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace mobridge::display;

int main() {
    std::printf("=== MoBridge User-Mode Keyed-Mutex NT Texture Broker Harness ===\n");
    std::printf("NOTE: User-mode Local\\ GPU test — NOT a live IddCx Extend-mode test.\n\n");

    ComPtr<ID3D11Device> prodDev, consDev;
    ComPtr<ID3D11DeviceContext> prodCtx, consCtx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &prodDev, &fl, &prodCtx)) ||
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &consDev, &fl, &consCtx))) {
        std::printf("[FAIL] D3D11CreateDevice failed\n");
        return 1;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC ad{};
    prodDev.As(&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter->GetDesc(&ad);
    std::printf("GPU Adapter: %ls (LUID %08lx:%08lx)\n", ad.Description, ad.AdapterLuid.HighPart, ad.AdapterLuid.LowPart);

    // 1. Create control mapping + event
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(DisplayBrokerControl), kLocalMapName);
    HANDLE hEvt = CreateEventW(nullptr, FALSE, FALSE, kLocalEventName);
    if (!hMap || !hEvt) {
        std::printf("[FAIL] CreateFileMappingW/CreateEventW failed err=%lu\n", GetLastError());
        return 1;
    }
    auto* ctrl = static_cast<DisplayBrokerControl*>(MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DisplayBrokerControl)));
    ctrl->magic = kBrokerMagic;
    ctrl->version = kBrokerVersion;
    ctrl->width.store(1280);
    ctrl->height.store(720);
    ctrl->dxgi_format.store(DXGI_FORMAT_B8G8R8A8_UNORM);
    ctrl->adapter_luid_low.store(ad.AdapterLuid.LowPart);
    ctrl->adapter_luid_high.store(ad.AdapterLuid.HighPart);
    ctrl->generation.store(1);
    wcscpy_s(ctrl->texture_name, kLocalTexName);
    ctrl->active.store(1);

    // 2. Create producer shared NT keyed-mutex texture + staging source
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1280; td.Height = 720; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    ComPtr<ID3D11Texture2D> prodTex;
    if (FAILED(prodDev->CreateTexture2D(&td, nullptr, &prodTex))) {
        std::printf("[FAIL] CreateTexture2D(SHARED_NTHANDLE | SHARED_KEYEDMUTEX) failed\n");
        return 1;
    }
    ComPtr<IDXGIResource1> prodRes;
    ComPtr<IDXGIKeyedMutex> prodKm;
    prodTex.As(&prodRes);
    prodTex.As(&prodKm);
    HANDLE hShared = nullptr;
    if (FAILED(prodRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, kLocalTexName, &hShared))) {
        std::printf("[FAIL] CreateSharedHandle failed\n");
        return 1;
    }

    // 3. Consumer opens shared texture strictly by NT handle name (zero CPU copy!)
    ComPtr<ID3D11Device1> consDev1;
    consDev.As(&consDev1);
    ComPtr<ID3D11Texture2D> consTex;
    if (FAILED(consDev1->OpenSharedResourceByName(kLocalTexName, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&consTex)))) {
        std::printf("[FAIL] OpenSharedResourceByName failed\n");
        return 1;
    }
    ComPtr<IDXGIKeyedMutex> consKm;
    consTex.As(&consKm);

    // 4. Create test pattern (distinct BGRA bytes) and verify 30 back-to-back GPU handoffs
    const uint32_t testPixel = 0xFF34A853; // ARGB green-blue marker
    std::vector<uint32_t> pattern(1280 * 720, testPixel);
    D3D11_TEXTURE2D_DESC srcDesc = td;
    srcDesc.MiscFlags = 0;
    D3D11_SUBRESOURCE_DATA initData{ pattern.data(), 1280 * 4, 0 };
    ComPtr<ID3D11Texture2D> srcTex;
    prodDev->CreateTexture2D(&srcDesc, &initData, &srcTex);

    D3D11_TEXTURE2D_DESC readDesc = td;
    readDesc.Usage = D3D11_USAGE_STAGING;
    readDesc.BindFlags = 0;
    readDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    readDesc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> readback;
    consDev->CreateTexture2D(&readDesc, nullptr, &readback);

    auto tStart = std::chrono::steady_clock::now();
    constexpr int kFrames = 30;
    for (int i = 0; i < kFrames; ++i) {
        if (FAILED(prodKm->AcquireSync(kKeyProducer, 50))) {
            std::printf("[FAIL] Producer AcquireSync timeout at frame %d\n", i);
            return 1;
        }
        prodCtx->CopyResource(prodTex.Get(), srcTex.Get());
        prodCtx->Flush();
        ctrl->frame_sequence.fetch_add(1, std::memory_order_release);
        prodKm->ReleaseSync(kKeyConsumer);
        SetEvent(hEvt);

        if (WaitForSingleObject(hEvt, 50) != WAIT_OBJECT_0 ||
            FAILED(consKm->AcquireSync(kKeyConsumer, 50))) {
            std::printf("[FAIL] Consumer AcquireSync timeout at frame %d\n", i);
            return 1;
        }
        if (i + 1 == kFrames) {
            consCtx->CopyResource(readback.Get(), consTex.Get());
            consCtx->Flush();
        }
        consKm->ReleaseSync(kKeyProducer);
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(consCtx->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        std::printf("[FAIL] Map readback failed\n");
        return 1;
    }
    uint32_t sample0 = *static_cast<const uint32_t*>(mapped.pData);
    const uint8_t* lastRow = static_cast<const uint8_t*>(mapped.pData) + 719ULL * mapped.RowPitch;
    uint32_t sampleLast = reinterpret_cast<const uint32_t*>(lastRow)[1279];
    consCtx->Unmap(readback.Get(), 0);

    std::printf("[PASS] 1. Cross-device OpenSharedResourceByName succeeded (zero CPU transfer)\n");
    std::printf("[PASS] 2. %d keyed-mutex GPU handoffs completed in %.2f ms (%.2f ms/frame)\n", kFrames, ms, ms / kFrames);
    std::printf("[PASS] 3. Pixel integrity: first=0x%08X last=0x%08X expected=0x%08X (%s)\n",
                sample0, sampleLast, testPixel, (sample0 == testPixel && sampleLast == testPixel) ? "EXACT" : "MISMATCH");

    ctrl->active.store(0);
    CloseHandle(hShared);
    UnmapViewOfFile(ctrl);
    CloseHandle(hMap);
    CloseHandle(hEvt);

    bool ok = (sample0 == testPixel && sampleLast == testPixel);
    std::printf("\nRESULT: %s\n", ok ? "PASS (USER-MODE GPU BROKER ONLY — live IddCx Extend-mode test pending WHCP/isolated hardware)" : "FAIL");
    return ok ? 0 : 1;
}
