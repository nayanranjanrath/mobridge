#pragma once

#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "mobridge_ring.hpp"

namespace mobridge::audio {

static constexpr uint32_t kAudioRingMagic   = 0x3141424D; // "MBA1"
static constexpr uint32_t kAudioRingVersion = 1;
static constexpr size_t   kAudioRingBytes   = 131072;     // 128 KiB (power of 2)

// Cross-process shared-memory PCM ring buffer:
//   Writer: `mobridge_audio_host.exe` (receives encrypted USB Ch3 PCM from Android)
//   Reader: SYSVAD-derived WDM WaveRT virtual microphone driver (`MobileBridge Microphone`)
//           AND/OR `--monitor` WASAPI loopback verifier.
//
// Binary layout mirrors `mobridge_wavert_bridge.h` (pure C / WDM-safe) 1:1.
struct alignas(64) SharedAudioRing {
    uint32_t magic = kAudioRingMagic;
    uint32_t version = kAudioRingVersion;
    std::atomic<uint32_t> active{0};
    std::atomic<uint32_t> sample_rate_hz{48000};
    std::atomic<uint32_t> channels{1};
    std::atomic<uint32_t> bits_per_sample{16};
    std::atomic<int32_t>  gain_db{0};
    std::atomic<uint64_t> total_frames_in{0};
    std::atomic<uint64_t> total_bytes_in{0};
    mobridge::bridge::SpscAudioRing<kAudioRingBytes> pcm;
};

static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");
static_assert(std::atomic<size_t>::is_always_lock_free, "atomic<size_t> must be lock-free");
static_assert(offsetof(SharedAudioRing, pcm) == 64, "pcm ring offset must match C WDM header (64)");
static_assert(offsetof(mobridge::bridge::SpscAudioRing<kAudioRingBytes>, write_pos) == 0, "write_pos offset must be 0");
static_assert(offsetof(mobridge::bridge::SpscAudioRing<kAudioRingBytes>, read_pos) == 64, "read_pos offset must be 64");
static_assert(offsetof(mobridge::bridge::SpscAudioRing<kAudioRingBytes>, underruns) == 128, "underruns offset must be 128");
static_assert(offsetof(mobridge::bridge::SpscAudioRing<kAudioRingBytes>, overruns) == 192, "overruns offset must be 192");
static_assert(offsetof(mobridge::bridge::SpscAudioRing<kAudioRingBytes>, data) == 200,
              "SpscAudioRing::data offset must match C WDM header (200)");

static constexpr wchar_t kAudioRingDir[]  = L"C:\\ProgramData\\MoBridge";
static constexpr wchar_t kAudioRingPath[] = L"C:\\ProgramData\\MoBridge\\audio_ring.bin";

} // namespace mobridge::audio
