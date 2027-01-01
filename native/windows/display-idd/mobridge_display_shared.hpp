#pragma once
/*++
 * MoBridge Phase 5 — Session 0 Shared Keyed-Mutex NT Texture Broker Contract
 *
 * Shared between:
 *   - Producer: `mobridge_display.dll` (`IddCx 1.6` / `UMDF 2.35`, Session 0)
 *   - Consumer: User-session hardware H.264 encoder (Direct3D 11 / Quick Sync / NVENC / AMF)
 *
 * Synchronization discipline (ZERO CPU readback, ZERO DWM stalls):
 *   - Texture flags: `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`
 *   - Key 0 -> owned by Producer (`IddCx` swap-chain worker):
 *       AcquireSync(0, 2 ms) -> CopyResource(sharedTex, srcTex) -> bump FrameSequence/PtsHns
 *       -> ReleaseSync(1) -> SetEvent(hFrameEvent)
 *   - Key 1 -> owned by Consumer (user-session HW encoder):
 *       Wait(hFrameEvent) -> AcquireSync(1, 20 ms) -> encode GPU surface directly
 *       -> ReleaseSync(0)
 *   - If consumer lags or is detached, Producer skips (timeout 2 ms) so Windows Extend Mode
 *     stays smooth and never stalls desktop composition.
 *   - On mode/resolution change, Producer tears down old NT handle, increments `Generation`,
 *     creates the new sized texture, and publishes the updated metadata.
 --*/

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace mobridge::display {

static constexpr uint32_t kBrokerMagic   = 0x3144424D; // "MBD1"
static constexpr uint32_t kBrokerVersion = 1;

static constexpr uint64_t kKeyProducer = 0;
static constexpr uint64_t kKeyConsumer = 1;

static constexpr wchar_t kBrokerMapName[]   = L"Global\\MoBridgeDisplayBrokerV1";
static constexpr wchar_t kBrokerTexName[]   = L"Global\\MoBridgeDisplayTexV1";
static constexpr wchar_t kBrokerEventName[] = L"Global\\MoBridgeDisplayFrameEventV1";

// Local-namespace names for safe unprivileged user-mode harness verification.
static constexpr wchar_t kLocalMapName[]    = L"Local\\MoBridgeDisplayBrokerTestV1";
static constexpr wchar_t kLocalTexName[]    = L"Local\\MoBridgeDisplayTexTestV1";
static constexpr wchar_t kLocalEventName[]  = L"Local\\MoBridgeDisplayFrameEventTestV1";

// Least-privilege SDDL: SYSTEM & Administrators full, Interactive Users & LocalService read/write
// needed for Session 0 UMDF <-> user-session keyed-mutex handoff (tightened by installer in Phase 8).
static constexpr wchar_t kBrokerSddl[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)(A;;GRGW;;;LS)";

struct alignas(64) DisplayBrokerControl {
    uint32_t magic = kBrokerMagic;
    uint32_t version = kBrokerVersion;
    std::atomic<uint32_t> active{0};
    std::atomic<uint32_t> generation{0};
    std::atomic<uint32_t> width{0};
    std::atomic<uint32_t> height{0};
    std::atomic<uint32_t> dxgi_format{0}; // DXGI_FORMAT_B8G8R8A8_UNORM = 87
    std::atomic<uint32_t> adapter_luid_low{0};
    std::atomic<int32_t>  adapter_luid_high{0};
    std::atomic<uint64_t> frame_sequence{0};
    std::atomic<uint64_t> pts_hns{0};
    std::atomic<uint64_t> frames_dropped_busy{0};
    std::atomic<uint64_t> frames_published{0};
    std::atomic<uint64_t> last_copy_us{0};
    wchar_t texture_name[64]{};
};

static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");
static_assert(sizeof(DisplayBrokerControl) >= 192, "unexpected broker header size");

} // namespace mobridge::display
