/*++
 * MoBridge Virtual Microphone — Minimal Capture-Only WDM WaveRT Driver (`mobridge_audio.sys`)
 *
 * Architecture:
 *   - Derived directly from Microsoft PortCls WaveRT architecture (`SYSVAD` reference, MS-PL).
 *   - Exposes ONE capture endpoint only: "MobileBridge Microphone"
 *     (16-bit PCM, 48 kHz / 44.1 kHz / 16 kHz, mono/stereo).
 *   - Maps `\??\C:\ProgramData\MoBridge\audio_ring.bin` ONLY at PASSIVE_LEVEL via
 *     ZwCreateFile + ZwCreateSection + MmMapViewInSystemSpace (safe across process contexts!).
 *   - Reads lock-free PCM at DISPATCH_LEVEL inside the WaveRT timer DPC via `MoBridgeAudioReadPcm()`
 *     (zero heap allocations, zero locks, zero blocking I/O, silence-fills on underrun).
 *
 * Note: Loading this driver on Windows requires either EV + Attestation/WHQL signing OR a
 * dedicated test-signing dev/VM environment.
 --*/

#include <ntddk.h>
#include <initguid.h>
#include <portcls.h>
#include <stdunk.h>
#include <ks.h>
#include <ksmedia.h>

#include "mobridge_wavert_bridge.h"

extern "C" {
    extern POBJECT_TYPE* MmSectionObjectType;
}

#define MB_POOL_TAG 'AMBM'

// Unique category/name GUID for MobileBridge Microphone
// {A7F3C812-4D91-4B2E-9F64-2B8C5E1A7304}
static const GUID KSAUDFNAME_MOBRIDGE_MIC = {
    0xa7f3c812, 0x4d91, 0x4b2e, { 0x9f, 0x64, 0x2b, 0x8c, 0x5e, 0x1a, 0x73, 0x04 }
};

// ---------------------------------------------------------------------------
// Global kernel-space mapping of the shared PCM ring (managed at PASSIVE_LEVEL)
// ---------------------------------------------------------------------------
struct SharedRingMapping {
    KGUARDED_MUTEX Lock;
    BOOLEAN        LockInit;
    PVOID          SectionObj;
    PVOID          MappedBase;
    SIZE_T         ViewSize;
};

static SharedRingMapping g_RingMap = {};

static VOID MoBridgeRingEnsureMapped() {
    PAGED_CODE();
    if (!g_RingMap.LockInit) {
        KeInitializeGuardedMutex(&g_RingMap.Lock);
        g_RingMap.LockInit = TRUE;
    }

    KeAcquireGuardedMutex(&g_RingMap.Lock);
    if (g_RingMap.MappedBase != NULL) {
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    UNICODE_STRING path;
    RtlInitUnicodeString(&path, MOBRIDGE_AUDIO_RING_PATH_NT);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hFile = NULL;
    IO_STATUS_BLOCK iosb = {};
    NTSTATUS status = ZwOpenFile(
        &hFile,
        GENERIC_READ | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        &oa,
        &iosb,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT);
    if (!NT_SUCCESS(status)) {
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    FILE_BASIC_INFORMATION fbi = {};
    if (!NT_SUCCESS(ZwQueryInformationFile(hFile, &iosb, &fbi, sizeof(fbi), FileBasicInformation)) ||
        (fbi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        ZwClose(hFile);
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    HANDLE hSection = NULL;
    OBJECT_ATTRIBUTES soa;
    InitializeObjectAttributes(&soa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    LARGE_INTEGER maxSz = {};
    maxSz.QuadPart = (LONGLONG)sizeof(MOBRIDGE_AUDIO_RING);
    status = ZwCreateSection(
        &hSection,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        &soa,
        &maxSz,
        PAGE_READWRITE,
        SEC_COMMIT,
        hFile);
    if (!NT_SUCCESS(status)) {
        // Fallback read-only section if file ACL is read-only for SYSTEM
        status = ZwCreateSection(
            &hSection,
            SECTION_MAP_READ,
            &soa,
            &maxSz,
            PAGE_READONLY,
            SEC_COMMIT,
            hFile);
    }
    ZwClose(hFile);
    if (!NT_SUCCESS(status)) {
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    PVOID sectionObj = NULL;
    status = ObReferenceObjectByHandle(
        hSection,
        SECTION_MAP_READ,
        *MmSectionObjectType,
        KernelMode,
        &sectionObj,
        NULL);
    ZwClose(hSection);
    if (!NT_SUCCESS(status)) {
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    PVOID base = NULL;
    SIZE_T viewSize = sizeof(MOBRIDGE_AUDIO_RING);
    status = MmMapViewInSystemSpace(sectionObj, &base, &viewSize);
    if (!NT_SUCCESS(status) || viewSize < sizeof(MOBRIDGE_AUDIO_RING)) {
        if (base) MmUnmapViewInSystemSpace(base);
        ObDereferenceObject(sectionObj);
        KeReleaseGuardedMutex(&g_RingMap.Lock);
        return;
    }

    g_RingMap.SectionObj = sectionObj;
    g_RingMap.ViewSize = viewSize;
    InterlockedExchangePointer(&g_RingMap.MappedBase, base);
    KeReleaseGuardedMutex(&g_RingMap.Lock);
}

static VOID MoBridgeRingUnmap() {
    PAGED_CODE();
    if (!g_RingMap.LockInit) return;
    KeAcquireGuardedMutex(&g_RingMap.Lock);
    PVOID base = InterlockedExchangePointer(&g_RingMap.MappedBase, NULL);
    PVOID sec = g_RingMap.SectionObj;
    g_RingMap.SectionObj = NULL;
    g_RingMap.ViewSize = 0;
    KeReleaseGuardedMutex(&g_RingMap.Lock);

    if (base) MmUnmapViewInSystemSpace(base);
    if (sec) ObDereferenceObject(sec);
}

// ---------------------------------------------------------------------------
// Supported PCM Data Ranges (48 kHz / 44.1 kHz / 16 kHz, 16-bit, mono/stereo)
// ---------------------------------------------------------------------------
static KSDATARANGE MicBridgeRange = {
    sizeof(KSDATARANGE), 0, 0, 0,
    STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
    STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
    STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
};
static PKSDATARANGE MicBridgeRanges[] = { &MicBridgeRange };

static KSDATARANGE_AUDIO MicStreamRange = {
    {
        sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
    },
    2,     // Max channels (mono default, stereo supported)
    16,    // Min bits
    16,    // Max bits
    16000, // Min sample rate
    48000  // Max sample rate
};
static PKSDATARANGE MicStreamRanges[] = { (PKSDATARANGE)&MicStreamRange };

static PCPIN_DESCRIPTOR WavePins[] = {
    { // Pin 0: Bridge from topology
        0, 0, 0, NULL,
        { 0, NULL, 0, NULL, 1, MicBridgeRanges, KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 }
    },
    { // Pin 1: Capture streaming pin
        1, 1, 0, NULL,
        { 0, NULL, 0, NULL, 1, MicStreamRanges, KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, &KSAUDFNAME_MOBRIDGE_MIC, 0 }
    }
};

static PCNODE_DESCRIPTOR WaveNodes[] = {
    { 0, NULL, &KSNODETYPE_ADC, NULL }
};

static PCCONNECTION_DESCRIPTOR WaveConnections[] = {
    { PCFILTER_NODE, 0, 0, 1 },
    { 0, 0, PCFILTER_NODE, 1 }
};

static PCFILTER_DESCRIPTOR WaveFilterDesc = {
    0, NULL,
    sizeof(PCPIN_DESCRIPTOR), 2, WavePins,
    sizeof(PCNODE_DESCRIPTOR), 1, WaveNodes,
    2, WaveConnections,
    0, NULL
};

// Topology filter descriptor (single microphone input -> wave bridge)
static PCPIN_DESCRIPTOR TopoPins[] = {
    {
        0, 0, 0, NULL,
        { 0, NULL, 0, NULL, 1, MicBridgeRanges, KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_MICROPHONE, &KSAUDFNAME_MOBRIDGE_MIC, 0 }
    },
    {
        0, 0, 0, NULL,
        { 0, NULL, 0, NULL, 1, MicBridgeRanges, KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 }
    }
};

static PCCONNECTION_DESCRIPTOR TopoConnections[] = {
    { PCFILTER_NODE, 0, PCFILTER_NODE, 1 }
};

static PCFILTER_DESCRIPTOR TopoFilterDesc = {
    0, NULL,
    sizeof(PCPIN_DESCRIPTOR), 2, TopoPins,
    sizeof(PCNODE_DESCRIPTOR), 0, NULL,
    1, TopoConnections,
    0, NULL
};

// ---------------------------------------------------------------------------
// Minimal Topology Miniport
// ---------------------------------------------------------------------------
class CMoBridgeTopo final : public IMiniportTopology, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMoBridgeTopo);
    ~CMoBridgeTopo() = default;

    STDMETHODIMP Init(PUNKNOWN, PRESOURCELIST, PPORTTOPOLOGY) override {
        PAGED_CODE();
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetDescription(PPCFILTER_DESCRIPTOR* ppDesc) override {
        PAGED_CODE();
        *ppDesc = &TopoFilterDesc;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) override {
        PAGED_CODE();
        return STATUS_NOT_IMPLEMENTED;
    }
};

STDMETHODIMP CMoBridgeTopo::NonDelegatingQueryInterface(REFIID riid, PVOID* ppv) {
    PAGED_CODE();
    if (IsEqualGUIDAligned(riid, IID_IUnknown) || IsEqualGUIDAligned(riid, IID_IMiniport) ||
        IsEqualGUIDAligned(riid, IID_IMiniportTopology)) {
        *ppv = static_cast<IMiniportTopology*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    *ppv = NULL;
    return STATUS_NOINTERFACE;
}

// ---------------------------------------------------------------------------
// WaveRT Capture Stream (reads real PCM from shared ring at DISPATCH_LEVEL!)
// ---------------------------------------------------------------------------
class CMoBridgeWaveRTStream;

static VOID MoBridgeTimerDpc(PKDPC, PVOID DeferredContext, PVOID, PVOID);

class CMoBridgeWaveRTStream final : public IMiniportWaveRTStreamNotification, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMoBridgeWaveRTStream);
    ~CMoBridgeWaveRTStream();

    NTSTATUS Init(PPORTWAVERTSTREAM portStream, PKSDATAFORMAT fmt);

    // IMiniportWaveRTStream
    STDMETHODIMP SetFormat(PKSDATAFORMAT) override { PAGED_CODE(); return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP SetState(KSSTATE State) override;
    STDMETHODIMP GetPosition(PKSAUDIO_POSITION Position) override;
    STDMETHODIMP AllocateAudioBuffer(ULONG RequestedSize, PMDL* AudioBufferMdl, ULONG* ActualSize, ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType) override;
    STDMETHODIMP_(VOID) FreeAudioBuffer(PMDL AudioBufferMdl, ULONG BufferSize) override;
    STDMETHODIMP_(VOID) GetHWLatency(KSRTAUDIO_HWLATENCY* hwLatency) override;
    STDMETHODIMP GetPositionRegister(KSRTAUDIO_HWREGISTER* Register) override { (void)Register; return STATUS_NOT_SUPPORTED; }
    STDMETHODIMP GetClockRegister(KSRTAUDIO_HWREGISTER* Register) override { (void)Register; return STATUS_NOT_SUPPORTED; }

    // IMiniportWaveRTStreamNotification
    STDMETHODIMP AllocateBufferWithNotification(ULONG NotificationCount, ULONG RequestedSize, PMDL* AudioBufferMdl, ULONG* ActualSize, ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType) override;
    STDMETHODIMP_(VOID) FreeBufferWithNotification(PMDL AudioBufferMdl, ULONG BufferSize) override;
    STDMETHODIMP RegisterNotificationEvent(PKEVENT NotificationEvent) override;
    STDMETHODIMP UnregisterNotificationEvent(PKEVENT NotificationEvent) override;

    VOID OnTimerTick();

private:
    PPORTWAVERTSTREAM m_PortStream = NULL;
    BYTE*             m_DmaBuf = NULL;
    ULONG             m_DmaSize = 0;
    ULONG             m_BytesPerSec = 96000;
    ULONG             m_Channels = 1;
    ULONG             m_SampleRate = 48000;
    ULONG             m_NotifyCount = 0;
    ULONG             m_NotifyPos = 0;
    ULONG             m_WritePos = 0;
    ULONGLONG         m_LinearPos = 0;
    KSSTATE           m_State = KSSTATE_STOP;
    KSPIN_LOCK        m_Lock{};
    KTIMER            m_Timer{};
    KDPC              m_Dpc{};
    PKEVENT           m_NotifyEvent = NULL;
};

static VOID MoBridgeTimerDpc(PKDPC, PVOID ctx, PVOID, PVOID) {
    auto* self = static_cast<CMoBridgeWaveRTStream*>(ctx);
    if (self) self->OnTimerTick();
}

NTSTATUS CMoBridgeWaveRTStream::Init(PPORTWAVERTSTREAM portStream, PKSDATAFORMAT fmt) {
    PAGED_CODE();
    m_PortStream = portStream;
    KeInitializeSpinLock(&m_Lock);
    KeInitializeTimer(&m_Timer);
    KeInitializeDpc(&m_Dpc, MoBridgeTimerDpc, this);

    if (fmt && fmt->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEX)) {
        auto* wf = (PKSDATAFORMAT_WAVEFORMATEX)fmt;
        if (wf->WaveFormatEx.nSamplesPerSec >= 16000 && wf->WaveFormatEx.nSamplesPerSec <= 48000) {
            m_SampleRate = wf->WaveFormatEx.nSamplesPerSec;
        }
        if (wf->WaveFormatEx.nChannels == 1 || wf->WaveFormatEx.nChannels == 2) {
            m_Channels = wf->WaveFormatEx.nChannels;
        }
        m_BytesPerSec = m_SampleRate * m_Channels * 2;
    }

    // Attempt lazy mapping at PASSIVE_LEVEL whenever a recording app opens the mic!
    MoBridgeRingEnsureMapped();
    return STATUS_SUCCESS;
}

CMoBridgeWaveRTStream::~CMoBridgeWaveRTStream() {
    PAGED_CODE();
    KeCancelTimer(&m_Timer);
    KeFlushQueuedDpcs();
}

STDMETHODIMP CMoBridgeWaveRTStream::NonDelegatingQueryInterface(REFIID riid, PVOID* ppv) {
    PAGED_CODE();
    if (IsEqualGUIDAligned(riid, IID_IUnknown) ||
        IsEqualGUIDAligned(riid, IID_IMiniportWaveRTStream) ||
        IsEqualGUIDAligned(riid, IID_IMiniportWaveRTStreamNotification)) {
        *ppv = static_cast<IMiniportWaveRTStreamNotification*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    *ppv = NULL;
    return STATUS_NOINTERFACE;
}

STDMETHODIMP CMoBridgeWaveRTStream::AllocateAudioBuffer(
    ULONG RequestedSize, PMDL* AudioBufferMdl, ULONG* ActualSize,
    ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType) {
    PAGED_CODE();
    if (!m_PortStream || RequestedSize == 0) return STATUS_INVALID_PARAMETER;
    PMDL mdl = m_PortStream->AllocatePagesForMdl(PHYSICAL_ADDRESS{ 0 }, RequestedSize);
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
    m_DmaBuf = (BYTE*)m_PortStream->MapAllocatedPages(mdl, MmCached);
    if (!m_DmaBuf) {
        m_PortStream->FreePagesFromMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(m_DmaBuf, RequestedSize);
    m_DmaSize = RequestedSize;
    *AudioBufferMdl = mdl;
    *ActualSize = RequestedSize;
    *OffsetFromFirstPage = 0;
    *CacheType = MmCached;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) CMoBridgeWaveRTStream::FreeAudioBuffer(PMDL AudioBufferMdl, ULONG) {
    PAGED_CODE();
    KeCancelTimer(&m_Timer);
    KeFlushQueuedDpcs();
    if (m_DmaBuf && AudioBufferMdl && m_PortStream) {
        m_PortStream->UnmapAllocatedPages(m_DmaBuf, AudioBufferMdl);
        m_PortStream->FreePagesFromMdl(AudioBufferMdl);
    }
    m_DmaBuf = NULL;
    m_DmaSize = 0;
}

STDMETHODIMP CMoBridgeWaveRTStream::AllocateBufferWithNotification(
    ULONG NotificationCount, ULONG RequestedSize, PMDL* AudioBufferMdl,
    ULONG* ActualSize, ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType) {
    PAGED_CODE();
    m_NotifyCount = NotificationCount;
    return AllocateAudioBuffer(RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CMoBridgeWaveRTStream::FreeBufferWithNotification(PMDL AudioBufferMdl, ULONG BufferSize) {
    PAGED_CODE();
    m_NotifyCount = 0;
    FreeAudioBuffer(AudioBufferMdl, BufferSize);
}

STDMETHODIMP CMoBridgeWaveRTStream::RegisterNotificationEvent(PKEVENT evt) {
    PAGED_CODE();
    InterlockedExchangePointer((PVOID*)&m_NotifyEvent, evt);
    return STATUS_SUCCESS;
}

STDMETHODIMP CMoBridgeWaveRTStream::UnregisterNotificationEvent(PKEVENT evt) {
    PAGED_CODE();
    InterlockedCompareExchangePointer((PVOID*)&m_NotifyEvent, NULL, evt);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) CMoBridgeWaveRTStream::GetHWLatency(KSRTAUDIO_HWLATENCY* hwLatency) {
    PAGED_CODE();
    if (!hwLatency) return;
    hwLatency->FifoSize = (m_BytesPerSec / 100); // 10 ms FIFO
    hwLatency->ChipsetDelay = 0;
    hwLatency->CodecDelay = 0;
}

STDMETHODIMP CMoBridgeWaveRTStream::SetState(KSSTATE State) {
    PAGED_CODE();
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_Lock, &oldIrql);
    m_State = State;
    KeReleaseSpinLock(&m_Lock, oldIrql);

    if (State == KSSTATE_RUN) {
        MoBridgeRingEnsureMapped(); // Ensure ring is mapped if host started after boot!
        LARGE_INTEGER due;
        due.QuadPart = -100000LL; // 10 ms
        KeSetTimerEx(&m_Timer, due, 10, &m_Dpc);
    } else {
        KeCancelTimer(&m_Timer);
        if (State == KSSTATE_STOP) {
            KeAcquireSpinLock(&m_Lock, &oldIrql);
            m_WritePos = 0;
            m_LinearPos = 0;
            m_NotifyPos = 0;
            KeReleaseSpinLock(&m_Lock, oldIrql);
        }
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP CMoBridgeWaveRTStream::GetPosition(PKSAUDIO_POSITION Position) {
    if (!Position) return STATUS_INVALID_PARAMETER;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_Lock, &oldIrql);
    Position->PlayOffset = m_WritePos;
    Position->WriteOffset = m_WritePos;
    KeReleaseSpinLock(&m_Lock, oldIrql);
    return STATUS_SUCCESS;
}

VOID CMoBridgeWaveRTStream::OnTimerTick() {
    // Hard real-time DISPATCH_LEVEL callback: ZERO allocs, ZERO waits, ZERO I/O!
    KIRQL oldIrql;
    KeAcquireSpinLockAtDpcLevel(&m_Lock);
    if (m_State == KSSTATE_RUN && m_DmaBuf && m_DmaSize > 0) {
        ULONG chunk = (m_BytesPerSec / 100); // 10 ms chunk
        if (chunk > m_DmaSize) chunk = m_DmaSize;
        PMOBRIDGE_AUDIO_RING ring = (PMOBRIDGE_AUDIO_RING)g_RingMap.MappedBase;

        ULONG rem = chunk;
        ULONG off = m_WritePos;
        while (rem > 0) {
            ULONG run = min(rem, m_DmaSize - off);
            if (ring) {
                MoBridgeAudioReadPcm(ring, m_DmaBuf + off, run);
            } else {
                RtlZeroMemory(m_DmaBuf + off, run);
            }
            off = (off + run) % m_DmaSize;
            rem -= run;
        }
        m_WritePos = off;
        m_LinearPos += chunk;

        if (m_NotifyCount > 0 && m_NotifyEvent) {
            ULONG step = m_DmaSize / m_NotifyCount;
            m_NotifyPos += chunk;
            if (step > 0 && m_NotifyPos >= step) {
                m_NotifyPos %= step;
                KeSetEvent(m_NotifyEvent, 0, FALSE);
            }
        }
    }
    KeReleaseSpinLockFromDpcLevel(&m_Lock);
    (void)oldIrql;
}

// ---------------------------------------------------------------------------
// WaveRT Miniport
// ---------------------------------------------------------------------------
class CMoBridgeWaveRT final : public IMiniportWaveRT, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMoBridgeWaveRT);
    ~CMoBridgeWaveRT() = default;

    STDMETHODIMP Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) override {
        PAGED_CODE();
        MoBridgeRingEnsureMapped();
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetDescription(PPCFILTER_DESCRIPTOR* ppDesc) override {
        PAGED_CODE();
        *ppDesc = &WaveFilterDesc;
        return STATUS_SUCCESS;
    }
    STDMETHODIMP DataRangeIntersection(ULONG, PKSDATARANGE, PKSDATARANGE, ULONG, PVOID, PULONG) override {
        PAGED_CODE();
        return STATUS_NOT_IMPLEMENTED;
    }
    STDMETHODIMP NewStream(
        PMINIPORTWAVERTSTREAM* OutStream, PPORTWAVERTSTREAM PortStream,
        ULONG Pin, BOOLEAN Capture, PKSDATAFORMAT DataFormat) override {
        PAGED_CODE();
        if (Pin != 1 || !Capture || !OutStream) return STATUS_INVALID_PARAMETER;
        auto* s = new (NonPagedPoolNx, MB_POOL_TAG) CMoBridgeWaveRTStream(NULL);
        if (!s) return STATUS_INSUFFICIENT_RESOURCES;
        s->AddRef();
        NTSTATUS st = s->Init(PortStream, DataFormat);
        if (!NT_SUCCESS(st)) { s->Release(); return st; }
        *OutStream = static_cast<PMINIPORTWAVERTSTREAM>(s);
        return STATUS_SUCCESS;
    }
    STDMETHODIMP GetDeviceDescription(PDEVICE_DESCRIPTION DeviceDesc) override {
        PAGED_CODE();
        RtlZeroMemory(DeviceDesc, sizeof(DEVICE_DESCRIPTION));
        DeviceDesc->Version = DEVICE_DESCRIPTION_VERSION;
        DeviceDesc->Master = TRUE;
        DeviceDesc->ScatterGather = TRUE;
        DeviceDesc->Dma32BitAddresses = TRUE;
        DeviceDesc->Dma64BitAddresses = TRUE;
        DeviceDesc->InterfaceType = Internal;
        DeviceDesc->MaximumLength = 0x10000;
        return STATUS_SUCCESS;
    }
};

STDMETHODIMP CMoBridgeWaveRT::NonDelegatingQueryInterface(REFIID riid, PVOID* ppv) {
    PAGED_CODE();
    if (IsEqualGUIDAligned(riid, IID_IUnknown) || IsEqualGUIDAligned(riid, IID_IMiniport) ||
        IsEqualGUIDAligned(riid, IID_IMiniportWaveRT)) {
        *ppv = static_cast<IMiniportWaveRT*>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    *ppv = NULL;
    return STATUS_NOINTERFACE;
}

// ---------------------------------------------------------------------------
// PortCls Driver Entry / AddDevice / StartDevice / Unload
// ---------------------------------------------------------------------------
static PDRIVER_UNLOAD g_PrevUnload = NULL;

static VOID MoBridgeUnload(PDRIVER_OBJECT DriverObj) {
    PAGED_CODE();
    MoBridgeRingUnmap();
    if (g_PrevUnload) g_PrevUnload(DriverObj);
}

static NTSTATUS StartDevice(PDEVICE_OBJECT Fdo, PIRP Irp, PRESOURCELIST ResourceList) {
    PAGED_CODE();
    (void)Irp;
    PUNKNOWN waveUnk = NULL, topoUnk = NULL;
    PPORT wavePort = NULL, topoPort = NULL;

    NTSTATUS st = PcNewPort(&wavePort, CLSID_PortWaveRT);
    if (!NT_SUCCESS(st)) return st;
    auto* waveMp = new (NonPagedPoolNx, MB_POOL_TAG) CMoBridgeWaveRT(NULL);
    if (!waveMp) { wavePort->Release(); return STATUS_INSUFFICIENT_RESOURCES; }
    waveMp->AddRef();
    st = wavePort->Init(Fdo, Irp, waveMp, NULL, ResourceList);
    if (NT_SUCCESS(st)) st = PcRegisterSubdevice(Fdo, L"Wave", wavePort);
    waveMp->Release();
    if (!NT_SUCCESS(st)) { wavePort->Release(); return st; }

    st = PcNewPort(&topoPort, CLSID_PortTopology);
    if (NT_SUCCESS(st)) {
        auto* topoMp = new (NonPagedPoolNx, MB_POOL_TAG) CMoBridgeTopo(NULL);
        if (topoMp) {
            topoMp->AddRef();
            st = topoPort->Init(Fdo, Irp, topoMp, NULL, ResourceList);
            if (NT_SUCCESS(st)) st = PcRegisterSubdevice(Fdo, L"Topology", topoPort);
            topoMp->Release();
        }
    }
    if (NT_SUCCESS(st)) {
        PcRegisterPhysicalConnection(Fdo, topoPort, 1, wavePort, 0);
    }
    (void)waveUnk; (void)topoUnk;
    if (topoPort) topoPort->Release();
    wavePort->Release();
    return st;
}

static NTSTATUS AddDevice(PDRIVER_OBJECT DriverObj, PDEVICE_OBJECT Pdo) {
    PAGED_CODE();
    return PcAddAdapterDevice(DriverObj, Pdo, StartDevice, 2, 0);
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObj, PUNICODE_STRING RegPath) {
    PAGED_CODE();
    NTSTATUS st = PcInitializeAdapterDriver(DriverObj, RegPath, AddDevice);
    if (NT_SUCCESS(st)) {
        g_PrevUnload = DriverObj->DriverUnload;
        DriverObj->DriverUnload = MoBridgeUnload;
    }
    return st;
}
