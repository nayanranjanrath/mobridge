// MoBridge Phase 4 User-Mode Virtual Microphone Host Bridge.
//
// Responsibilities:
//   1. Creates/maps C:\ProgramData\MoBridge\audio_ring.bin with exact least-privilege SDDL
//      (SYSTEM, Administrators, current user SID full; LocalService read-only; refuses symlinks).
//   2. Reads framed PCM s16le packets from stdin:
//        [u32 LE byte_len][u32 LE sample_rate_hz][u8 channels][i8 gain_db][PCM bytes]
//   3. Applies linear gain (with int16 saturation) and pushes into the wait-free SPSC ring
//      buffer ready for the SYSVAD-based WaveRT virtual microphone driver (`MobileBridge Microphone`).
//   4. Keeps audio latency bounded (drops oldest samples cleanly if backlog > 80 ms).
//   5. Optional `--monitor`: plays live ring output through the default Windows output device
//      via WASAPI shared mode so phone mic audio quality can be verified immediately before WDK install.
//   6. `--self-test <secs>`: feeds a gentle 440 Hz test tone into the ring to validate real-time IPC.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <sddl.h>
#include <wrl/client.h>

#include "audio_shared.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::ComPtr;
using namespace mobridge::audio;

static std::atomic<bool> g_stop{false};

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
            const wchar_t* ls_rights = for_dir ? L"GRGX" : L"GR";
            swprintf_s(out, out_chars, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%s)(A;;%s;;;LS)", sid_str, ls_rights);
            LocalFree(sid_str);
            ok = true;
        }
    }
    CloseHandle(tok);
    return ok;
}

static bool create_audio_ring(HANDLE& hFile, HANDLE& hMap, SharedAudioRing*& ring) {
    wchar_t dir_sddl[256]{};
    wchar_t file_sddl[256]{};
    if (!build_restricted_sddl(dir_sddl, 256, true) || !build_restricted_sddl(file_sddl, 256, false)) {
        std::fprintf(stderr, "[audio_host] Failed to resolve current user SID\n");
        return false;
    }

    PSECURITY_DESCRIPTOR dir_sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(dir_sddl, SDDL_REVISION_1, &dir_sd, nullptr)) {
        SECURITY_ATTRIBUTES dir_sa{ sizeof(dir_sa), dir_sd, FALSE };
        CreateDirectoryW(kAudioRingDir, &dir_sa);
        SetFileSecurityW(kAudioRingDir, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, dir_sd);
        LocalFree(dir_sd);
    }

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(file_sddl, SDDL_REVISION_1, &sd, nullptr)) {
        std::fprintf(stderr, "[audio_host] ConvertStringSecurityDescriptor failed err=%lu\n", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };
    hFile = CreateFileW(kAudioRingPath, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        &sa, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        SetFileSecurityW(kAudioRingPath, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd);
    }
    LocalFree(sd);
    if (hFile == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "[audio_host] CreateFileW failed err=%lu\n", GetLastError());
        return false;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(hFile, &fi) ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        std::fprintf(stderr, "[audio_host] Refusing symlink/reparse point at audio ring path\n");
        CloseHandle(hFile);
        hFile = INVALID_HANDLE_VALUE;
        return false;
    }

    LARGE_INTEGER sz{};
    sz.QuadPart = sizeof(SharedAudioRing);
    SetFilePointerEx(hFile, sz, nullptr, FILE_BEGIN);
    SetEndOfFile(hFile);

    hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, 0, sizeof(SharedAudioRing), nullptr);
    if (!hMap) {
        std::fprintf(stderr, "[audio_host] CreateFileMappingW failed err=%lu\n", GetLastError());
        CloseHandle(hFile);
        return false;
    }
    ring = static_cast<SharedAudioRing*>(MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedAudioRing)));
    if (!ring) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        return false;
    }

    ring->magic = kAudioRingMagic;
    ring->version = kAudioRingVersion;
    ring->sample_rate_hz.store(48000, std::memory_order_relaxed);
    ring->channels.store(1, std::memory_order_relaxed);
    ring->bits_per_sample.store(16, std::memory_order_relaxed);
    ring->gain_db.store(0, std::memory_order_relaxed);
    ring->total_frames_in.store(0, std::memory_order_relaxed);
    ring->total_bytes_in.store(0, std::memory_order_relaxed);
    ring->pcm.write_pos.store(0, std::memory_order_relaxed);
    ring->pcm.read_pos.store(0, std::memory_order_relaxed);
    ring->pcm.underruns.store(0, std::memory_order_relaxed);
    ring->pcm.overruns.store(0, std::memory_order_relaxed);
    ring->active.store(1, std::memory_order_release);
    return true;
}

static void apply_gain_s16(uint8_t* pcm, size_t bytes, int gain_db, double& rms_acc, int16_t& peak_out, size_t& sample_count) {
    const float gain = (gain_db == 0) ? 1.0f : std::pow(10.0f, static_cast<float>(gain_db) / 20.0f);
    auto* samples = reinterpret_cast<int16_t*>(pcm);
    const size_t n = bytes / 2;
    for (size_t i = 0; i < n; ++i) {
        int32_t v = static_cast<int32_t>(std::lround(samples[i] * gain));
        v = std::clamp(v, -32768, 32767);
        samples[i] = static_cast<int16_t>(v);
        int16_t abs_v = static_cast<int16_t>(v == -32768 ? 32767 : (v < 0 ? -v : v));
        if (abs_v > peak_out) peak_out = abs_v;
        const double norm = static_cast<double>(v) / 32768.0;
        rms_acc += norm * norm;
    }
    sample_count += n;
}

// Optional live speaker monitor using WASAPI shared mode (lets users hear their phone mic immediately).
static void run_wasapi_monitor(SharedAudioRing* ring) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> ac;
    ComPtr<IAudioRenderClient> rc;
    WAVEFORMATEX* mix = nullptr;

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf()))) ||
        FAILED(ac->GetMixFormat(&mix))) {
        std::fprintf(stderr, "[audio_host] WASAPI monitor unavailable\n");
        CoUninitialize();
        return;
    }

    const REFERENCE_TIME hnsBuf = 400000; // 40 ms shared-mode buffer
    if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hnsBuf, 0, mix, nullptr)) ||
        FAILED(ac->GetService(IID_PPV_ARGS(&rc)))) {
        CoTaskMemFree(mix);
        std::fprintf(stderr, "[audio_host] WASAPI init failed\n");
        CoUninitialize();
        return;
    }

    UINT32 bufFrames = 0;
    ac->GetBufferSize(&bufFrames);
    const bool isFloat = (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
        (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    const uint32_t outCh = mix->nChannels;
    const uint32_t outRate = mix->nSamplesPerSec;
    ac->Start();
    std::fprintf(stderr, "[audio_host] WASAPI live monitor active (%u Hz, %u ch, float=%d)\n", outRate, outCh, (int)isFloat);

    std::vector<uint8_t> tmp(8192);
    while (!g_stop.load(std::memory_order_relaxed)) {
        UINT32 pad = 0;
        if (FAILED(ac->GetCurrentPadding(&pad))) break;
        UINT32 avail = bufFrames - pad;
        if (avail == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }
        const uint32_t inRate = std::max<uint32_t>(8000, ring->sample_rate_hz.load(std::memory_order_relaxed));
        const uint32_t inCh = std::max<uint32_t>(1, ring->channels.load(std::memory_order_relaxed));
        const size_t needInFrames = std::max<size_t>(1, (static_cast<size_t>(avail) * inRate + outRate / 2) / outRate);
        const size_t needBytes = std::min(tmp.size(), needInFrames * inCh * 2);
        ring->pcm.read(tmp.data(), needBytes);
        const auto* src = reinterpret_cast<const int16_t*>(tmp.data());
        const size_t gotFrames = needBytes / (inCh * 2);

        BYTE* dst = nullptr;
        if (SUCCEEDED(rc->GetBuffer(avail, &dst))) {
            if (isFloat) {
                auto* fdst = reinterpret_cast<float*>(dst);
                for (UINT32 i = 0; i < avail; ++i) {
                    size_t si = (gotFrames > 0) ? std::min(gotFrames - 1, (static_cast<size_t>(i) * gotFrames) / avail) : 0;
                    for (uint32_t c = 0; c < outCh; ++c) {
                        uint32_t sc = std::min(inCh - 1, c);
                        fdst[i * outCh + c] = (gotFrames > 0) ? (src[si * inCh + sc] / 32768.0f) : 0.0f;
                    }
                }
            } else {
                auto* idst = reinterpret_cast<int16_t*>(dst);
                for (UINT32 i = 0; i < avail; ++i) {
                    size_t si = (gotFrames > 0) ? std::min(gotFrames - 1, (static_cast<size_t>(i) * gotFrames) / avail) : 0;
                    for (uint32_t c = 0; c < outCh; ++c) {
                        uint32_t sc = std::min(inCh - 1, c);
                        idst[i * outCh + c] = (gotFrames > 0) ? src[si * inCh + sc] : 0;
                    }
                }
            }
            rc->ReleaseBuffer(avail, 0);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ac->Stop();
    CoTaskMemFree(mix);
    CoUninitialize();
}

static void run_stdin_pcm(SharedAudioRing* ring) {
    _setmode(_fileno(stdin), _O_BINARY);
    std::vector<uint8_t> buf;
    double rms_acc = 0.0;
    int16_t peak = 0;
    size_t samples = 0;
    uint64_t pkts = 0;
    auto last_log = std::chrono::steady_clock::now();

    while (true) {
        uint32_t len = 0;
        uint32_t rate = 0;
        uint8_t ch = 0;
        int8_t gain_db = 0;
        if (std::fread(&len, 4, 1, stdin) != 1) break;
        if (std::fread(&rate, 4, 1, stdin) != 1) break;
        if (std::fread(&ch, 1, 1, stdin) != 1) break;
        if (std::fread(&gain_db, 1, 1, stdin) != 1) break;
        if (len == 0 || len > 65536 || (len & 1) != 0) break;

        buf.resize(len);
        if (std::fread(buf.data(), 1, len, stdin) != len) break;

        if (rate >= 8000 && rate <= 96000) ring->sample_rate_hz.store(rate, std::memory_order_relaxed);
        if (ch == 1 || ch == 2) ring->channels.store(ch, std::memory_order_relaxed);
        ring->gain_db.store(gain_db, std::memory_order_relaxed);

        apply_gain_s16(buf.data(), len, gain_db, rms_acc, peak, samples);

        // Keep latency tight: never let stale audio pile up beyond ~80 ms when no reader is active.
        const size_t max_backlog = (std::max<size_t>(8000, rate) * std::max<size_t>(1, ch) * 2 * 80) / 1000;
        const size_t avail = ring->pcm.available_read();
        if (avail > max_backlog) {
            const size_t drop = avail - (max_backlog / 2);
            ring->pcm.read_pos.fetch_add(drop, std::memory_order_release);
        }

        ring->pcm.write(buf.data(), len);
        ring->total_frames_in.fetch_add(len / (std::max<size_t>(1, ch) * 2), std::memory_order_release);
        ring->total_bytes_in.fetch_add(len, std::memory_order_release);
        pkts++;

        auto now = std::chrono::steady_clock::now();
        if (now - last_log >= std::chrono::seconds(1)) {
            const double rms = (samples > 0) ? std::sqrt(rms_acc / samples) : 0.0;
            const double rms_dbfs = (rms > 1e-6) ? 20.0 * std::log10(rms) : -96.0;
            const double peak_dbfs = (peak > 0) ? 20.0 * std::log10(peak / 32768.0) : -96.0;
            std::fprintf(stderr,
                "[audio_host] %uHz %uch gain=%+ddB pkts=%llu rms=%.1fdBFS peak=%.1fdBFS ring=%zuB over=%llu under=%llu\n",
                rate, ch, (int)gain_db, (unsigned long long)pkts,
                rms_dbfs, peak_dbfs, ring->pcm.available_read(),
                (unsigned long long)ring->pcm.overruns.load(std::memory_order_relaxed),
                (unsigned long long)ring->pcm.underruns.load(std::memory_order_relaxed));
            rms_acc = 0.0; peak = 0; samples = 0;
            last_log = now;
        }
    }
    std::fprintf(stderr, "[audio_host] stdin-pcm exiting: pkts=%llu bytes=%llu\n",
                 (unsigned long long)pkts,
                 (unsigned long long)ring->total_bytes_in.load(std::memory_order_relaxed));
}

static void run_self_test(SharedAudioRing* ring, int secs) {
    const uint32_t rate = 48000;
    const size_t chunk_samples = rate / 100; // 10 ms = 480 samples
    std::vector<int16_t> tone(chunk_samples);
    double phase = 0.0;
    const double step = 2.0 * 3.14159265358979323846 * 440.0 / rate;
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(secs);
    uint64_t pkts = 0;
    while (std::chrono::steady_clock::now() < end && !g_stop.load()) {
        for (size_t i = 0; i < chunk_samples; ++i) {
            tone[i] = static_cast<int16_t>(std::sin(phase) * 6000.0);
            phase += step;
        }
        ring->pcm.write(reinterpret_cast<const uint8_t*>(tone.data()), tone.size() * 2);
        ring->total_frames_in.fetch_add(chunk_samples, std::memory_order_release);
        ring->total_bytes_in.fetch_add(tone.size() * 2, std::memory_order_release);
        pkts++;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr, "[audio_host] self-test done: pkts=%llu ring_avail=%zuB\n",
                 (unsigned long long)pkts, ring->pcm.available_read());
}

int main(int argc, char** argv) {
    bool stdin_pcm = false;
    bool self_test = false;
    bool monitor = false;
    int secs = 5;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--stdin-pcm") == 0) stdin_pcm = true;
        else if (std::strcmp(argv[i], "--monitor") == 0) monitor = true;
        else if (std::strcmp(argv[i], "--self-test") == 0) {
            self_test = true;
            if (i + 1 < argc) secs = std::atoi(argv[++i]);
        }
    }

    HANDLE hFile = INVALID_HANDLE_VALUE, hMap = nullptr;
    SharedAudioRing* ring = nullptr;
    if (!create_audio_ring(hFile, hMap, ring)) return 1;
    std::fprintf(stderr, "[audio_host] Shared audio ring active: %ls (%zu bytes PCM ring)\n",
                 kAudioRingPath, kAudioRingBytes);

    std::thread mon_thread;
    if (monitor) {
        mon_thread = std::thread(run_wasapi_monitor, ring);
    }

    if (stdin_pcm) run_stdin_pcm(ring);
    else if (self_test) run_self_test(ring, secs);

    g_stop.store(true);
    if (mon_thread.joinable()) mon_thread.join();

    ring->active.store(0, std::memory_order_release);
    UnmapViewOfFile(ring);
    CloseHandle(hMap);
    CloseHandle(hFile);
    return 0;
}
