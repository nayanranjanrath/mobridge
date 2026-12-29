// Zero-CPU-copy Hardware H.264 Desktop Mirror Encoder (Intermediate mirror — NOT final IddCx!).
//
// Universal, vendor-independent hardware acceleration:
//   1. Queries DXGI Output 0 adapter LUID (no hardcoded GPU vendor names!).
//   2. Enumerates MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT H.264 encoders.
//   3. Prefers the HW encoder matching the DXGI output adapter LUID (zero cross-GPU copy!),
//      falls back to any working HW encoder, then to software SYNCMFT.
//   4. Uses IMFDXGIDeviceManager + MFCreateDXGISurfaceBuffer when accepted by the HW MFT
//      (true GPU DXGI_FORMAT_NV12 -> HW H.264 encode with ZERO CPU readback!).
//   5. Falls back gracefully to staged NV12 readback if a driver rejects D3D manager.
//   6. Enforces MF_LOW_LATENCY + AVLowLatencyMode + 0 B-frames BEFORE type negotiation.
//
// Stdout binary wire format (identical to desktop_mirror.cpp):
//   [u32 LE len][u8 flags (0x01=keyframe)][Annex-B H.264 AU]

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "strmiids.lib")

using Microsoft::WRL::ComPtr;

static bool contains_idr_or_sps(const uint8_t* p, size_t len) {
    for (size_t i = 0; i + 4 < len; ++i) {
        if (p[i] == 0 && p[i + 1] == 0) {
            size_t off = 0;
            if (p[i + 2] == 1) off = i + 3;
            else if (p[i + 2] == 0 && p[i + 3] == 1) off = i + 4;
            if (off > 0 && off < len) {
                uint8_t nal = p[off] & 0x1F;
                if (nal == 5 || nal == 7) return true;
                i = off;
            }
        }
    }
    return false;
}

static void write_packet(const uint8_t* data, uint32_t len, uint8_t flags) {
    std::fwrite(&len, sizeof(uint32_t), 1, stdout);
    std::fwrite(&flags, sizeof(uint8_t), 1, stdout);
    std::fwrite(data, 1, len, stdout);
    std::fflush(stdout);
}

static bool configure_encoder_types_and_low_latency(
    IMFTransform* mft,
    UINT32 out_w,
    UINT32 out_h,
    UINT32 fps,
    UINT32 kbps,
    ComPtr<ICodecAPI>& codec_api_out
) {
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft->GetAttributes(&attrs))) {
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    }

    ComPtr<ICodecAPI> ca;
    if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&ca)))) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        ca->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        ca->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
        v.vt = VT_UI4; v.ulVal = 0; // fastest speed
        ca->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
        v.vt = VT_UI4; v.ulVal = fps * 2;
        ca->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_CBR;
        ca->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
        v.vt = VT_UI4; v.ulVal = kbps * 1000;
        ca->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
        codec_api_out = ca;
    }

    ComPtr<IMFMediaType> out_type;
    MFCreateMediaType(&out_type);
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out_type->SetUINT32(MF_MT_AVG_BITRATE, kbps * 1000);
    out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, out_w, out_h);
    MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
    if (FAILED(mft->SetOutputType(0, out_type.Get(), 0))) return false;

    ComPtr<IMFMediaType> in_type;
    MFCreateMediaType(&in_type);
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, out_w);
    MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, out_w, out_h);
    MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(mft->SetInputType(0, in_type.Get(), 0))) return false;

    if (codec_api_out) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        codec_api_out->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        codec_api_out->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        codec_api_out->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
    }
    return true;
}

static bool try_activate_hw_encoder(
    LUID target_luid,
    ID3D11Device* d3d,
    IMFDXGIDeviceManager* dxgi_mgr,
    UINT32 out_w,
    UINT32 out_h,
    UINT32 fps,
    UINT32 kbps,
    ComPtr<IMFTransform>& out_mft,
    ComPtr<ICodecAPI>& out_ca,
    bool& out_is_async,
    bool& out_uses_gpu_buf
) {
    (void)d3d;
    MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr, &out_info, &acts, &count);
    if (FAILED(hr) || count == 0) return false;

    // Order candidates: matching DXGI adapter LUID first, then remaining HW encoders.
    std::vector<UINT32> order;
    for (UINT32 pass = 0; pass < 2; ++pass) {
        for (UINT32 i = 0; i < count; ++i) {
            UINT64 luid_raw = 0;
            bool has_luid = SUCCEEDED(acts[i]->GetUINT64(MFT_ENUM_ADAPTER_LUID, &luid_raw));
            LUID luid{};
            std::memcpy(&luid, &luid_raw, sizeof(luid));
            bool match = has_luid && luid.HighPart == target_luid.HighPart && luid.LowPart == target_luid.LowPart;
            if ((pass == 0 && match) || (pass == 1 && !match)) {
                order.push_back(i);
            }
        }
    }

    bool found = false;
    for (UINT32 idx : order) {
        WCHAR* name = nullptr; UINT32 nlen = 0;
        acts[idx]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &nlen);
        std::fprintf(stderr, "[mirror] Probing HW encoder: %ls\n", name ? name : L"<unnamed>");

        ComPtr<IMFTransform> mft;
        if (FAILED(acts[idx]->ActivateObject(IID_PPV_ARGS(&mft)))) {
            if (name) CoTaskMemFree(name);
            continue;
        }

        // Check async flag and unlock before calling methods!
        bool is_async = false;
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs))) {
            UINT32 async_val = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_val)) && async_val) {
                is_async = true;
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
        }

        // Check adapter LUID match for zero-copy D3D manager
        UINT64 luid_raw = 0;
        bool has_luid = SUCCEEDED(acts[idx]->GetUINT64(MFT_ENUM_ADAPTER_LUID, &luid_raw));
        LUID enc_luid{};
        std::memcpy(&enc_luid, &luid_raw, sizeof(enc_luid));
        bool same_gpu = has_luid && enc_luid.HighPart == target_luid.HighPart && enc_luid.LowPart == target_luid.LowPart;

        bool uses_gpu = false;
        if (dxgi_mgr && (same_gpu || !has_luid)) {
            HRESULT dmhr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgi_mgr));
            if (SUCCEEDED(dmhr)) {
                uses_gpu = true;
                std::fprintf(stderr, "[mirror]   SET_D3D_MANAGER OK (zero-copy GPU enabled!)\n");
            } else {
                std::fprintf(stderr, "[mirror]   SET_D3D_MANAGER declined hr=0x%08lX (CPU NV12 fallback)\n", dmhr);
            }
        }

        ComPtr<ICodecAPI> ca;
        if (!configure_encoder_types_and_low_latency(mft.Get(), out_w, out_h, fps, kbps, ca)) {
            std::fprintf(stderr, "[mirror]   Type negotiation failed for %ls\n", name ? name : L"<unnamed>");
            mft.Reset();
            if (name) CoTaskMemFree(name);
            continue;
        }

        // Confirm async event generator exists if async.
        if (is_async) {
            ComPtr<IMFMediaEventGenerator> eg;
            if (FAILED(mft.As(&eg))) {
                mft.Reset();
                if (name) CoTaskMemFree(name);
                continue;
            }
        }

        // Ensure encoder stays strictly on the same GPU if we didn't get a match? Allow CPU NV12 fallback.
        std::fprintf(stderr, "[mirror] Selected HW encoder: %ls (async=%d same_gpu=%d zero_copy_gpu=%d)\n",
                     name ? name : L"<unnamed>", (int)is_async, (int)same_gpu, (int)uses_gpu);
        if (name) CoTaskMemFree(name);
        out_mft = mft;
        out_ca = ca;
        out_is_async = is_async;
        out_uses_gpu_buf = uses_gpu;
        found = true;
        break;
    }

    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return found;
}

int main(int argc, char** argv) {
    UINT32 out_w = (argc > 1) ? (UINT32)std::atoi(argv[1]) : 1280;
    UINT32 out_h = (argc > 2) ? (UINT32)std::atoi(argv[2]) : 720;
    UINT32 fps   = (argc > 3) ? (UINT32)std::atoi(argv[3]) : 30;
    UINT32 kbps  = (argc > 4) ? (UINT32)std::atoi(argv[4]) : 2500;
    UINT32 max_s = (argc > 5) ? (UINT32)std::atoi(argv[5]) : 25;
    bool force_sw = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--sw") == 0) force_sw = true;
    }

    _setmode(_fileno(stdout), _O_BINARY);

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::fprintf(stderr, "[mirror] MFStartup failed\n");
        return 1;
    }

    // 1. Create D3D11 device on the adapter owning primary output 0.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 2;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter) != DXGI_ERROR_NOT_FOUND; ++ai) {
        if (SUCCEEDED(adapter->EnumOutputs(0, &output))) break;
        adapter.Reset();
    }
    if (!adapter || !output) {
        std::fprintf(stderr, "[mirror] No DXGI adapter with active output 0 found\n");
        return 3;
    }

    DXGI_ADAPTER_DESC1 adesc{};
    adapter->GetDesc1(&adesc);
    std::fprintf(stderr, "[mirror] Adapter: %ls (LUID=0x%08lX)\n", adesc.Description, adesc.AdapterLuid.LowPart);

    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                 nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, &ctx))) {
        return 4;
    }

    // Enable D3D11 multithread protection (required when sharing D3D device with async HW MFT!).
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(d3d.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT reset_token = 0;
    ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
    if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr))) {
        dxgi_mgr->ResetDevice(d3d.Get(), reset_token);
    }

    // 2. DXGI Desktop Duplication.
    ComPtr<IDXGIOutput1> output1;
    output.As(&output1);
    ComPtr<IDXGIOutputDuplication> dupl;
    if (FAILED(output1->DuplicateOutput(d3d.Get(), &dupl))) {
        std::fprintf(stderr, "[mirror] DuplicateOutput failed\n");
        return 5;
    }
    DXGI_OUTDUPL_DESC ddesc{};
    dupl->GetDesc(&ddesc);
    const UINT32 src_w = ddesc.ModeDesc.Width;
    const UINT32 src_h = ddesc.ModeDesc.Height;
    std::fprintf(stderr, "[mirror] Desktop Duplication active: %ux%u -> %ux%u @ %u FPS (%u kbps)\n",
                 src_w, src_h, out_w, out_h, fps, kbps);

    // 3. GPU VideoProcessor BGRA -> NV12.
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    if (FAILED(d3d.As(&vdev)) || FAILED(ctx.As(&vctx))) return 6;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vdesc{};
    vdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vdesc.InputFrameRate = { fps, 1 };
    vdesc.InputWidth = src_w;
    vdesc.InputHeight = src_h;
    vdesc.OutputFrameRate = { fps, 1 };
    vdesc.OutputWidth = out_w;
    vdesc.OutputHeight = out_h;
    vdesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    ComPtr<ID3D11VideoProcessorEnumerator> vpenum;
    ComPtr<ID3D11VideoProcessor> vp;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&vdesc, &vpenum)) ||
        FAILED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp))) return 7;

    // 4. Select best H.264 encoder (Hardware matching adapter LUID -> other HW -> Software).
    ComPtr<IMFTransform> mft;
    ComPtr<ICodecAPI> codec_api;
    bool is_async = false;
    bool uses_gpu = false;
    if (!force_sw) {
        try_activate_hw_encoder(adesc.AdapterLuid, d3d.Get(), dxgi_mgr.Get(),
                                out_w, out_h, fps, kbps, mft, codec_api, is_async, uses_gpu);
    }
    if (!mft) {
        std::fprintf(stderr, "[mirror] Falling back to software SYNC H.264 MFT\n");
        MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };
        IMFActivate** acts = nullptr; UINT32 count = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                             MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                             nullptr, &out_info, &acts, &count)) || count == 0) return 9;
        acts[0]->ActivateObject(IID_PPV_ARGS(&mft));
        for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
        CoTaskMemFree(acts);
        if (!configure_encoder_types_and_low_latency(mft.Get(), out_w, out_h, fps, kbps, codec_api)) return 11;
    }

    // Create ring of GPU NV12 textures (3 textures avoids overwriting while HW encoder reads one!).
    const int kNv12Ring = uses_gpu ? 3 : 1;
    ComPtr<ID3D11Texture2D> nv12_gpu[3];
    ComPtr<ID3D11VideoProcessorOutputView> vp_out[3];
    D3D11_TEXTURE2D_DESC nv12_desc{};
    nv12_desc.Width = out_w;
    nv12_desc.Height = out_h;
    nv12_desc.MipLevels = 1;
    nv12_desc.ArraySize = 1;
    nv12_desc.Format = DXGI_FORMAT_NV12;
    nv12_desc.SampleDesc.Count = 1;
    nv12_desc.Usage = D3D11_USAGE_DEFAULT;
    nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET | (uses_gpu ? D3D11_BIND_VIDEO_ENCODER : 0);
    for (int i = 0; i < kNv12Ring; ++i) {
        HRESULT thr = d3d->CreateTexture2D(&nv12_desc, nullptr, &nv12_gpu[i]);
        if (FAILED(thr) && uses_gpu) {
            // Some Intel drivers disallow D3D11_BIND_VIDEO_ENCODER; retry without it.
            nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            thr = d3d->CreateTexture2D(&nv12_desc, nullptr, &nv12_gpu[i]);
        }
        if (FAILED(thr)) return 8;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovdesc{};
        ovdesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(vdev->CreateVideoProcessorOutputView(nv12_gpu[i].Get(), vpenum.Get(), &ovdesc, &vp_out[i]))) return 8;
    }

    ComPtr<ID3D11Texture2D> nv12_cpu;
    if (!uses_gpu) {
        nv12_desc.Usage = D3D11_USAGE_STAGING;
        nv12_desc.BindFlags = 0;
        nv12_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d3d->CreateTexture2D(&nv12_desc, nullptr, &nv12_cpu);
    }

    D3D11_TEXTURE2D_DESC bgra_desc{};
    bgra_desc.Width = src_w;
    bgra_desc.Height = src_h;
    bgra_desc.MipLevels = 1;
    bgra_desc.ArraySize = 1;
    bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgra_desc.SampleDesc.Count = 1;
    bgra_desc.Usage = D3D11_USAGE_DEFAULT;
    bgra_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bgra_desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    ComPtr<ID3D11Texture2D> last_bgra, work_bgra;
    d3d->CreateTexture2D(&bgra_desc, nullptr, &last_bgra);
    d3d->CreateTexture2D(&bgra_desc, nullptr, &work_bgra);
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivdesc{};
    ivdesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> vp_in;
    vdev->CreateVideoProcessorInputView(work_bgra.Get(), vpenum.Get(), &ivdesc, &vp_in);

    auto composite_cursor = [&]() {
        ctx->CopyResource(work_bgra.Get(), last_bgra.Get());
        CURSORINFO ci{}; ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
        ICONINFO ii{}; int hot_x = 0, hot_y = 0;
        if (GetIconInfo(ci.hCursor, &ii)) {
            hot_x = (int)ii.xHotspot; hot_y = (int)ii.yHotspot;
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
        ComPtr<IDXGISurface1> surf;
        if (SUCCEEDED(work_bgra.As(&surf))) {
            HDC hdc = nullptr;
            if (SUCCEEDED(surf->GetDC(FALSE, &hdc)) && hdc) {
                DrawIconEx(hdc, ci.ptScreenPos.x - hot_x, ci.ptScreenPos.y - hot_y,
                           ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
                surf->ReleaseDC(nullptr);
            }
        }
    };

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    ComPtr<IMFMediaEventGenerator> evgen;
    if (is_async) mft.As(&evgen);

    const DWORD frame_bytes = out_w * out_h * 3 / 2;
    const LONGLONG dur_hns = 10000000LL / fps;
    const auto period = std::chrono::microseconds(1000000 / fps);
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(max_s);
    auto last_encode_at = t0 - period;
    uint64_t frame_idx = 0;
    uint64_t frames_out = 0;
    double cap_ms_sum = 0.0, enc_ms_sum = 0.0;
    uint64_t stat_n = 0;
    bool has_first_frame = false;
    bool pending_need_input = false;
    int ring_idx = 0;

    auto emit_sample = [&](IMFSample* s) {
        if (!s) return;
        ComPtr<IMFMediaBuffer> cont;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&cont))) {
            BYTE* p = nullptr; DWORD len = 0;
            if (SUCCEEDED(cont->Lock(&p, nullptr, &len)) && len > 0) {
                uint8_t flg = contains_idr_or_sps(p, len) ? 0x01 : 0x00;
                write_packet(p, (uint32_t)len, flg);
                frames_out++;
                cont->Unlock();
            }
        }
    };

    auto process_one_output = [&]() -> bool {
        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(0, &osi);
        ComPtr<IMFSample> out_sample;
        ComPtr<IMFMediaBuffer> out_buf;
        MFT_OUTPUT_DATA_BUFFER odb{};
        bool mft_provides = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        if (!mft_provides) {
            MFCreateSample(&out_sample);
            MFCreateMemoryBuffer(osi.cbSize ? osi.cbSize : (out_w * out_h), &out_buf);
            out_sample->AddBuffer(out_buf.Get());
            odb.pSample = out_sample.Get();
        }
        DWORD status = 0;
        HRESULT pr = mft->ProcessOutput(0, 1, &odb, &status);
        if (pr == MF_E_TRANSFORM_STREAM_CHANGE) {
            std::fprintf(stderr, "[mirror] Handling MF_E_TRANSFORM_STREAM_CHANGE on HW encoder\n");
            ComPtr<IMFMediaType> new_ot;
            if (SUCCEEDED(mft->GetOutputAvailableType(0, 0, &new_ot))) {
                mft->SetOutputType(0, new_ot.Get(), 0);
            }
            if (odb.pEvents) { odb.pEvents->Release(); odb.pEvents = nullptr; }
            if (mft_provides && odb.pSample) { odb.pSample->Release(); odb.pSample = nullptr; }
            return false; // Let next METransformHaveOutput deliver the sample cleanly.
        }
        if (FAILED(pr)) {
            if (frames_out < 5) std::fprintf(stderr, "[mirror] ProcessOutput hr=0x%08lX\n", pr);
        }
        if (SUCCEEDED(pr) && odb.pSample) {
            emit_sample(odb.pSample);
        }
        if (odb.pEvents) odb.pEvents->Release();
        if (mft_provides && odb.pSample) odb.pSample->Release();
        return SUCCEEDED(pr);
    };

    auto wait_async_event = [&](MediaEventType* out_type) -> bool {
        // Never hang indefinitely: poll with NO_WAIT + brief sleep bounded by deadline.
        while (std::chrono::steady_clock::now() < deadline) {
            ComPtr<IMFMediaEvent> ev;
            HRESULT ehr = evgen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (SUCCEEDED(ehr) && ev) {
                return SUCCEEDED(ev->GetType(out_type));
            }
            if (ehr == MF_E_NO_EVENTS_AVAILABLE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::fprintf(stderr, "[mirror] evgen->GetEvent failed hr=0x%08lX\n", ehr);
            return false;
        }
        return false;
    };

    while (std::chrono::steady_clock::now() < deadline) {
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT ahr = dupl->AcquireNextFrame(6, &fi, &res);
        bool got_new_frame = false;
        if (ahr == DXGI_ERROR_ACCESS_LOST) {
            dupl.Reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (FAILED(output1->DuplicateOutput(d3d.Get(), &dupl))) break;
            continue;
        }
        if (SUCCEEDED(ahr) && res) {
            ComPtr<ID3D11Texture2D> desktop_tex;
            if (SUCCEEDED(res.As(&desktop_tex))) {
                ctx->CopyResource(last_bgra.Get(), desktop_tex.Get());
                has_first_frame = true;
                got_new_frame = true;
            }
            dupl->ReleaseFrame();
        }

        auto now = std::chrono::steady_clock::now();
        const auto min_gap = std::chrono::microseconds(1000000 / (fps + 5));
        bool should_encode = has_first_frame && (
            (got_new_frame && (now - last_encode_at) >= min_gap) ||
            ((now - last_encode_at) >= period)
        );
        if (!should_encode) continue;

        auto t_cap0 = std::chrono::steady_clock::now();
        if (frame_idx == 0 && codec_api) {
            VARIANT v; VariantInit(&v); v.vt = VT_UI4; v.ulVal = 1;
            codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        }

        composite_cursor();
        int cur_slot = ring_idx % kNv12Ring;
        ring_idx++;

        if (vp_in) {
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = vp_in.Get();
            RECT src_rc = { 0, 0, (LONG)src_w, (LONG)src_h };
            RECT dst_rc = { 0, 0, (LONG)out_w, (LONG)out_h };
            vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &src_rc);
            vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst_rc);
            vctx->VideoProcessorBlt(vp.Get(), vp_out[cur_slot].Get(), 0, 1, &stream);
            if (uses_gpu) ctx->Flush();
        }

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        if (uses_gpu) {
            // True zero-CPU-copy DXGI surface buffer!
            ComPtr<IMFMediaBuffer> dx_buf;
            if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_gpu[cur_slot].Get(), 0, FALSE, &dx_buf))) {
                continue;
            }
            ComPtr<IMF2DBuffer> buf2d;
            DWORD len2d = frame_bytes;
            if (SUCCEEDED(dx_buf.As(&buf2d))) buf2d->GetContiguousLength(&len2d);
            dx_buf->SetCurrentLength(len2d);
            sample->AddBuffer(dx_buf.Get());
        } else {
            ctx->CopyResource(nv12_cpu.Get(), nv12_gpu[cur_slot].Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(nv12_cpu.Get(), 0, D3D11_MAP_READ, 0, &mapped))) continue;
            ComPtr<IMFMediaBuffer> buf;
            MFCreateMemoryBuffer(frame_bytes, &buf);
            BYTE* dst = nullptr;
            buf->Lock(&dst, nullptr, nullptr);
            const uint8_t* sy = static_cast<const uint8_t*>(mapped.pData);
            for (UINT32 y = 0; y < out_h; ++y) std::memcpy(dst + y * out_w, sy + y * mapped.RowPitch, out_w);
            const uint8_t* suv = sy + (size_t)mapped.RowPitch * out_h;
            uint8_t* duv = dst + (size_t)out_w * out_h;
            for (UINT32 y = 0; y < out_h / 2; ++y) std::memcpy(duv + y * out_w, suv + y * mapped.RowPitch, out_w);
            buf->Unlock();
            buf->SetCurrentLength(frame_bytes);
            ctx->Unmap(nv12_cpu.Get(), 0);
            sample->AddBuffer(buf.Get());
        }
        sample->SetSampleTime((LONGLONG)frame_idx * dur_hns);
        sample->SetSampleDuration(dur_hns);

        auto t_enc0 = std::chrono::steady_clock::now();
        double cap_ms = std::chrono::duration<double, std::milli>(t_enc0 - t_cap0).count();

        if (is_async) {
            // Submit using preserved pending_need_input flag so no event is ever dropped!
            const uint64_t out_before = frames_out;
            bool submitted = false;
            if (pending_need_input) {
                pending_need_input = false;
                HRESULT ihr = mft->ProcessInput(0, sample.Get(), 0);
                if (SUCCEEDED(ihr)) submitted = true;
                else std::fprintf(stderr, "[mirror] ProcessInput hr=0x%08lX\n", ihr);
            }
            while (!submitted && std::chrono::steady_clock::now() < deadline) {
                MediaEventType et = MEUnknown;
                if (!wait_async_event(&et)) break;
                if (et == METransformNeedInput) {
                    HRESULT ihr = mft->ProcessInput(0, sample.Get(), 0);
                    if (SUCCEEDED(ihr)) submitted = true;
                    else std::fprintf(stderr, "[mirror] ProcessInput hr=0x%08lX\n", ihr);
                } else if (et == METransformHaveOutput) {
                    process_one_output();
                }
            }
            // Wait up to 8 ms for THIS frame's output (returns instantly the moment HW finishes!).
            auto drain_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
            while (std::chrono::steady_clock::now() < drain_until && std::chrono::steady_clock::now() < deadline) {
                if (frames_out > out_before) break;
                ComPtr<IMFMediaEvent> ev;
                HRESULT ehr = evgen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
                if (ehr == MF_E_NO_EVENTS_AVAILABLE) {
                    std::this_thread::yield();
                    continue;
                }
                if (FAILED(ehr) || !ev) break;
                MediaEventType et = MEUnknown;
                if (SUCCEEDED(ev->GetType(&et))) {
                    if (et == METransformHaveOutput) process_one_output();
                    else if (et == METransformNeedInput) pending_need_input = true;
                }
            }
        } else {
            if (SUCCEEDED(mft->ProcessInput(0, sample.Get(), 0))) {
                while (process_one_output()) {}
            }
        }

        double enc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_enc0).count();
        cap_ms_sum += cap_ms; enc_ms_sum += enc_ms; stat_n++;
        if (stat_n == 30) {
            std::fprintf(stderr, "[mirror] avg cap=%.2fms enc=%.2fms in=%llu out=%llu buffered=%lld\n",
                cap_ms_sum / 30.0, enc_ms_sum / 30.0,
                (unsigned long long)(frame_idx + 1), (unsigned long long)frames_out,
                (long long)(frame_idx + 1) - (long long)frames_out);
            cap_ms_sum = 0.0; enc_ms_sum = 0.0; stat_n = 0;
        }
        frame_idx++;
        last_encode_at = t_cap0;
    }

    std::fprintf(stderr, "[mirror] Exiting cleanly: in=%llu out=%llu\n",
                 (unsigned long long)frame_idx, (unsigned long long)frames_out);
    evgen.Reset();
    vp_in.Reset();
    for (int i = 0; i < 3; ++i) { vp_out[i].Reset(); nv12_gpu[i].Reset(); }
    vp.Reset();
    vpenum.Reset();
    nv12_cpu.Reset();
    work_bgra.Reset();
    last_bgra.Reset();
    dupl.Reset();
    output1.Reset();
    output.Reset();
    vctx.Reset();
    vdev.Reset();
    dxgi_mgr.Reset();
    ctx.Reset();
    d3d.Reset();
    codec_api.Reset();
    mft.Reset();
    MFShutdown();
    CoUninitialize();
    return 0;
}
