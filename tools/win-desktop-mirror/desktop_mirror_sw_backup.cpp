// Intermediate Windows Desktop Mirroring Prototype (NOT the final IddCx extended monitor!).
// Pipeline:
//   DXGI Desktop Duplication (IDXGIOutputDuplication, GPU BGRA8 texture)
//     -> D3D11 VideoProcessor (GPU scale + BT.601 BGRA->NV12 to target 1280x720)
//     -> Staging readback to MF H.264 Baseline encoder (zero B-frames, GOP=30)
//     -> Binary stdout frames: [u32 LE len][u8 flags (0x01=keyframe)][Annex-B H.264 AU]
//
// Diagnostics go strictly to stderr so stdout carries pure framed video bytes.
#define WIN32_LEAN_AND_MEAN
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

int main(int argc, char** argv) {
    UINT32 out_w = (argc > 1) ? (UINT32)std::atoi(argv[1]) : 1280;
    UINT32 out_h = (argc > 2) ? (UINT32)std::atoi(argv[2]) : 720;
    UINT32 fps   = (argc > 3) ? (UINT32)std::atoi(argv[3]) : 30;
    UINT32 kbps  = (argc > 4) ? (UINT32)std::atoi(argv[4]) : 2500;
    UINT32 max_s = (argc > 5) ? (UINT32)std::atoi(argv[5]) : 25;

    // Ensure binary stdout on Windows (no CR/LF translation!)
    _setmode(_fileno(stdout), _O_BINARY);

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::fprintf(stderr, "[mirror] MFStartup failed\n");
        return 1;
    }

    // 1. Create D3D11 device with VIDEO_SUPPORT + BGRA_SUPPORT on the primary output adapter.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        std::fprintf(stderr, "[mirror] CreateDXGIFactory1 failed\n");
        return 2;
    }

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter) != DXGI_ERROR_NOT_FOUND; ++ai) {
        if (SUCCEEDED(adapter->EnumOutputs(0, &output))) {
            break;
        }
        adapter.Reset();
    }
    if (!adapter || !output) {
        std::fprintf(stderr, "[mirror] No DXGI adapter with active output 0 found\n");
        return 3;
    }

    DXGI_ADAPTER_DESC1 adesc{};
    adapter->GetDesc1(&adesc);
    std::fprintf(stderr, "[mirror] Adapter: %ls\n", adesc.Description);

    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
        nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, &ctx);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[mirror] D3D11CreateDevice failed hr=0x%08lX\n", hr);
        return 4;
    }

    // 2. Initialize DXGI Desktop Duplication on output 0.
    ComPtr<IDXGIOutput1> output1;
    output.As(&output1);
    ComPtr<IDXGIOutputDuplication> dupl;
    hr = output1->DuplicateOutput(d3d.Get(), &dupl);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[mirror] DuplicateOutput failed hr=0x%08lX\n", hr);
        return 5;
    }

    DXGI_OUTDUPL_DESC ddesc{};
    dupl->GetDesc(&ddesc);
    const UINT32 src_w = ddesc.ModeDesc.Width;
    const UINT32 src_h = ddesc.ModeDesc.Height;
    std::fprintf(stderr, "[mirror] Desktop Duplication active: %ux%u -> %ux%u @ %u FPS (%u kbps)\n",
                 src_w, src_h, out_w, out_h, fps, kbps);

    // 3. Create GPU D3D11 VideoProcessor for zero-CPU BGRA->NV12 scaling.
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    if (FAILED(d3d.As(&vdev)) || FAILED(ctx.As(&vctx))) {
        std::fprintf(stderr, "[mirror] D3D11 VideoDevice unavailable\n");
        return 6;
    }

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
        FAILED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp))) {
        std::fprintf(stderr, "[mirror] CreateVideoProcessor failed\n");
        return 7;
    }

    // Target NV12 GPU texture + staging texture for MF encoder input.
    D3D11_TEXTURE2D_DESC nv12_desc{};
    nv12_desc.Width = out_w;
    nv12_desc.Height = out_h;
    nv12_desc.MipLevels = 1;
    nv12_desc.ArraySize = 1;
    nv12_desc.Format = DXGI_FORMAT_NV12;
    nv12_desc.SampleDesc.Count = 1;
    nv12_desc.Usage = D3D11_USAGE_DEFAULT;
    nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> nv12_gpu;
    d3d->CreateTexture2D(&nv12_desc, nullptr, &nv12_gpu);

    nv12_desc.Usage = D3D11_USAGE_STAGING;
    nv12_desc.BindFlags = 0;
    nv12_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> nv12_cpu;
    d3d->CreateTexture2D(&nv12_desc, nullptr, &nv12_cpu);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovdesc{};
    ovdesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> vp_out;
    if (FAILED(vdev->CreateVideoProcessorOutputView(nv12_gpu.Get(), vpenum.Get(), &ovdesc, &vp_out))) {
        std::fprintf(stderr, "[mirror] CreateVideoProcessorOutputView failed\n");
        return 8;
    }

    // 4. Create low-latency Media Foundation H.264 encoder (prefer HW or sync MFT).
    MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr, &out_info, &activates, &count);
    if (FAILED(hr) || count == 0) {
        std::fprintf(stderr, "[mirror] No H.264 MFT found hr=0x%08lX\n", hr);
        return 9;
    }
    ComPtr<IMFTransform> mft;
    hr = activates[0]->ActivateObject(IID_PPV_ARGS(&mft));
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    if (FAILED(hr)) return 10;

    // Set low-latency flags BEFORE SetOutputType/SetInputType (CRITICAL on MS H.264 Encoder MFT!).
    ComPtr<IMFAttributes> mft_attrs;
    if (SUCCEEDED(mft->GetAttributes(&mft_attrs))) {
        HRESULT lhr = mft_attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        std::fprintf(stderr, "[mirror] Encoder MF_LOW_LATENCY hr=0x%08lX\n", lhr);
    }

    ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(mft.As(&codec_api))) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        HRESULT h1 = codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        HRESULT h2 = codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        HRESULT h3 = codec_api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
        v.vt = VT_UI4; v.ulVal = fps * 2;
        HRESULT h4 = codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        std::fprintf(stderr, "[mirror] Pre-type ICodecAPI: lowLat=0x%lX bframes=0x%lX qvs=0x%lX gop=0x%lX\n", h1, h2, h3, h4);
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
    if (FAILED(mft->SetOutputType(0, out_type.Get(), 0))) return 11;

    ComPtr<IMFMediaType> in_type;
    MFCreateMediaType(&in_type);
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, out_w);
    MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, out_w, out_h);
    MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(mft->SetInputType(0, in_type.Get(), 0))) return 12;

    if (codec_api) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        HRESULT h1 = codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        HRESULT h2 = codec_api->SetValue(&CODECAPI_AVEncCommonRealTime, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        HRESULT h3 = codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
        v.vt = VT_UI4; v.ulVal = 0;
        HRESULT h4 = codec_api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
        std::fprintf(stderr, "[mirror] Post-type ICodecAPI: lowLat=0x%lX rt=0x%lX bframes=0x%lX qvs=0x%lX\n", h1, h2, h3, h4);
    }

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    // Reusable GDI-compatible desktop texture (keeps last desktop frame & allows fast cursor draw!)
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
    ComPtr<ID3D11Texture2D> last_bgra;
    ComPtr<ID3D11Texture2D> work_bgra;
    d3d->CreateTexture2D(&bgra_desc, nullptr, &last_bgra);
    d3d->CreateTexture2D(&bgra_desc, nullptr, &work_bgra);
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivdesc{};
    ivdesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> vp_in;
    vdev->CreateVideoProcessorInputView(work_bgra.Get(), vpenum.Get(), &ivdesc, &vp_in);
    bool has_first_frame = false;

    auto composite_cursor = [&]() {
        // Copy pristine desktop frame first so old cursor positions never smear.
        ctx->CopyResource(work_bgra.Get(), last_bgra.Get());
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
        ICONINFO ii{};
        int hot_x = 0, hot_y = 0;
        if (GetIconInfo(ci.hCursor, &ii)) {
            hot_x = (int)ii.xHotspot;
            hot_y = (int)ii.yHotspot;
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

    const DWORD frame_bytes = out_w * out_h * 3 / 2;
    const LONGLONG dur_hns = 10000000LL / fps;
    const auto period = std::chrono::microseconds(1000000 / fps);
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(max_s);
    auto last_encode_at = t0 - period;
    uint64_t frame_idx = 0;
    uint64_t frames_out = 0;
    double enc_ms_sum = 0.0, cap_ms_sum = 0.0;
    uint64_t stat_n = 0;

    auto drain_mft = [&]() {
        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(0, &osi);
        while (true) {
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
            if (pr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
            if (SUCCEEDED(pr) && odb.pSample) {
                ComPtr<IMFMediaBuffer> cont;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&cont))) {
                    BYTE* p = nullptr; DWORD len = 0;
                    if (SUCCEEDED(cont->Lock(&p, nullptr, &len)) && len > 0) {
                        uint8_t flg = contains_idr_or_sps(p, len) ? 0x01 : 0x00;
                        write_packet(p, (uint32_t)len, flg);
                        frames_out++;
                        cont->Unlock();
                    }
                }
            }
            if (odb.pEvents) odb.pEvents->Release();
            if (mft_provides && odb.pSample) odb.pSample->Release();
            if (FAILED(pr)) break;
        }
    };

    while (std::chrono::steady_clock::now() < deadline) {
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT ahr = dupl->AcquireNextFrame(8, &fi, &res);
        bool got_new_frame = false;
        if (ahr == DXGI_ERROR_ACCESS_LOST) {
            std::fprintf(stderr, "[mirror] DXGI_ERROR_ACCESS_LOST — recreating duplication\n");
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
        // Low-latency trigger: encode IMMEDIATELY when a new desktop frame arrives (capped by min_gap),
        // or refresh periodically when static so cursor movement stays live.
        const auto min_gap = std::chrono::microseconds(1000000 / (fps + 5));
        bool should_encode = has_first_frame && (
            (got_new_frame && (now - last_encode_at) >= min_gap) ||
            ((now - last_encode_at) >= period)
        );
        if (should_encode) {
            auto t_cap0 = std::chrono::steady_clock::now();
            // Force clean IDR on frame 0 via ICodecAPI.
            if (frame_idx == 0 && codec_api) {
                VARIANT v; VariantInit(&v);
                v.vt = VT_UI4; v.ulVal = 1;
                codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
            }

            composite_cursor();

            if (vp_in) {
                D3D11_VIDEO_PROCESSOR_STREAM stream{};
                stream.Enable = TRUE;
                stream.pInputSurface = vp_in.Get();
                RECT src_rc = { 0, 0, (LONG)src_w, (LONG)src_h };
                RECT dst_rc = { 0, 0, (LONG)out_w, (LONG)out_h };
                vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &src_rc);
                vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst_rc);
                vctx->VideoProcessorBlt(vp.Get(), vp_out.Get(), 0, 1, &stream);
            }

            ctx->CopyResource(nv12_cpu.Get(), nv12_gpu.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(nv12_cpu.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                ComPtr<IMFMediaBuffer> buf;
                MFCreateMemoryBuffer(frame_bytes, &buf);
                BYTE* dst = nullptr;
                buf->Lock(&dst, nullptr, nullptr);
                const uint8_t* src_y = static_cast<const uint8_t*>(mapped.pData);
                for (UINT32 y = 0; y < out_h; ++y) {
                    std::memcpy(dst + y * out_w, src_y + y * mapped.RowPitch, out_w);
                }
                const uint8_t* src_uv = src_y + (size_t)mapped.RowPitch * out_h;
                uint8_t* dst_uv = dst + (size_t)out_w * out_h;
                for (UINT32 y = 0; y < out_h / 2; ++y) {
                    std::memcpy(dst_uv + y * out_w, src_uv + y * mapped.RowPitch, out_w);
                }
                buf->Unlock();
                buf->SetCurrentLength(frame_bytes);
                ctx->Unmap(nv12_cpu.Get(), 0);

                ComPtr<IMFSample> sample;
                MFCreateSample(&sample);
                sample->AddBuffer(buf.Get());
                sample->SetSampleTime((LONGLONG)frame_idx * dur_hns);
                sample->SetSampleDuration(dur_hns);
                auto t_enc0 = std::chrono::steady_clock::now();
                double cap_ms = std::chrono::duration<double, std::milli>(t_enc0 - t_cap0).count();
                if (SUCCEEDED(mft->ProcessInput(0, sample.Get(), 0))) drain_mft();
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
            }
            last_encode_at = t_cap0;
        }
    }

    std::fprintf(stderr, "[mirror] Exiting cleanly after %llu frames\n", (unsigned long long)frame_idx);
    vp_in.Reset();
    vp_out.Reset();
    vp.Reset();
    vpenum.Reset();
    nv12_cpu.Reset();
    nv12_gpu.Reset();
    work_bgra.Reset();
    last_bgra.Reset();
    dupl.Reset();
    output1.Reset();
    output.Reset();
    vctx.Reset();
    vdev.Reset();
    ctx.Reset();
    d3d.Reset();
    codec_api.Reset();
    in_type.Reset();
    out_type.Reset();
    mft.Reset();
    MFShutdown();
    CoUninitialize();
    return 0;
}
