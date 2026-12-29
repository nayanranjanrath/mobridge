// Minimal Windows 11 Media Foundation Software Virtual Camera COM Source ("MobileBridge Camera").
// Loaded inside Windows Camera Frame Server (`FrameServer.exe`).
// Reads triple-buffered NV12 frames written by `mobridge_cam_host.exe` without blocking on USB.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfcaptureengine.h>
#include <mferror.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl.h>
#include <sddl.h>

#include "cam_shared.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::ComPtr;
using namespace mobridge::cam;

static HMODULE g_hModule = nullptr;
static std::atomic<long> g_dllRefs{0};

static void fill_standby_nv12(uint8_t* dst, uint32_t w, uint32_t h, uint64_t tick) {
    // Dark slate background with subtle animated bar so consumers immediately know the camera is alive.
    std::memset(dst, 24, (size_t)w * h);
    uint8_t* uv = dst + (size_t)w * h;
    std::memset(uv, 128, (size_t)w * h / 2);
    uint32_t bx = (uint32_t)((tick * 12) % (w > 120 ? w - 120 : 1));
    uint32_t by = h / 2 - 20;
    for (uint32_t y = by; y < by + 40 && y < h; ++y) {
        std::memset(dst + (size_t)y * w + bx, 180, (bx + 120 <= w) ? 120 : (w - bx));
    }
}

static HRESULT create_nv12_media_type(uint32_t w, uint32_t h, uint32_t fps, IMFMediaType** ppType) {
    ComPtr<IMFMediaType> mt;
    HRESULT hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;
    const uint32_t frame_bytes = w * h * 3 / 2;
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    mt->SetUINT32(MF_MT_SAMPLE_SIZE, frame_bytes);
    mt->SetUINT32(MF_MT_AVG_BITRATE, frame_bytes * 8 * fps);
    mt->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    mt->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2);
    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MIN, fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MAX, fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    *ppType = mt.Detach();
    return S_OK;
}

class MoBridgeCamSource;

// ---------------------------------------------------------------------------
// IMFMediaStream2 + IMFGetService + IKsControl implementation
// ---------------------------------------------------------------------------
class MoBridgeCamStream final : public IMFMediaStream2, public IMFGetService, public IKsControl {
public:
    MoBridgeCamStream(MoBridgeCamSource* parent, IMFStreamDescriptor* sd)
        : m_parent(parent), m_sd(sd) {
        g_dllRefs.fetch_add(1);
        MFCreateEventQueue(&m_evq);
        MFCreateAttributes(&m_attrs, 6);
        m_attrs->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        m_attrs->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
        m_attrs->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
        m_attrs->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, TRUE);
        m_attrs->SetUINT32(MF_DEVICESTREAM_TRANSFORM_STREAM_ID, 0);
        m_attrs->SetUINT32(MF_DEVICESTREAM_MAX_FRAME_BUFFERS, 3);
        open_ring();
    }

    ~MoBridgeCamStream() {
        close_ring();
        if (m_evq) m_evq->Shutdown();
        g_dllRefs.fetch_sub(1);
    }

    void Shutdown() {
        CRITICAL_SECTION* cs = &m_cs;
        EnterCriticalSection(cs);
        m_shutdown = true;
        close_ring();
        if (m_evq) m_evq->Shutdown();
        LeaveCriticalSection(cs);
    }

    void InitLock() { InitializeCriticalSection(&m_cs); }
    void FreeLock() { DeleteCriticalSection(&m_cs); }

    void Start(const PROPVARIANT* varStart) {
        EnterCriticalSection(&m_cs);
        m_active = true;
        m_state = MF_STREAM_STATE_RUNNING;
        m_tick = 0;
        m_nextPtsHns = MFGetSystemTime();
        m_evq->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, varStart);
        LeaveCriticalSection(&m_cs);
    }

    void Stop() {
        EnterCriticalSection(&m_cs);
        m_active = false;
        m_state = MF_STREAM_STATE_STOPPED;
        m_evq->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
        LeaveCriticalSection(&m_cs);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
            riid == __uuidof(IMFMediaStream) || riid == __uuidof(IMFMediaStream2)) {
            *ppv = static_cast<IMFMediaStream2*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMFGetService)) {
            *ppv = static_cast<IMFGetService*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IKsControl)) {
            *ppv = static_cast<IKsControl*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = InterlockedDecrement(&m_refs);
        if (c == 0) { FreeLock(); delete this; }
        return c;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** ppEv) override { return m_evq->GetEvent(flags, ppEv); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override { return m_evq->BeginGetEvent(cb, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* res, IMFMediaEvent** ppEv) override { return m_evq->EndGetEvent(res, ppEv); }
    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID ext, HRESULT hr, const PROPVARIANT* pv) override {
        return m_evq->QueueEventParamVar(met, ext, hr, pv);
    }

    // IMFMediaStream
    STDMETHODIMP GetMediaSource(IMFMediaSource** ppSrc) override;
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** ppSD) override {
        if (!ppSD) return E_POINTER;
        *ppSD = m_sd.Get();
        (*ppSD)->AddRef();
        return S_OK;
    }

    STDMETHODIMP RequestSample(IUnknown* pToken) override {
        LONGLONG wait_hns = 0;
        EnterCriticalSection(&m_cs);
        if (m_shutdown) { LeaveCriticalSection(&m_cs); return MF_E_SHUTDOWN; }
        if (!m_active)  { LeaveCriticalSection(&m_cs); return MF_E_INVALIDREQUEST; }

        // Pace output cleanly to ~30 FPS (33.33 ms) without holding m_cs during sleep!
        const LONGLONG kFrameDurHns = 333333LL;
        LONGLONG now_hns = MFGetSystemTime();
        if (m_nextPtsHns < now_hns - kFrameDurHns * 3) {
            m_nextPtsHns = now_hns;
        }
        if (m_nextPtsHns > now_hns) {
            wait_hns = m_nextPtsHns - now_hns;
        }
        LONGLONG sample_pts = m_nextPtsHns;
        m_nextPtsHns += kFrameDurHns;
        LeaveCriticalSection(&m_cs);

        if (wait_hns > 0) {
            DWORD ms = (DWORD)((wait_hns + 9999) / 10000);
            if (ms > 40) ms = 40;
            if (ms > 0) Sleep(ms);
        }

        EnterCriticalSection(&m_cs);
        if (m_shutdown) { LeaveCriticalSection(&m_cs); return MF_E_SHUTDOWN; }
        if (!m_active)  { LeaveCriticalSection(&m_cs); return MF_E_INVALIDREQUEST; }

        if (!m_ring) open_ring();

        // Read negotiated output size from current media type.
        UINT32 out_w = 1280, out_h = 720;
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(m_sd->GetMediaTypeHandler(&handler)) && SUCCEEDED(handler->GetCurrentMediaType(&cur))) {
            MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &out_w, &out_h);
        }

        const DWORD sample_bytes = out_w * out_h * 3 / 2;
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = MFCreateMemoryBuffer(sample_bytes, &buf);
        if (FAILED(hr)) { LeaveCriticalSection(&m_cs); return hr; }

        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        bool copied = false;
        if (m_ring && m_ring->magic == kRingMagic && m_ring->version == kRingVersion) {
            // Lock-free seqlock read: retry up to 3 times if writer wraps mid-copy.
            for (int attempt = 0; attempt < 3 && !copied; ++attempt) {
                uint32_t idx = m_ring->latest_slot.load(std::memory_order_acquire) % kNumSlots;
                const FrameSlot& slot = m_ring->slots[idx];
                uint64_t seq1 = slot.hdr.sequence.load(std::memory_order_acquire);
                if (seq1 == 0 || (seq1 & 1ULL) != 0) {
                    continue; // Empty or write in progress
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t sw = slot.hdr.width;
                const uint32_t sh = slot.hdr.height;
                const uint32_t valid = slot.hdr.valid;
                if (!valid || sw == 0 || sh == 0 || sw > kMaxWidth || sh > kMaxHeight) {
                    continue;
                }
                if (sw == out_w && sh == out_h) {
                    std::memcpy(dst, slot.nv12, sample_bytes);
                } else {
                    const uint8_t* sy = slot.nv12;
                    const uint8_t* suv = slot.nv12 + (size_t)sw * sh;
                    uint8_t* duv = dst + (size_t)out_w * out_h;
                    for (uint32_t y = 0; y < out_h; ++y) {
                        uint32_t src_y = (y * sh) / out_h;
                        const uint8_t* srow = sy + (size_t)src_y * sw;
                        uint8_t* drow = dst + (size_t)y * out_w;
                        for (uint32_t x = 0; x < out_w; ++x) {
                            drow[x] = srow[(x * sw) / out_w];
                        }
                    }
                    for (uint32_t y = 0; y < out_h / 2; ++y) {
                        uint32_t src_y = (y * (sh / 2)) / (out_h / 2);
                        const uint8_t* srow = suv + (size_t)src_y * sw;
                        uint8_t* drow = duv + (size_t)y * out_w;
                        for (uint32_t x = 0; x < out_w; x += 2) {
                            uint32_t sx = (((x / 2) * (sw / 2)) / (out_w / 2)) * 2;
                            drow[x] = srow[sx];
                            drow[x + 1] = srow[sx + 1];
                        }
                    }
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                uint64_t seq2 = slot.hdr.sequence.load(std::memory_order_acquire);
                if (seq1 == seq2) {
                    copied = true;
                }
            }
        }
        if (!copied) {
            fill_standby_nv12(dst, out_w, out_h, m_tick);
        }
        buf->Unlock();
        buf->SetCurrentLength(sample_bytes);

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(sample_pts);
        sample->SetSampleDuration(kFrameDurHns);
        sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        if (pToken) sample->SetUnknown(MFSampleExtension_Token, pToken);
        m_tick++;

        m_evq->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    // IMFMediaStream2
    STDMETHODIMP SetStreamState(MF_STREAM_STATE st) override {
        EnterCriticalSection(&m_cs);
        if (m_shutdown) { LeaveCriticalSection(&m_cs); return MF_E_SHUTDOWN; }
        const MF_STREAM_STATE prev = m_state;
        m_state = st;
        if (st == MF_STREAM_STATE_RUNNING) {
            m_active = true;
            m_nextPtsHns = MFGetSystemTime();
            if (prev != MF_STREAM_STATE_RUNNING && m_evq) {
                m_evq->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
            }
        } else {
            m_active = false;
            if (prev == MF_STREAM_STATE_RUNNING && m_evq) {
                m_evq->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
            }
        }
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    STDMETHODIMP GetStreamState(MF_STREAM_STATE* pSt) override {
        if (!pSt) return E_POINTER;
        *pSt = m_state;
        return S_OK;
    }

    // IMFGetService
    STDMETHODIMP GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) override {
        (void)guidService; (void)riid;
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        return MF_E_UNSUPPORTED_SERVICE;
    }

    // IKsControl
    STDMETHODIMP KsProperty(PKSPROPERTY prop, ULONG propLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)prop; (void)propLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsMethod(PKSMETHOD method, ULONG methodLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)method; (void)methodLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsEvent(PKSEVENT evt, ULONG evtLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)evt; (void)evtLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    IMFAttributes* StreamAttrs() const { return m_attrs.Get(); }

private:
    void open_ring() {
        if (m_ring) return;
        // Refuse symlink/reparse points defensively when opening shared ring file.
        m_hFile = CreateFileW(kRingPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (m_hFile == INVALID_HANDLE_VALUE) return;
        BY_HANDLE_FILE_INFORMATION fi{};
        if (!GetFileInformationByHandle(m_hFile, &fi) ||
            (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            CloseHandle(m_hFile);
            m_hFile = INVALID_HANDLE_VALUE;
            return;
        }
        m_hMap = CreateFileMappingW(m_hFile, nullptr, PAGE_READONLY, 0, sizeof(SharedCameraRing), nullptr);
        if (!m_hMap) { CloseHandle(m_hFile); m_hFile = INVALID_HANDLE_VALUE; return; }
        m_ring = static_cast<const SharedCameraRing*>(MapViewOfFile(m_hMap, FILE_MAP_READ, 0, 0, sizeof(SharedCameraRing)));
        if (!m_ring) { CloseHandle(m_hMap); m_hMap = nullptr; CloseHandle(m_hFile); m_hFile = INVALID_HANDLE_VALUE; }
    }

    void close_ring() {
        if (m_ring) { UnmapViewOfFile(m_ring); m_ring = nullptr; }
        if (m_hMap) { CloseHandle(m_hMap); m_hMap = nullptr; }
        if (m_hFile != INVALID_HANDLE_VALUE) { CloseHandle(m_hFile); m_hFile = INVALID_HANDLE_VALUE; }
    }

    ULONG m_refs = 1;
    CRITICAL_SECTION m_cs{};
    MoBridgeCamSource* m_parent = nullptr;
    ComPtr<IMFStreamDescriptor> m_sd;
    ComPtr<IMFMediaEventQueue> m_evq;
    ComPtr<IMFAttributes> m_attrs;
    MF_STREAM_STATE m_state = MF_STREAM_STATE_STOPPED;
    bool m_active = false;
    bool m_shutdown = false;
    uint64_t m_tick = 0;
    LONGLONG m_nextPtsHns = 0;

    HANDLE m_hFile = INVALID_HANDLE_VALUE;
    HANDLE m_hMap = nullptr;
    const SharedCameraRing* m_ring = nullptr;
};

// ---------------------------------------------------------------------------
// IMFMediaSourceEx + IMFGetService + IKsControl + IMFSampleAllocatorControl
// ---------------------------------------------------------------------------
class MoBridgeCamSource final
    : public IMFMediaSourceEx,
      public IMFGetService,
      public IKsControl,
      public IMFSampleAllocatorControl {
public:
    MoBridgeCamSource() {
        g_dllRefs.fetch_add(1);
        InitializeCriticalSection(&m_cs);
        MFCreateEventQueue(&m_evq);
        MFCreateAttributes(&m_srcAttrs, 4);
        m_srcAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        m_srcAttrs->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, kFriendlyName);

        // Advertise common NV12 formats (matching universal phone capture presets).
        IMFMediaType* types[3]{};
        create_nv12_media_type(1280, 720, 30, &types[0]);
        create_nv12_media_type(800, 480, 30, &types[1]);
        create_nv12_media_type(640, 480, 30, &types[2]);

        ComPtr<IMFStreamDescriptor> sd;
        MFCreateStreamDescriptor(0, 3, types, &sd);
        sd->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        sd->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
        sd->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
        sd->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, TRUE);
        ComPtr<IMFMediaTypeHandler> handler;
        if (SUCCEEDED(sd->GetMediaTypeHandler(&handler))) {
            handler->SetCurrentMediaType(types[0]);
        }
        for (auto* t : types) if (t) t->Release();

        IMFStreamDescriptor* sdArr[1] = { sd.Get() };
        MFCreatePresentationDescriptor(1, sdArr, &m_pd);
        m_pd->SelectStream(0);

        m_stream = new (std::nothrow) MoBridgeCamStream(this, sd.Get());
        m_stream->InitLock();
    }

    ~MoBridgeCamSource() {
        if (m_stream) { m_stream->Release(); m_stream = nullptr; }
        if (m_evq) m_evq->Shutdown();
        DeleteCriticalSection(&m_cs);
        g_dllRefs.fetch_sub(1);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
            riid == __uuidof(IMFMediaSource) || riid == __uuidof(IMFMediaSourceEx)) {
            *ppv = static_cast<IMFMediaSourceEx*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMFGetService)) {
            *ppv = static_cast<IMFGetService*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IKsControl)) {
            *ppv = static_cast<IKsControl*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IMFSampleAllocatorControl)) {
            *ppv = static_cast<IMFSampleAllocatorControl*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = InterlockedDecrement(&m_refs);
        if (c == 0) delete this;
        return c;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** ppEv) override { return m_evq->GetEvent(flags, ppEv); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override { return m_evq->BeginGetEvent(cb, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* res, IMFMediaEvent** ppEv) override { return m_evq->EndGetEvent(res, ppEv); }
    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID ext, HRESULT hr, const PROPVARIANT* pv) override {
        return m_evq->QueueEventParamVar(met, ext, hr, pv);
    }

    // IMFMediaSource
    STDMETHODIMP GetCharacteristics(DWORD* pChar) override {
        if (!pChar) return E_POINTER;
        *pChar = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** ppPD) override {
        if (!ppPD) return E_POINTER;
        return m_pd->Clone(ppPD);
    }
    STDMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* pTimeFmt, const PROPVARIANT* varStart) override {
        (void)pTimeFmt;
        EnterCriticalSection(&m_cs);
        if (m_shutdown) { LeaveCriticalSection(&m_cs); return MF_E_SHUTDOWN; }
        BOOL selected = TRUE;
        if (pd) {
            ComPtr<IMFStreamDescriptor> sd;
            if (SUCCEEDED(pd->GetStreamDescriptorByIndex(0, &selected, &sd))) {
                // Honour caller's stream selection flag cleanly.
            }
        }
        if (selected) {
            // Emit MENewStream on first start and MEUpdatedStream on subsequent Stop->Start cycles.
            const MediaEventType streamEvt = m_streamAnnounced ? MEUpdatedStream : MENewStream;
            m_streamAnnounced = true;
            m_evq->QueueEventParamUnk(streamEvt, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(m_stream));
            m_stream->Start(varStart);
        }
        m_evq->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, varStart);
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    STDMETHODIMP Stop() override {
        EnterCriticalSection(&m_cs);
        if (m_shutdown) { LeaveCriticalSection(&m_cs); return MF_E_SHUTDOWN; }
        m_stream->Stop();
        m_evq->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    STDMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }
    STDMETHODIMP Shutdown() override {
        EnterCriticalSection(&m_cs);
        m_shutdown = true;
        if (m_stream) m_stream->Shutdown();
        if (m_evq) m_evq->Shutdown();
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    // IMFMediaSourceEx
    STDMETHODIMP GetSourceAttributes(IMFAttributes** ppAttrs) override {
        if (!ppAttrs) return E_POINTER;
        *ppAttrs = m_srcAttrs.Get();
        (*ppAttrs)->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetStreamAttributes(DWORD streamId, IMFAttributes** ppAttrs) override {
        if (!ppAttrs) return E_POINTER;
        if (streamId != 0 || !m_stream) return MF_E_INVALIDSTREAMNUMBER;
        *ppAttrs = m_stream->StreamAttrs();
        (*ppAttrs)->AddRef();
        return S_OK;
    }
    STDMETHODIMP SetD3DManager(IUnknown* pMgr) override { (void)pMgr; return S_OK; }

    // IMFGetService (required by Windows Camera Frame Server)
    STDMETHODIMP GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) override {
        (void)guidService; (void)riid;
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        return MF_E_UNSUPPORTED_SERVICE;
    }

    // IKsControl (required by Windows Camera UWP / Frame Server property queries)
    STDMETHODIMP KsProperty(PKSPROPERTY prop, ULONG propLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)prop; (void)propLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsMethod(PKSMETHOD method, ULONG methodLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)method; (void)methodLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsEvent(PKSEVENT evt, ULONG evtLen, LPVOID data, ULONG dataLen, ULONG* bytesRet) override {
        (void)evt; (void)evtLen; (void)data; (void)dataLen;
        if (bytesRet) *bytesRet = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    // IMFSampleAllocatorControl (matches Microsoft SimpleMediaSource contract)
    STDMETHODIMP SetDefaultAllocator(DWORD dwOutputStreamID, IUnknown* pAllocator) override {
        (void)dwOutputStreamID; (void)pAllocator;
        return S_OK;
    }
    STDMETHODIMP GetAllocatorUsage(DWORD dwOutputStreamID, DWORD* pdwInputStreamID, MFSampleAllocatorUsage* peUsage) override {
        if (!pdwInputStreamID || !peUsage) return E_POINTER;
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        *pdwInputStreamID = 0;
        *peUsage = MFSampleAllocatorUsage_DoesNotAllocate;
        return S_OK;
    }

private:
    ULONG m_refs = 1;
    CRITICAL_SECTION m_cs{};
    ComPtr<IMFMediaEventQueue> m_evq;
    ComPtr<IMFPresentationDescriptor> m_pd;
    ComPtr<IMFAttributes> m_srcAttrs;
    MoBridgeCamStream* m_stream = nullptr;
    bool m_streamAnnounced = false;
    bool m_shutdown = false;
};

STDMETHODIMP MoBridgeCamStream::GetMediaSource(IMFMediaSource** ppSrc) {
    if (!ppSrc) return E_POINTER;
    *ppSrc = static_cast<IMFMediaSource*>(m_parent);
    (*ppSrc)->AddRef();
    return S_OK;
}

// ---------------------------------------------------------------------------
// IMFActivate implementation (required by MFCreateVirtualCamera)
// ---------------------------------------------------------------------------
class MoBridgeCamActivate final : public IMFActivate {
public:
    MoBridgeCamActivate() {
        g_dllRefs.fetch_add(1);
        MFCreateAttributes(&m_attrs, 4);
    }
    ~MoBridgeCamActivate() {
        if (m_source) m_source->Release();
        g_dllRefs.fetch_sub(1);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAttributes) || riid == __uuidof(IMFActivate)) {
            *ppv = static_cast<IMFActivate*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = InterlockedDecrement(&m_refs);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (!m_source) m_source = new (std::nothrow) MoBridgeCamSource();
        if (!m_source) return E_OUTOFMEMORY;
        return m_source->QueryInterface(riid, ppv);
    }
    STDMETHODIMP ShutdownObject() override {
        if (m_source) { m_source->Shutdown(); m_source->Release(); m_source = nullptr; }
        return S_OK;
    }
    STDMETHODIMP DetachObject() override {
        if (m_source) { m_source->Release(); m_source = nullptr; }
        return S_OK;
    }

    // Forward IMFAttributes to inner attribute store
    STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return m_attrs->GetItem(k, v); }
    STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return m_attrs->GetItemType(k, t); }
    STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return m_attrs->CompareItem(k, v, r); }
    STDMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override { return m_attrs->Compare(o, t, r); }
    STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return m_attrs->GetUINT32(k, v); }
    STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return m_attrs->GetUINT64(k, v); }
    STDMETHODIMP GetDouble(REFGUID k, double* v) override { return m_attrs->GetDouble(k, v); }
    STDMETHODIMP GetGUID(REFGUID k, GUID* v) override { return m_attrs->GetGUID(k, v); }
    STDMETHODIMP GetStringLength(REFGUID k, UINT32* l) override { return m_attrs->GetStringLength(k, l); }
    STDMETHODIMP GetString(REFGUID k, LPWSTR v, UINT32 c, UINT32* l) override { return m_attrs->GetString(k, v, c, l); }
    STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* v, UINT32* l) override { return m_attrs->GetAllocatedString(k, v, l); }
    STDMETHODIMP GetBlobSize(REFGUID k, UINT32* s) override { return m_attrs->GetBlobSize(k, s); }
    STDMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 c, UINT32* s) override { return m_attrs->GetBlob(k, b, c, s); }
    STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* s) override { return m_attrs->GetAllocatedBlob(k, b, s); }
    STDMETHODIMP GetUnknown(REFGUID k, REFIID riid, LPVOID* p) override { return m_attrs->GetUnknown(k, riid, p); }
    STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return m_attrs->SetItem(k, v); }
    STDMETHODIMP DeleteItem(REFGUID k) override { return m_attrs->DeleteItem(k); }
    STDMETHODIMP DeleteAllItems() override { return m_attrs->DeleteAllItems(); }
    STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return m_attrs->SetUINT32(k, v); }
    STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return m_attrs->SetUINT64(k, v); }
    STDMETHODIMP SetDouble(REFGUID k, double v) override { return m_attrs->SetDouble(k, v); }
    STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return m_attrs->SetGUID(k, v); }
    STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return m_attrs->SetString(k, v); }
    STDMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 s) override { return m_attrs->SetBlob(k, b, s); }
    STDMETHODIMP SetUnknown(REFGUID k, IUnknown* p) override { return m_attrs->SetUnknown(k, p); }
    STDMETHODIMP LockStore() override { return m_attrs->LockStore(); }
    STDMETHODIMP UnlockStore() override { return m_attrs->UnlockStore(); }
    STDMETHODIMP GetCount(UINT32* c) override { return m_attrs->GetCount(c); }
    STDMETHODIMP GetItemByIndex(UINT32 i, GUID* g, PROPVARIANT* v) override { return m_attrs->GetItemByIndex(i, g, v); }
    STDMETHODIMP CopyAllItems(IMFAttributes* d) override { return m_attrs->CopyAllItems(d); }

private:
    ULONG m_refs = 1;
    ComPtr<IMFAttributes> m_attrs;
    MoBridgeCamSource* m_source = nullptr;
};

// ---------------------------------------------------------------------------
// IClassFactory + DLL Exports
// ---------------------------------------------------------------------------
class MoBridgeCamFactory final : public IClassFactory {
public:
    MoBridgeCamFactory() { g_dllRefs.fetch_add(1); }
    ~MoBridgeCamFactory() { g_dllRefs.fetch_sub(1); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = InterlockedDecrement(&m_refs);
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* act = new (std::nothrow) MoBridgeCamActivate();
        if (!act) return E_OUTOFMEMORY;
        HRESULT hr = act->QueryInterface(riid, ppv);
        act->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override {
        if (lock) g_dllRefs.fetch_add(1);
        else g_dllRefs.fetch_sub(1);
        return S_OK;
    }

private:
    ULONG m_refs = 1;
};

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hMod;
        DisableThreadLibraryCalls(hMod);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!IsEqualCLSID(rclsid, CLSID_MoBridgeCamSource)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* f = new (std::nothrow) MoBridgeCamFactory();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_dllRefs.load() == 0) ? S_OK : S_FALSE;
}

static HRESULT set_reg_sz(HKEY root, const wchar_t* subkey, const wchar_t* name, const wchar_t* val) {
    HKEY hKey = nullptr;
    LONG r = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
    r = RegSetValueExW(hKey, name, 0, REG_SZ, (const BYTE*)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);
    return HRESULT_FROM_WIN32(r);
}

STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(g_hModule, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    wchar_t key[256]{};
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s", kClsidStr);
    HRESULT hr = set_reg_sz(HKEY_LOCAL_MACHINE, key, nullptr, kFriendlyName);
    if (FAILED(hr)) return hr;
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s\\InprocServer32", kClsidStr);
    hr = set_reg_sz(HKEY_LOCAL_MACHINE, key, nullptr, path);
    if (FAILED(hr)) return hr;
    return set_reg_sz(HKEY_LOCAL_MACHINE, key, L"ThreadingModel", L"Both");
}

STDAPI DllUnregisterServer() {
    wchar_t key[256]{};
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s", kClsidStr);
    LONG r = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
    return (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) ? S_OK : HRESULT_FROM_WIN32(r);
}
