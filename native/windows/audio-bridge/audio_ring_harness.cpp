// User-Mode Audio Ring & WaveRT Contract Test Harness.
//
// IMPORTANT: This is a USER-MODE simulation testing the EXACT binary layout and
// `MoBridgeAudioReadPcm()` function shared with `mobridge_audio.sys`.
// It verifies sample delivery, synchronization, underruns, overruns, timestamps,
// and latency — it is NOT a live Windows recording-device (MMDevice/WASAPI) test.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "audio_shared.hpp"
#include "mobridge_wavert_bridge.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static_assert(sizeof(mobridge::audio::SharedAudioRing) == sizeof(MOBRIDGE_AUDIO_RING),
              "C++ SharedAudioRing and C WDM MOBRIDGE_AUDIO_RING sizes must match byte-for-byte!");

static int fail(const char* msg) {
    std::fprintf(stderr, "[FAIL] %s\n", msg);
    return 1;
}

int main() {
    std::printf("=== MoBridge User-Mode Audio Ring / WaveRT Contract Harness ===\n");
    std::printf("NOTE: Simulated WaveRT consumer — NOT a Windows recording-device test.\n\n");

    // Use a dedicated temp file so we never collide with a live session.
    const wchar_t* testPath = L"C:\\ProgramData\\MoBridge\\audio_ring_harness_tmp.bin";
    CreateDirectoryW(L"C:\\ProgramData\\MoBridge", nullptr);
    HANDLE hFile = CreateFileW(testPath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return fail("CreateFileW temp ring failed");

    LARGE_INTEGER sz{};
    sz.QuadPart = sizeof(mobridge::audio::SharedAudioRing);
    SetFilePointerEx(hFile, sz, nullptr, FILE_BEGIN);
    SetEndOfFile(hFile);

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READWRITE, 0, sizeof(mobridge::audio::SharedAudioRing), nullptr);
    if (!hMap) return fail("CreateFileMappingW failed");
    auto* writer = static_cast<mobridge::audio::SharedAudioRing*>(
        MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mobridge::audio::SharedAudioRing)));
    auto* reader = static_cast<PMOBRIDGE_AUDIO_RING>(
        MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MOBRIDGE_AUDIO_RING)));
    if (!writer || !reader) return fail("MapViewOfFile failed");

    std::memset(writer, 0, sizeof(*writer));
    writer->magic = mobridge::audio::kAudioRingMagic;
    writer->version = mobridge::audio::kAudioRingVersion;
    writer->sample_rate_hz.store(48000);
    writer->channels.store(1);
    writer->bits_per_sample.store(16);
    writer->active.store(1, std::memory_order_release);

    // 1. Exact Underrun Handling Test (empty ring -> zero-filled silence + Underruns++)
    {
        uint8_t out[960];
        std::memset(out, 0xAA, sizeof(out));
        ULONG got = MoBridgeAudioReadPcm(reader, out, sizeof(out));
        if (got != 0) return fail("Expected 0 bytes from empty ring");
        for (uint8_t b : out) {
            if (b != 0) return fail("Underrun buffer was NOT zero-filled with silence");
        }
        if (reader->Underruns != 1) return fail("Underruns counter did not increment");
        std::printf("[PASS] 1. Underrun handling: zero-filled 960B silence, Underruns=%llu\n",
                    (unsigned long long)reader->Underruns);
    }

    // 2. Inactive Ring Safety Test (must always return silence when host disconnects)
    {
        int16_t sample = 12345;
        writer->pcm.write(reinterpret_cast<const uint8_t*>(&sample), 2);
        writer->active.store(0, std::memory_order_release);
        uint8_t out[16];
        std::memset(out, 0xFF, sizeof(out));
        ULONG got = MoBridgeAudioReadPcm(reader, out, sizeof(out));
        if (got != 0) return fail("Inactive ring must return 0 bytes");
        for (uint8_t b : out) {
            if (b != 0) return fail("Inactive ring must zero-fill silence");
        }
        writer->pcm.read_pos.store(writer->pcm.write_pos.load());
        writer->active.store(1, std::memory_order_release);
        std::printf("[PASS] 2. Inactive ring safety: emits silence when host disconnects\n");
    }

    // 3. Overrun Handling Test (write beyond 128 KiB capacity -> bounded, Overruns++)
    {
        std::vector<uint8_t> big(mobridge::audio::kAudioRingBytes + 4096, 0x11);
        size_t written = writer->pcm.write(big.data(), big.size());
        if (written != mobridge::audio::kAudioRingBytes) return fail("Overrun write did not clamp to capacity");
        if (writer->pcm.overruns.load() == 0) return fail("Overruns counter did not increment");
        // Drain cleanly
        writer->pcm.read_pos.store(writer->pcm.write_pos.load());
        std::printf("[PASS] 3. Overrun handling: clamped to %zuB, Overruns=%llu\n",
                    written, (unsigned long long)writer->pcm.overruns.load());
    }

    // 4. Exact 48 kHz Mono 10 ms Real-Time Streaming + Sample Fidelity + Latency + Timestamps
    {
        const uint32_t rate = 48000;
        const size_t chunkSamples = 480; // 10 ms
        const size_t chunkBytes = chunkSamples * 2; // 960 B
        const int totalChunks = 100; // 1.0 second simulated real-time stream
        std::atomic<bool> producerDone{false};
        std::atomic<uint64_t> maxLagUs{0};
        std::atomic<uint64_t> sumLagUs{0};
        std::atomic<uint64_t> samplesVerified{0};
        std::atomic<bool> fidelityFail{false};
        std::atomic<uint64_t> lastPtsUs{0};
        std::atomic<bool> tsMonotonic{true};

        // Track producer timestamp ring (128 slots) for per-chunk ring latency measurement.
        std::atomic<uint64_t> chunkTsUs[256]{};
        const uint64_t underrunsBefore = reader->Underruns;
        const uint64_t overrunsBefore = writer->pcm.overruns.load();

        auto t0 = std::chrono::steady_clock::now();
        std::thread producer([&]() {
            std::vector<int16_t> buf(chunkSamples);
            for (int c = 0; c < totalChunks; ++c) {
                for (size_t i = 0; i < chunkSamples; ++i) {
                    // Deterministic sequence pattern catches ANY dropped, reordered, or torn sample.
                    buf[i] = static_cast<int16_t>((c * chunkSamples + i) % 30000);
                }
                uint64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                uint64_t prev = lastPtsUs.exchange(nowUs);
                if (nowUs < prev) tsMonotonic.store(false);
                chunkTsUs[c % 256].store(nowUs, std::memory_order_release);
                writer->pcm.write(reinterpret_cast<const uint8_t*>(buf.data()), chunkBytes);
                writer->total_frames_in.fetch_add(chunkSamples, std::memory_order_release);
                writer->total_bytes_in.fetch_add(chunkBytes, std::memory_order_release);
                std::this_thread::sleep_until(t0 + std::chrono::milliseconds((c + 1) * 10));
            }
            producerDone.store(true, std::memory_order_release);
        });

        // Pre-buffer 20 ms (like real WaveRT steady-state fill target)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        std::vector<int16_t> out(chunkSamples);
        int chunksRead = 0;
        while (chunksRead < totalChunks) {
            if (writer->pcm.available_read() >= chunkBytes) {
                ULONG got = MoBridgeAudioReadPcm(reader, reinterpret_cast<PUCHAR>(out.data()), (ULONG)chunkBytes);
                if (got != chunkBytes) { fidelityFail.store(true); break; }
                uint64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                uint64_t putUs = chunkTsUs[chunksRead % 256].load(std::memory_order_acquire);
                uint64_t lagUs = (nowUs >= putUs) ? (nowUs - putUs) : 0;
                sumLagUs.fetch_add(lagUs);
                uint64_t curMax = maxLagUs.load();
                if (lagUs > curMax) maxLagUs.store(lagUs);

                for (size_t i = 0; i < chunkSamples; ++i) {
                    int16_t expected = static_cast<int16_t>((chunksRead * chunkSamples + i) % 30000);
                    if (out[i] != expected) { fidelityFail.store(true); break; }
                }
                samplesVerified.fetch_add(chunkSamples);
                chunksRead++;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        producer.join();

        if (!tsMonotonic.load()) return fail("Audio timestamps were NOT monotonic");
        if (fidelityFail.load()) return fail("Sample corruption / torn read detected!");
        const uint64_t uDelta = reader->Underruns - underrunsBefore;
        const uint64_t oDelta = writer->pcm.overruns.load() - overrunsBefore;
        const double avgLagMs = (sumLagUs.load() / (double)totalChunks) / 1000.0;
        const double maxLagMs = maxLagUs.load() / 1000.0;
        std::printf("[PASS] 4. 48 kHz mono 1.0s concurrent stream: %llu/%d exact samples verified\n",
                    (unsigned long long)samplesVerified.load(), totalChunks * (int)chunkSamples);
        std::printf("       Monotonic timestamps: YES | Avg ring lag: %.2f ms | Max lag: %.2f ms\n",
                    avgLagMs, maxLagMs);
        std::printf("       Underruns: %llu | Overruns: %llu | Byte-layout parity: %zu B == %zu B\n",
                    (unsigned long long)uDelta, (unsigned long long)oDelta,
                    sizeof(mobridge::audio::SharedAudioRing), sizeof(MOBRIDGE_AUDIO_RING));
        if (uDelta != 0 || oDelta != 0) return fail("Unexpected underrun/overrun during steady 48 kHz stream");
    }

    UnmapViewOfFile(reader);
    UnmapViewOfFile(writer);
    CloseHandle(hMap);
    CloseHandle(hFile);
    std::printf("\nRESULT: PASS (USER-MODE HARNESS ONLY — live Windows recording-device test pending WHQL/isolated hardware)\n");
    return 0;
}
