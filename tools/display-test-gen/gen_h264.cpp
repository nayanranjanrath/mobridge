// Windows Media Foundation full-screen 1280x720@30 H.264 Annex-B test pattern generator.
// Renders via Win32 GDI (zero external dependencies):
//   - Full-screen 8-bar SMPTE-style color bars
//   - Calibration grid (80 px spacing) + exact outer border (0..1279 x 0..719)
//   - Corner crop markers (TL / TR / BL / BR)
//   - Text: resolution, FPS, codec, animated frame counter & timestamp
//   - Smoothly moving cyan/orange bouncing box (proves live animation)
// Converts RGB32 -> BT.601 NV12 with explicit stride checking and prints exact stream metadata.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "strmiids.lib")

using Microsoft::WRL::ComPtr;

static inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Accurate BT.601 studio-range RGB (BGRA top-down) -> NV12 conversion.
static void bgra_to_nv12(const uint8_t* bgra, int bgra_stride, uint8_t* nv12, int dst_stride, int w, int h) {
    uint8_t* y_plane = nv12;
    uint8_t* uv_plane = nv12 + (size_t)dst_stride * h;

    for (int y = 0; y < h; ++y) {
        const uint8_t* row = bgra + (size_t)y * bgra_stride;
        uint8_t* y_row = y_plane + (size_t)y * dst_stride;
        for (int x = 0; x < w; ++x) {
            int b = row[x * 4 + 0];
            int g = row[x * 4 + 1];
            int r = row[x * 4 + 2];
            y_row[x] = clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
    }

    for (int y = 0; y < h; y += 2) {
        const uint8_t* r0 = bgra + (size_t)y * bgra_stride;
        const uint8_t* r1 = bgra + (size_t)(y + 1) * bgra_stride;
        uint8_t* uv_row = uv_plane + (size_t)(y / 2) * dst_stride;
        for (int x = 0; x < w; x += 2) {
            int b = (r0[x * 4 + 0] + r0[(x + 1) * 4 + 0] + r1[x * 4 + 0] + r1[(x + 1) * 4 + 0]) >> 2;
            int g = (r0[x * 4 + 1] + r0[(x + 1) * 4 + 1] + r1[x * 4 + 1] + r1[(x + 1) * 4 + 1]) >> 2;
            int r = (r0[x * 4 + 2] + r0[(x + 1) * 4 + 2] + r1[x * 4 + 2] + r1[(x + 1) * 4 + 2]) >> 2;
            uv_row[x + 0] = clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128); // U (Cb)
            uv_row[x + 1] = clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128); // V (Cr)
        }
    }
}

static void draw_test_pattern(HDC dc, HFONT title_font, HFONT info_font, HFONT small_font,
                              int w, int h, int frame_idx, int total_frames, int fps) {
    // 1. Full-screen 8 color bars (classic high-contrast broadcast bars).
    const COLORREF bars[8] = {
        RGB(235, 235, 235), // White
        RGB(235, 235,  16), // Yellow
        RGB( 16, 235, 235), // Cyan
        RGB( 16, 235,  16), // Green
        RGB(235,  16, 235), // Magenta
        RGB(235,  16,  16), // Red
        RGB( 16,  16, 235), // Blue
        RGB( 24,  28,  36), // Dark Slate
    };
    const int bar_w = w / 8;
    for (int i = 0; i < 8; ++i) {
        HBRUSH br = CreateSolidBrush(bars[i]);
        RECT rc = { i * bar_w, 0, (i == 7) ? w : (i + 1) * bar_w, h };
        FillRect(dc, &rc, br);
        DeleteObject(br);
    }

    // 2. Crisp calibration grid every 80 px.
    HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(60, 60, 60));
    HGDIOBJ old_pen = SelectObject(dc, grid_pen);
    for (int x = 80; x < w; x += 80) {
        MoveToEx(dc, x, 0, nullptr);
        LineTo(dc, x, h);
    }
    for (int y = 80; y < h; y += 80) {
        MoveToEx(dc, 0, y, nullptr);
        LineTo(dc, w, y);
    }
    SelectObject(dc, old_pen);
    DeleteObject(grid_pen);

    // 3. Lower dark info band (easier text readability).
    RECT band = { 0, h - 180, w, h };
    HBRUSH band_br = CreateSolidBrush(RGB(14, 18, 26));
    FillRect(dc, &band, band_br);
    DeleteObject(band_br);

    // 4. Exact outer border right on edges (detects any cropping instantly).
    HPEN border_pen = CreatePen(PS_SOLID, 6, RGB(255, 255, 255));
    old_pen = SelectObject(dc, border_pen);
    HGDIOBJ old_br = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 3, 3, w - 3, h - 3);
    SelectObject(dc, old_br);
    SelectObject(dc, old_pen);
    DeleteObject(border_pen);

    // 5. Center crosshair.
    HPEN cross_pen = CreatePen(PS_SOLID, 3, RGB(255, 255, 255));
    old_pen = SelectObject(dc, cross_pen);
    MoveToEx(dc, w / 2 - 40, h / 2, nullptr); LineTo(dc, w / 2 + 40, h / 2);
    MoveToEx(dc, w / 2, h / 2 - 40, nullptr); LineTo(dc, w / 2, h / 2 + 40);
    SelectObject(dc, old_pen);
    DeleteObject(cross_pen);

    // 6. Smoothly moving bouncing object (large 120x80 bright box + inner diamond).
    int bx = 60 + (int)((w - 240) * (0.5 + 0.5 * std::sin(2.0 * 3.14159265 * frame_idx / total_frames)));
    int by = 110 + (int)(260 * (0.5 + 0.5 * std::cos(4.0 * 3.14159265 * frame_idx / total_frames)));
    RECT mov = { bx, by, bx + 130, by + 90 };
    HBRUSH mov_br = CreateSolidBrush(RGB(255, 110, 0));
    FillRect(dc, &mov, mov_br);
    DeleteObject(mov_br);
    HPEN mov_pen = CreatePen(PS_SOLID, 4, RGB(0, 255, 255));
    old_pen = SelectObject(dc, mov_pen);
    old_br = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, mov.left, mov.top, mov.right, mov.bottom);
    SelectObject(dc, old_br);
    SelectObject(dc, old_pen);
    DeleteObject(mov_pen);

    // 7. Center dark badge + high-contrast text overlay.
    RECT badge = { 210, 200, w - 210, 410 };
    HBRUSH badge_br = CreateSolidBrush(RGB(12, 16, 24));
    FillRect(dc, &badge, badge_br);
    DeleteObject(badge_br);
    HPEN bpen = CreatePen(PS_SOLID, 3, RGB(56, 189, 248));
    old_pen = SelectObject(dc, bpen);
    old_br = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, badge.left, badge.top, badge.right, badge.bottom);
    SelectObject(dc, old_br);
    SelectObject(dc, old_pen);
    DeleteObject(bpen);

    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ old_font = SelectObject(dc, title_font);
    SetTextColor(dc, RGB(56, 189, 248));
    const wchar_t* title = L"MOBRIDGE DISPLAY TEST";
    TextOutW(dc, 285, 224, title, (int)wcslen(title));

    SelectObject(dc, info_font);
    SetTextColor(dc, RGB(240, 246, 252));
    wchar_t line1[128], line2[128], line3[128];
    swprintf_s(line1, L"RES: %d x %d  |  %d FPS  |  H.264 NV12", w, h, fps);
    swprintf_s(line2, L"FRAME: %03d / %03d   |   T = %.2f s", frame_idx + 1, total_frames, (double)frame_idx / fps);
    swprintf_s(line3, L"USB-ONLY SYNTHETIC PATTERN (NOT WINDOWS DESKTOP YET)");
    TextOutW(dc, 270, 290, line1, (int)wcslen(line1));
    SetTextColor(dc, RGB(134, 239, 172));
    TextOutW(dc, 270, 344, line2, (int)wcslen(line2));

    SelectObject(dc, small_font);
    SetTextColor(dc, RGB(253, 230, 138));
    TextOutW(dc, 235, h - 108, line3, (int)wcslen(line3));

    // 8. Corner markers (proves full uncropped visible area).
    SetTextColor(dc, RGB(255, 255, 255));
    RECT corner_bg[] = {
        { 12, 12, 110, 48 },
        { w - 110, 12, w - 12, 48 },
        { 12, h - 48, 110, h - 12 },
        { w - 110, h - 48, w - 12, h - 12 },
    };
    const wchar_t* corner_txt[] = { L"TL 0,0", L"TR W", L"BL H", L"BR MAX" };
    HBRUSH cbr = CreateSolidBrush(RGB(0, 0, 0));
    for (int i = 0; i < 4; ++i) {
        FillRect(dc, &corner_bg[i], cbr);
        TextOutW(dc, corner_bg[i].left + 10, corner_bg[i].top + 6, corner_txt[i], (int)wcslen(corner_txt[i]));
    }
    DeleteObject(cbr);
    SelectObject(dc, old_font);
}

int main(int argc, char** argv) {
    const char* out_path = (argc > 1) ? argv[1] : "sample_720p30.h264";
    const UINT32 W = 1280, H = 720, FPS = 30, NUM_FRAMES = 90;

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::fprintf(stderr, "MFStartup failed\n");
        return 1;
    }

    // Create top-down 32-bit DIB section for GDI rendering.
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)W;
    bmi.bmiHeader.biHeight = -(LONG)H; // negative = top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* dib_bits = nullptr;
    HDC mem_dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    HGDIOBJ old_bmp = SelectObject(mem_dc, bmp);

    HFONT title_font = CreateFontW(46, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HFONT info_font = CreateFontW(34, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Consolas");
    HFONT small_font = CreateFontW(26, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr, &out_info, &activates, &count);
    if (FAILED(hr) || count == 0) {
        std::fprintf(stderr, "No H.264 encoder MFT found (hr=0x%08lX count=%u)\n", hr, count);
        return 2;
    }

    ComPtr<IMFTransform> mft;
    hr = activates[0]->ActivateObject(IID_PPV_ARGS(&mft));
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    if (FAILED(hr)) return 3;

    ComPtr<IMFMediaType> out_type;
    MFCreateMediaType(&out_type);
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out_type->SetUINT32(MF_MT_AVG_BITRATE, 2200000);
    out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, W, H);
    MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, FPS, 1);
    MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
    if (FAILED(mft->SetOutputType(0, out_type.Get(), 0))) return 4;

    ComPtr<IMFMediaType> in_type;
    MFCreateMediaType(&in_type);
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, W);
    MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, W, H);
    MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, FPS, 1);
    MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(mft->SetInputType(0, in_type.Get(), 0))) return 5;

    UINT32 negotiated_stride = W;
    in_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &negotiated_stride);
    std::printf("Encoder config: visible=%ux%u fps=%u format=NV12 stride=%u slice_h=%u\n",
                W, H, FPS, negotiated_stride, H);

    ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(mft.As(&codec_api))) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_UI4; v.ulVal = 30;
        codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    FILE* fp = nullptr;
    if (fopen_s(&fp, out_path, "wb") != 0 || !fp) return 6;

    const DWORD frame_bytes = (DWORD)(negotiated_stride * H * 3 / 2);
    const LONGLONG dur_hns = 10000000LL / FPS;
    size_t total_written = 0;
    int encoded_frames = 0;

    auto drain = [&]() {
        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(0, &osi);
        while (true) {
            ComPtr<IMFSample> out_sample;
            ComPtr<IMFMediaBuffer> out_buf;
            MFT_OUTPUT_DATA_BUFFER odb{};
            bool mft_provides = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
            if (!mft_provides) {
                MFCreateSample(&out_sample);
                MFCreateMemoryBuffer(osi.cbSize ? osi.cbSize : (W * H), &out_buf);
                out_sample->AddBuffer(out_buf.Get());
                odb.pSample = out_sample.Get();
            }
            DWORD status = 0;
            HRESULT pr = mft->ProcessOutput(0, 1, &odb, &status);
            if (pr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
            if (SUCCEEDED(pr) && odb.pSample) {
                ComPtr<IMFMediaBuffer> contiguous;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&contiguous))) {
                    BYTE* p = nullptr; DWORD len = 0;
                    if (SUCCEEDED(contiguous->Lock(&p, nullptr, &len)) && len > 0) {
                        std::fwrite(p, 1, len, fp);
                        total_written += len;
                        encoded_frames++;
                        contiguous->Unlock();
                    }
                }
            }
            if (odb.pEvents) odb.pEvents->Release();
            if (mft_provides && odb.pSample) odb.pSample->Release();
            if (FAILED(pr)) break;
        }
    };

    for (UINT32 i = 0; i < NUM_FRAMES; ++i) {
        draw_test_pattern(mem_dc, title_font, info_font, small_font, (int)W, (int)H, (int)i, (int)NUM_FRAMES, (int)FPS);
        ComPtr<IMFMediaBuffer> buf;
        MFCreateMemoryBuffer(frame_bytes, &buf);
        BYTE* ptr = nullptr;
        buf->Lock(&ptr, nullptr, nullptr);
        bgra_to_nv12(static_cast<const uint8_t*>(dib_bits), (int)(W * 4), ptr, (int)negotiated_stride, (int)W, (int)H);
        buf->Unlock();
        buf->SetCurrentLength(frame_bytes);

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime((LONGLONG)i * dur_hns);
        sample->SetSampleDuration(dur_hns);
        if (SUCCEEDED(mft->ProcessInput(0, sample.Get(), 0))) drain();
    }
    mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drain();
    std::fclose(fp);

    SelectObject(mem_dc, old_bmp);
    DeleteObject(bmp);
    DeleteObject(title_font);
    DeleteObject(info_font);
    DeleteObject(small_font);
    DeleteDC(mem_dc);

    codec_api.Reset();
    in_type.Reset();
    out_type.Reset();
    mft.Reset();
    MFShutdown();
    CoUninitialize();

    std::printf("Generated %s: %d frames, %zu bytes\n", out_path, encoded_frames, total_written);
    return (encoded_frames > 0 && total_written > 0) ? 0 : 7;
}
