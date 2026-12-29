// MoBridge Virtual Camera Host:
//   1. Creates/maps C:\ProgramData\MoBridge\cam_ring.bin with explicit Read ACL for LocalService (FrameServer.exe)
//   2. Creates & starts "MobileBridge Camera" via Windows 11 MFCreateVirtualCamera
//   3. Verifies enumeration via MFEnumDeviceSources
//   4. Either:
//        --self-test <secs> : writes animated NV12 color bars to prove live webcam output in OBS / Windows Camera
//        --stdin-h264 <secs>: reads framed H.264 Annex-B ([u32 LE len][u8 flags][AU]) from stdin,
//                             decodes via Windows MF H.264 decoder to NV12, and feeds the ring buffer!
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mfvirtualcamera.h>
#include <mferror.h>
#include <strmif.h>
#include <codecapi.h>
#include <sddl.h>
#include <wrl/client.h>

#include "cam_shared.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <thread>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfsensorgroup.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::ComPtr;
using namespace mobridge::cam;

static bool build_restricted_sddl(wchar_t* out, size_t out_chars, bool for_dir) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD needed = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
    std::vector<uint8_t> buf(needed);
    LPWSTR sid_str = nullptr;
    bool ok = false;
    if (GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        if (ConvertSidToStringSidW(tu->User.Sid, &sid_str)) {
            // Exact least-privilege ACL:
            //   SY (SYSTEM): Full, BA (Administrators): Full,
            //   <Current User SID ONLY>: Full,
            //   LS (LocalService / FrameServer.exe): Read+Traverse (dir) / Read-Only (file).
            const wchar_t* ls_rights = for_dir ? L"GRGX" : L"GR";
            swprintf_s(out, out_chars, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%s)(A;;%s;;;LS)", sid_str, ls_rights);
            LocalFree(sid_str);
            ok = true;
        }
    }
    CloseHandle(tok);
    return ok;
}

static bool create_shared_ring(HANDLE& hFile, HANDLE& hMap, SharedCameraRing*& ring) {
    wchar_t dir_sddl[256]{};
    wchar_t file_sddl[256]{};
    if (!build_restricted_sddl(dir_sddl, 256, true) || !build_restricted_sddl(file_sddl, 256, false)) {
        std::fprintf(stderr, "[cam_host] Failed to resolve current user SID\n");
        return false;
    }

    PSECURITY_DESCRIPTOR dir_sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(dir_sddl, SDDL_REVISION_1, &dir_sd, nullptr)) {
        SECURITY_ATTRIBUTES dir_sa{ sizeof(dir_sa), dir_sd, FALSE };
        CreateDirectoryW(kRingDir, &dir_sa);
        // Update existing dir DACL cleanly if directory already existed.
        SetFileSecurityW(kRingDir, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, dir_sd);
        LocalFree(dir_sd);
    }

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(file_sddl, SDDL_REVISION_1, &sd, nullptr)) {
        std::fprintf(stderr, "[cam_host] ConvertStringSecurityDescriptor failed err=%lu\n", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };

    hFile = CreateFileW(kRingPath, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        &sa, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        SetFileSecurityW(kRingPath, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd);
    }
    LocalFree(sd);
    if (hFile == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "[cam_host] CreateFileW failed err=%lu\n", GetLastError());
        return false;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(hFile, &fi) ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        std::fprintf(stderr, "[cam_host] Refusing symlink/reparse point at ring path\n");
        CloseHandle(hFile);
        hFile = INVALID_HANDLE_VALUE;
        return false;
    }

    LARGE_INTEGER sz{};
    sz.QuadPart = sizeof(SharedCameraRing);
    SetFilePointerEx(hFile, sz, nullptr, FILE_BEGIN);
    SetEndOfFile(hFile);

    hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, 0, sizeof(SharedCameraRing), nullptr);
    if (!hMap) {
        std::fprintf(stderr, "[cam_host] CreateFileMappingW failed err=%lu\n", GetLastError());
        CloseHandle(hFile);
        return false;
    }
    ring = static_cast<SharedCameraRing*>(MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedCameraRing)));
    if (!ring) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        return false;
    }
    ring->magic = kRingMagic;
    ring->version = kRingVersion;
    ring->latest_slot.store(0);
    ring->total_frames.store(0);
    for (uint32_t i = 0; i < kNumSlots; ++i) {
        ring->slots[i].hdr.sequence.store(0, std::memory_order_relaxed);
        ring->slots[i].hdr.valid = 0;
    }
    return true;
}

static void list_mf_cameras() {
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 1);
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devs = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(MFEnumDeviceSources(attr.Get(), &devs, &count))) {
        std::fprintf(stderr, "[cam_host] Enumerated %u video capture device(s):\n", count);
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr;
            UINT32 len = 0;
            if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
                std::fprintf(stderr, "  [%u] %ls\n", i, name);
                CoTaskMemFree(name);
            }
            devs[i]->Release();
        }
        CoTaskMemFree(devs);
    }
}

static void write_slot_nv12(SharedCameraRing* ring, const uint8_t* nv12, uint32_t w, uint32_t h, uint64_t pts_hns) {
    if (w == 0 || h == 0 || w > kMaxWidth || h > kMaxHeight) return;
    uint32_t next = (ring->latest_slot.load(std::memory_order_relaxed) + 1) % kNumSlots;
    FrameSlot& s = ring->slots[next];
    // Seqlock write begin: publish odd sequence number with release barrier before mutating payload.
    uint64_t seq = s.hdr.sequence.load(std::memory_order_relaxed);
    if ((seq & 1ULL) != 0) seq++;
    s.hdr.sequence.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    s.hdr.valid = 0;
    std::memcpy(s.nv12, nv12, (size_t)w * h * 3 / 2);
    s.hdr.width = w;
    s.hdr.height = h;
    s.hdr.stride = w;
    s.hdr.pts_hns = pts_hns;
    s.hdr.valid = 1;

    // Seqlock write end: publish even sequence number + advance latest_slot with release barrier.
    std::atomic_thread_fence(std::memory_order_release);
    s.hdr.sequence.store(seq + 2, std::memory_order_release);
    ring->total_frames.fetch_add(1, std::memory_order_release);
    ring->active_width.store(w, std::memory_order_relaxed);
    ring->active_height.store(h, std::memory_order_relaxed);
    ring->latest_slot.store(next, std::memory_order_release);
}

static void run_self_test(SharedCameraRing* ring, int secs) {
    const uint32_t w = 1280, h = 720;
    std::vector<uint8_t> buf((size_t)w * h * 3 / 2);
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(secs);
    uint64_t idx = 0;
    while (std::chrono::steady_clock::now() < end) {
        // Animated high-contrast color sweep proving live virtual camera frames!
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* row = buf.data() + (size_t)y * w;
            for (uint32_t x = 0; x < w; ++x) {
                row[x] = (uint8_t)(((x + idx * 12) % w) * 220 / w + 16);
            }
        }
        uint8_t* uv = buf.data() + (size_t)w * h;
        uint8_t u = (uint8_t)(60 + (idx * 3) % 140);
        uint8_t v = (uint8_t)(200 - (idx * 3) % 140);
        for (size_t i = 0; i < (size_t)w * h / 2; i += 2) {
            uv[i] = u;
            uv[i + 1] = v;
        }
        write_slot_nv12(ring, buf.data(), w, h, MFGetSystemTime());
        idx++;
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    std::fprintf(stderr, "[cam_host] Self-test finished: %llu frames written\n", (unsigned long long)idx);
}

static void run_stdin_h264(SharedCameraRing* ring) {
    _setmode(_fileno(stdin), _O_BINARY);
    MFT_REGISTER_TYPE_INFO in_info = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                         MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                         &in_info, nullptr, &acts, &count)) || count == 0) {
        std::fprintf(stderr, "[cam_host] No H.264 decoder MFT found\n");
        return;
    }
    ComPtr<IMFTransform> dec;
    acts[0]->ActivateObject(IID_PPV_ARGS(&dec));
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);

    // CRITICAL for low latency: disable internal H.264 DPB/reordering frame buffer (cuts 250-500 ms!).
    ComPtr<IMFAttributes> dec_attrs;
    if (SUCCEEDED(dec->GetAttributes(&dec_attrs))) {
        HRESULT lhr = dec_attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        std::fprintf(stderr, "[cam_host] Decoder MF_LOW_LATENCY hr=0x%08lX\n", lhr);
    }
    ComPtr<ICodecAPI> dec_api;
    if (SUCCEEDED(dec.As(&dec_api))) {
        VARIANT v; VariantInit(&v);
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        HRESULT chr = dec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        std::fprintf(stderr, "[cam_host] Decoder CODECAPI_AVLowLatencyMode hr=0x%08lX\n", chr);
    }

    ComPtr<IMFMediaType> in_mt;
    MFCreateMediaType(&in_mt);
    in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    dec->SetInputType(0, in_mt.Get(), 0);

    auto select_nv12_out = [&]() {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> out_mt;
            if (FAILED(dec->GetOutputAvailableType(0, i, &out_mt))) break;
            GUID sub{};
            if (SUCCEEDED(out_mt->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
                dec->SetOutputType(0, out_mt.Get(), 0);
                break;
            }
        }
    };
    select_nv12_out();
    dec->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    dec->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    uint32_t out_w = 800, out_h = 480;
    uint32_t vis_w = 800, vis_h = 480;
    std::vector<uint8_t> cropped_nv12;
    uint64_t decoded = 0;
    while (true) {
        uint32_t len = 0;
        uint8_t flags = 0;
        if (std::fread(&len, 4, 1, stdin) != 1) break;
        if (std::fread(&flags, 1, 1, stdin) != 1) break;
        if (len == 0 || len > 2 * 1024 * 1024) break;
        std::vector<uint8_t> au(len);
        if (std::fread(au.data(), 1, len, stdin) != len) break;

        ComPtr<IMFMediaBuffer> buf;
        MFCreateMemoryBuffer(len, &buf);
        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        std::memcpy(dst, au.data(), len);
        buf->Unlock();
        buf->SetCurrentLength(len);
        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(MFGetSystemTime());
        dec->ProcessInput(0, sample.Get(), 0);

        while (true) {
            MFT_OUTPUT_STREAM_INFO osi{};
            dec->GetOutputStreamInfo(0, &osi);
            ComPtr<IMFSample> os;
            ComPtr<IMFMediaBuffer> ob;
            MFT_OUTPUT_DATA_BUFFER odb{};
            bool mft_alloc = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
            if (!mft_alloc) {
                MFCreateSample(&os);
                MFCreateMemoryBuffer(osi.cbSize ? osi.cbSize : (1920 * 1080 * 3 / 2), &ob);
                os->AddBuffer(ob.Get());
                odb.pSample = os.Get();
            }
            DWORD status = 0;
            HRESULT hr = dec->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                select_nv12_out();
                ComPtr<IMFMediaType> cur;
                if (SUCCEEDED(dec->GetOutputCurrentType(0, &cur))) {
                    MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &out_w, &out_h);
                    vis_w = out_w;
                    vis_h = out_h;
                    // Respect H.264 crop aperture (e.g. 1920x1088 coded -> 1920x1080 visible!)
                    MFVideoArea aperture{};
                    UINT32 blob_sz = 0;
                    if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                               reinterpret_cast<UINT8*>(&aperture),
                                               sizeof(aperture), &blob_sz)) &&
                        blob_sz == sizeof(aperture) &&
                        aperture.Area.cx > 0 && aperture.Area.cy > 0) {
                        vis_w = static_cast<uint32_t>(aperture.Area.cx);
                        vis_h = static_cast<uint32_t>(aperture.Area.cy);
                    }
                    if (vis_w > kMaxWidth) vis_w = kMaxWidth;
                    if (vis_h > kMaxHeight) vis_h = kMaxHeight;
                    vis_w &= ~1U;
                    vis_h &= ~1U;
                    std::fprintf(stderr, "[cam_host] Decoded NV12 stream format: coded=%ux%u visible=%ux%u\n",
                                 out_w, out_h, vis_w, vis_h);
                }
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) break;
            if (odb.pSample) {
                ComPtr<IMFMediaBuffer> cont;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&cont))) {
                    BYTE* p = nullptr; DWORD plen = 0;
                    if (SUCCEEDED(cont->Lock(&p, nullptr, &plen)) && plen >= (DWORD)(out_w * out_h * 3 / 2)) {
                        const uint8_t* frame_ptr = p;
                        if (vis_w != out_w || vis_h != out_h) {
                            // Strip macroblock padding cleanly (e.g. 1920x1088 -> 1920x1080) with exact UV offset!
                            cropped_nv12.resize((size_t)vis_w * vis_h * 3 / 2);
                            for (uint32_t y = 0; y < vis_h; ++y) {
                                std::memcpy(cropped_nv12.data() + (size_t)y * vis_w,
                                            p + (size_t)y * out_w, vis_w);
                            }
                            const uint8_t* src_uv = p + (size_t)out_w * out_h;
                            uint8_t* dst_uv = cropped_nv12.data() + (size_t)vis_w * vis_h;
                            for (uint32_t y = 0; y < vis_h / 2; ++y) {
                                std::memcpy(dst_uv + (size_t)y * vis_w,
                                            src_uv + (size_t)y * out_w, vis_w);
                            }
                            frame_ptr = cropped_nv12.data();
                        }
                        write_slot_nv12(ring, frame_ptr, vis_w, vis_h, MFGetSystemTime());
                        decoded++;
                        if (decoded % 60 == 1) {
                            uint64_t sum = 0; uint8_t mn = 255, mx = 0;
                            size_t ylen = (size_t)vis_w * vis_h;
                            for (size_t k = 0; k < ylen; k += 64) {
                                uint8_t v = frame_ptr[k];
                                sum += v;
                                if (v < mn) mn = v;
                                if (v > mx) mx = v;
                            }
                            uint64_t cnt = (ylen + 63) / 64;
                            std::fprintf(stderr, "[cam_host] Frame #%llu %ux%u luma: min=%u avg=%llu max=%u\n",
                                         (unsigned long long)decoded, vis_w, vis_h, mn,
                                         (unsigned long long)(sum / cnt), mx);
                        }
                        cont->Unlock();
                    }
                }
            }
            if (odb.pEvents) odb.pEvents->Release();
            if (mft_alloc && odb.pSample) odb.pSample->Release();
        }
    }
    std::fprintf(stderr, "[cam_host] stdin-h264 exiting: decoded=%llu NV12 frames\n", (unsigned long long)decoded);
}

int main(int argc, char** argv) {
    int secs = 10;
    bool self_test = false;
    bool stdin_h264 = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0) {
            self_test = true;
            if (i + 1 < argc) secs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--stdin-h264") == 0) {
            stdin_h264 = true;
        }
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::fprintf(stderr, "[cam_host] MFStartup failed\n");
        return 1;
    }

    HANDLE hFile = INVALID_HANDLE_VALUE, hMap = nullptr;
    SharedCameraRing* ring = nullptr;
    if (!create_shared_ring(hFile, hMap, ring)) return 2;

    ComPtr<IMFVirtualCamera> vcam;
    HRESULT hr = MFCreateVirtualCamera(
        MFVirtualCameraType_SoftwareCameraSource,
        MFVirtualCameraLifetime_Session,
        MFVirtualCameraAccess_CurrentUser,
        kFriendlyName,
        kClsidStr,
        nullptr,
        0,
        &vcam);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[cam_host] MFCreateVirtualCamera failed hr=0x%08lX\n", hr);
        return 3;
    }
    hr = vcam->Start(nullptr);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[cam_host] vcam->Start() failed hr=0x%08lX\n", hr);
        return 4;
    }
    std::fprintf(stderr, "[cam_host] Started virtual camera: %ls\n", kFriendlyName);
    list_mf_cameras();

    if (stdin_h264) {
        run_stdin_h264(ring);
    } else if (self_test) {
        run_self_test(ring, secs);
    }

    vcam->Stop();
    vcam->Remove();
    vcam.Reset();
    UnmapViewOfFile(ring);
    CloseHandle(hMap);
    CloseHandle(hFile);
    MFShutdown();
    CoUninitialize();
    return 0;
}
