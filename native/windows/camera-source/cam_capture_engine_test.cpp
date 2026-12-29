// Tests MobileBridge Camera using IMFCaptureEngine (the exact API Windows Camera uses!)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfcaptureengine.h>
#include <mferror.h>
#include <wrl.h>
#include <cstdio>
#include <string>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

class Callback : public IMFCaptureEngineOnEventCallback {
public:
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT last_hr = S_OK;
    bool got_init = false;
    bool got_preview = false;
    ULONG refs = 1;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFCaptureEngineOnEventCallback)) {
            *ppv = static_cast<IMFCaptureEngineOnEventCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override { ULONG c = InterlockedDecrement(&refs); if (!c) delete this; return c; }
    STDMETHODIMP OnEvent(IMFMediaEvent* pEv) override {
        GUID ext{}; HRESULT status = S_OK;
        pEv->GetExtendedType(&ext);
        pEv->GetStatus(&status);
        last_hr = status;
        if (ext == MF_CAPTURE_ENGINE_INITIALIZED) {
            std::printf("[CE] INITIALIZED hr=0x%08lX\n", status);
            got_init = true;
            SetEvent(ev);
        } else if (ext == MF_CAPTURE_ENGINE_PREVIEW_STARTED) {
            std::printf("[CE] PREVIEW_STARTED hr=0x%08lX\n", status);
            got_preview = true;
            SetEvent(ev);
        } else if (ext == MF_CAPTURE_ENGINE_ERROR) {
            std::printf("[CE] ERROR hr=0x%08lX\n", status);
            SetEvent(ev);
        } else {
            std::printf("[CE] event hr=0x%08lX\n", status);
        }
        return S_OK;
    }
};

class SampleCb : public IMFCaptureEngineOnSampleCallback {
public:
    int count = 0;
    ULONG refs = 1;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFCaptureEngineOnSampleCallback)) {
            *ppv = static_cast<IMFCaptureEngineOnSampleCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override { ULONG c = InterlockedDecrement(&refs); if (!c) delete this; return c; }
    STDMETHODIMP OnSample(IMFSample* s) override {
        if (s) count++;
        return S_OK;
    }
};

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);

    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 1);
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devs = nullptr; UINT32 count = 0;
    MFEnumDeviceSources(attr.Get(), &devs, &count);
    ComPtr<IMFActivate> vcam_act;
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* name = nullptr; UINT32 len = 0;
        if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
            if (wcsstr(name, L"MobileBridge Camera")) { vcam_act = devs[i]; }
            CoTaskMemFree(name);
        }
        devs[i]->Release();
    }
    CoTaskMemFree(devs);
    if (!vcam_act) { std::printf("MobileBridge Camera not found\n"); return 1; }

    ComPtr<IMFCaptureEngineClassFactory> cf;
    HRESULT hr = CoCreateInstance(CLSID_MFCaptureEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&cf));
    ComPtr<IMFCaptureEngine> ce;
    hr = cf->CreateInstance(CLSID_MFCaptureEngine, IID_PPV_ARGS(&ce));
    auto* cb = new Callback();
    ComPtr<IMFAttributes> ce_attr;
    MFCreateAttributes(&ce_attr, 1);
    ce_attr->SetUINT32(MF_CAPTURE_ENGINE_USE_VIDEO_DEVICE_ONLY, TRUE);
    hr = ce->Initialize(cb, ce_attr.Get(), nullptr, vcam_act.Get());
    std::printf("Initialize() returned hr=0x%08lX\n", hr);
    WaitForSingleObject(cb->ev, 5000);
    ResetEvent(cb->ev);

    if (cb->got_init && SUCCEEDED(cb->last_hr)) {
        ComPtr<IMFCaptureSink> sink;
        hr = ce->GetSink(MF_CAPTURE_ENGINE_SINK_TYPE_PREVIEW, &sink);
        std::printf("GetSink(PREVIEW) hr=0x%08lX\n", hr);
        ComPtr<IMFCapturePreviewSink> ps;
        sink.As(&ps);
        ComPtr<IMFCaptureSource> src;
        ce->GetSource(&src);
        ComPtr<IMFMediaType> mt;
        hr = src->GetCurrentDeviceMediaType((DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW, &mt);
        std::printf("GetCurrentDeviceMediaType hr=0x%08lX\n", hr);
        DWORD sinkIdx = 0;
        hr = ps->AddStream((DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW, mt.Get(), nullptr, &sinkIdx);
        std::printf("AddStream hr=0x%08lX\n", hr);
        auto* scb = new SampleCb();
        hr = ps->SetSampleCallback(sinkIdx, scb);
        std::printf("SetSampleCallback hr=0x%08lX\n", hr);
        hr = ce->StartPreview();
        std::printf("StartPreview hr=0x%08lX\n", hr);
        WaitForSingleObject(cb->ev, 3000);
        Sleep(1500);
        std::printf("Preview samples delivered via IMFCaptureEngine: %d\n", scb->count);
        ce->StopPreview();
        scb->Release();
    }
    CloseHandle(cb->ev);
    cb->Release();
    ce.Reset();
    cf.Reset();
    MFShutdown();
    CoUninitialize();
    return 0;
}
