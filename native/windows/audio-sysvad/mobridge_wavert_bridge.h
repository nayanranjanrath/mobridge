#pragma once
/*
 * Pure C, WDM/kernel-safe (DISPATCH_LEVEL compatible) shared-memory reader
 * matching `mobridge::audio::SharedAudioRing` byte-for-byte.
 *
 * Used inside the SYSVAD-derived WaveRT capture miniport (`MobileBridge Microphone`)
 * once compiled with the Windows Driver Kit (WDK).
 *
 * Real-time guarantees:
 *   - Zero heap allocations
 *   - Zero locks, waits, or blocking I/O
 *   - Zero-fills silence on underrun (never replays stale PCM)
 */

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define MB_READ_ACQUIRE_SIZE_T(p)  ((SIZE_T)ReadAcquire64((LONG64 volatile*)(p)))
#define MB_READ_RELAXED_SIZE_T(p)  ((SIZE_T)(*(SIZE_T volatile*)(p)))
#define MB_WRITE_RELEASE_SIZE_T(p, v) WriteRelease64((LONG64 volatile*)(p), (LONG64)(v))
#define MB_INC_U64(p)              InterlockedIncrement64((LONG64 volatile*)(p))
#define MB_READ_U32(p)             ((ULONG)ReadAcquire((LONG volatile*)(p)))
#else
#include <stdint.h>
#include <string.h>
#include <windows.h>
#define MB_READ_ACQUIRE_SIZE_T(p)  ((SIZE_T)ReadAcquire64((LONG64 volatile*)(p)))
#define MB_READ_RELAXED_SIZE_T(p)  ((SIZE_T)(*(SIZE_T volatile*)(p)))
#define MB_WRITE_RELEASE_SIZE_T(p, v) WriteRelease64((LONG64 volatile*)(p), (LONG64)(v))
#define MB_INC_U64(p)              InterlockedIncrement64((LONG64 volatile*)(p))
#define MB_READ_U32(p)             ((ULONG)ReadAcquire((LONG volatile*)(p)))
#endif

#define MOBRIDGE_AUDIO_MAGIC      0x3141424DU /* "MBA1" */
#define MOBRIDGE_AUDIO_VERSION    1U
#define MOBRIDGE_AUDIO_RING_BYTES 131072U     /* 128 KiB power-of-2 */
#define MOBRIDGE_AUDIO_RING_MASK  (MOBRIDGE_AUDIO_RING_BYTES - 1U)

#define MOBRIDGE_AUDIO_RING_PATH_NT L"\\??\\C:\\ProgramData\\MoBridge\\audio_ring.bin"

typedef struct _MOBRIDGE_AUDIO_RING {
    ULONG    Magic;
    ULONG    Version;
    ULONG    Active;
    ULONG    SampleRateHz;
    ULONG    Channels;
    ULONG    BitsPerSample;
    LONG     GainDb;
    ULONG    Pad0;
    ULONG64  TotalFramesIn;
    ULONG64  TotalBytesIn;
    UCHAR    PadHdr[16];
    /* Mirrors mobridge::bridge::SpscAudioRing<131072> with 64-byte cacheline alignment */
    ULONG64  WritePos;
    UCHAR    PadW[56];
    ULONG64  ReadPos;
    UCHAR    PadR[56];
    ULONG64  Underruns;
    UCHAR    PadU[56];
    ULONG64  Overruns;
    UCHAR    Data[MOBRIDGE_AUDIO_RING_BYTES];
    UCHAR    PadTail[56]; /* Matches alignas(64) trailing padding of C++ SharedAudioRing */
} MOBRIDGE_AUDIO_RING, *PMOBRIDGE_AUDIO_RING;

#ifdef __cplusplus
#ifdef _KERNEL_MODE
static_assert(FIELD_OFFSET(MOBRIDGE_AUDIO_RING, WritePos) == 64, "WritePos offset must be 64");
static_assert(FIELD_OFFSET(MOBRIDGE_AUDIO_RING, Data) == 264, "Data offset must be 264");
#else
static_assert(offsetof(MOBRIDGE_AUDIO_RING, WritePos) == 64, "WritePos offset must be 64");
static_assert(offsetof(MOBRIDGE_AUDIO_RING, Data) == 264, "Data offset must be 264");
#endif
#endif

static __inline ULONG MoBridgeAudioReadPcm(
    _Inout_ PMOBRIDGE_AUDIO_RING Ring,
    _Out_writes_bytes_(Len) PUCHAR Dst,
    _In_ ULONG Len
) {
    if (!Ring || Ring->Magic != MOBRIDGE_AUDIO_MAGIC || Ring->Version != MOBRIDGE_AUDIO_VERSION ||
        MB_READ_U32(&Ring->Active) == 0) {
        RtlZeroMemory(Dst, Len);
        return 0;
    }

    SIZE_T r = MB_READ_RELAXED_SIZE_T(&Ring->ReadPos);
    SIZE_T w = MB_READ_ACQUIRE_SIZE_T(&Ring->WritePos);
    SIZE_T avail = w - r;
    ULONG toRead = (Len <= avail) ? Len : (ULONG)avail;
    ULONG idx = (ULONG)(r & MOBRIDGE_AUDIO_RING_MASK);
    ULONG first = MOBRIDGE_AUDIO_RING_BYTES - idx;

    if (toRead > 0) {
        if (toRead <= first) {
            RtlCopyMemory(Dst, Ring->Data + idx, toRead);
        } else {
            RtlCopyMemory(Dst, Ring->Data + idx, first);
            RtlCopyMemory(Dst + first, Ring->Data, toRead - first);
        }
    }
    if (toRead < Len) {
        RtlZeroMemory(Dst + toRead, Len - toRead);
        MB_INC_U64(&Ring->Underruns);
    }
    MB_WRITE_RELEASE_SIZE_T(&Ring->ReadPos, r + toRead);
    return toRead;
}
