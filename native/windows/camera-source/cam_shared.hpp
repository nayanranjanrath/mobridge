#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace mobridge::cam {

// Unique CLSID for MobileBridge Camera software source:
// {8E7B4D21-6C3A-4F92-9A55-D31E80A42B71}
static const GUID CLSID_MoBridgeCamSource = {
    0x8e7b4d21, 0x6c3a, 0x4f92, { 0x9a, 0x55, 0xd3, 0x1e, 0x80, 0xa4, 0x2b, 0x71 }
};
static constexpr wchar_t kClsidStr[] = L"{8E7B4D21-6C3A-4F92-9A55-D31E80A42B71}";
static constexpr wchar_t kFriendlyName[] = L"MobileBridge Camera";

// Fixed max slot dimensions supporting up to 1920x1080 NV12 cleanly (zero realloc).
static constexpr uint32_t kMaxWidth  = 1920;
static constexpr uint32_t kMaxHeight = 1080;
static constexpr uint32_t kSlotBytes = kMaxWidth * kMaxHeight * 3 / 2;
static constexpr uint32_t kNumSlots  = 3;
static constexpr uint32_t kRingMagic = 0x314D434D; // "MCM1"
static constexpr uint32_t kRingVersion = 2;        // v2: atomic seqlock per slot

struct alignas(64) FrameSlotHeader {
    // Atomic seqlock counter:
    //   odd  => writer currently updating slot (reader MUST skip/retry)
    //   even => consistent committed frame snapshot (reader checks seq1 == seq2)
    std::atomic<uint64_t> sequence{0};
    uint64_t pts_hns  = 0;
    uint32_t width    = 0;
    uint32_t height   = 0;
    uint32_t stride   = 0; // NV12 row stride (== width)
    uint32_t valid    = 0;
};

struct alignas(64) FrameSlot {
    FrameSlotHeader hdr;
    uint8_t nv12[kSlotBytes];
};

struct alignas(64) SharedCameraRing {
    uint32_t magic = kRingMagic;
    uint32_t version = kRingVersion;
    std::atomic<uint32_t> latest_slot{0};
    std::atomic<uint64_t> total_frames{0};
    std::atomic<uint32_t> active_width{1280};
    std::atomic<uint32_t> active_height{720};
    std::atomic<uint32_t> active_fps{30};
    FrameSlot slots[kNumSlots];
};

static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free for cross-process IPC");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free for cross-process IPC");

// Shared file-backed mapping path in ProgramData (ACL restricted to current user SID, SYSTEM,
// Administrators, and READ-ONLY LocalService for Windows Camera FrameServer.exe).
static constexpr wchar_t kRingPath[] = L"C:\\ProgramData\\MoBridge\\cam_ring.bin";
static constexpr wchar_t kRingDir[]  = L"C:\\ProgramData\\MoBridge";

} // namespace mobridge::cam
