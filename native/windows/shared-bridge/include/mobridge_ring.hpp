#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace mobridge::bridge {

/// Wait-free, lock-free single-producer single-consumer (SPSC) byte ring buffer
/// header designed for shared memory between the MoBridge Rust/C++ host service
/// and the SYSVAD-derived WaveRT virtual microphone driver.
///
/// Real-time safety rules:
/// - Zero heap allocations after mapping.
/// - Zero mutexes, waits, or blocking calls in `read()` / `write()`.
/// - `capacity` MUST be a power of two.
template <size_t CapacityBytes>
struct SpscAudioRing {
    static_assert((CapacityBytes & (CapacityBytes - 1)) == 0, "CapacityBytes must be power of 2");

    static constexpr size_t kMask = CapacityBytes - 1;

    alignas(64) std::atomic<size_t> write_pos{0};
    alignas(64) std::atomic<size_t> read_pos{0};
    alignas(64) std::atomic<uint64_t> underruns{0};
    alignas(64) std::atomic<uint64_t> overruns{0};
    uint8_t data[CapacityBytes]{};

    size_t available_read() const noexcept {
        const size_t w = write_pos.load(std::memory_order_acquire);
        const size_t r = read_pos.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t available_write() const noexcept {
        const size_t r = read_pos.load(std::memory_order_acquire);
        const size_t w = write_pos.load(std::memory_order_relaxed);
        return CapacityBytes - (w - r);
    }

    size_t write(const uint8_t* src, size_t len) noexcept {
        const size_t w = write_pos.load(std::memory_order_relaxed);
        const size_t r = read_pos.load(std::memory_order_acquire);
        const size_t free_bytes = CapacityBytes - (w - r);
        const size_t to_write = len <= free_bytes ? len : free_bytes;
        if (to_write < len) {
            overruns.fetch_add(1, std::memory_order_relaxed);
        }
        const size_t idx = w & kMask;
        const size_t first = CapacityBytes - idx;
        if (to_write <= first) {
            std::memcpy(data + idx, src, to_write);
        } else {
            std::memcpy(data + idx, src, first);
            std::memcpy(data, src + first, to_write - first);
        }
        write_pos.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    /// Reads up to `len` bytes into `dst`. On underrun, zero-fills the remainder
    /// (silence) instead of replaying stale samples.
    size_t read(uint8_t* dst, size_t len) noexcept {
        const size_t r = read_pos.load(std::memory_order_relaxed);
        const size_t w = write_pos.load(std::memory_order_acquire);
        const size_t avail = w - r;
        const size_t to_read = len <= avail ? len : avail;
        const size_t idx = r & kMask;
        const size_t first = CapacityBytes - idx;
        if (to_read <= first) {
            std::memcpy(dst, data + idx, to_read);
        } else {
            std::memcpy(dst, data + idx, first);
            std::memcpy(dst + first, data, to_read - first);
        }
        if (to_read < len) {
            std::memset(dst + to_read, 0, len - to_read);
            underruns.fetch_add(1, std::memory_order_relaxed);
        }
        read_pos.store(r + to_read, std::memory_order_release);
        return to_read;
    }
};

/// Shared-memory layout metadata for triple-buffered NV12 camera frames
/// read by `FrameServer.exe` (`NT AUTHORITY\LocalService`) and written by MoBridge host.
struct alignas(64) VideoFrameSlotHeader {
    uint64_t sequence = 0;
    uint64_t pts_hns = 0; // Media Foundation 100-ns units
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint16_t rotation_deg = 0;
    uint16_t pixel_format = 0; // 0 = NV12
};

/// Default SDDL granting read/write to Interactive User & SYSTEM, read-only to LocalService
/// (Windows Camera Frame Server). Tighten further with specific package/user SID in installer.
inline constexpr wchar_t kCameraSharedMemSddl[] =
    L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;LS)(A;;GA;;;IU)";

} // namespace mobridge::bridge
