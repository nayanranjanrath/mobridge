// Opens "MobileBridge Camera" as a real Windows client app via MFEnumDeviceSources + IMFSourceReader
// and verifies actual frames flow through Windows Camera Frame Server (FrameServer.exe).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);

    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 1);
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devs = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFEnumDeviceSources(attr.Get(), &devs, &count);
    if (FAILED(hr)) {
        std::printf("MFEnumDeviceSources failed hr=0x%08lX\n", hr);
        return 1;
    }

    ComPtr<IMFMediaSource> src;
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* name = nullptr; UINT32 len = 0;
        if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
            std::printf("Found [%u]: %ls\n", i, name);
            if (wcsstr(name, L"MobileBridge Camera") != nullptr) {
                hr = devs[i]->ActivateObject(IID_PPV_ARGS(&src));
                std::printf("ActivateObject(MobileBridge Camera) hr=0x%08lX\n", hr);
            }
            CoTaskMemFree(name);
        }
        devs[i]->Release();
    }
    CoTaskMemFree(devs);
    if (!src) {
        std::printf("FAIL: MobileBridge Camera not active or ActivateObject failed\n");
        return 2;
    }

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(src.Get(), nullptr, &reader);
    if (FAILED(hr)) {
        std::printf("MFCreateSourceReaderFromMediaSource failed hr=0x%08lX\n", hr);
        return 3;
    }

    ComPtr<IMFMediaType> cur;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) {
        UINT32 w = 0, h = 0; GUID sub{};
        MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
        cur->GetGUID(MF_MT_SUBTYPE, &sub);
        std::printf("Negotiated media type: %ux%u\n", w, h);
    }

    int got = 0;
    DWORD total_bytes = 0;
    BYTE first_sample_byte0 = 0;
    for (int i = 0; i < 10; ++i) {
        DWORD streamIdx = 0, flags = 0; LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            std::printf("ReadSample[%d] failed hr=0x%08lX flags=0x%lx\n", i, hr, flags);
            break;
        }
        if (sample) {
            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
                BYTE* p = nullptr; DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                    if (got == 0 && len > 0) first_sample_byte0 = p[0];
                    total_bytes += len;
                    got++;
                    buf->Unlock();
                }
            }
        }
    }
    std::printf("Read %d samples through FrameServer (total_bytes=%lu, sample0[0]=%u)\n",
                got, (unsigned long)total_bytes, (unsigned)first_sample_byte0);

    reader.Reset();
    src->Shutdown();
    src.Reset();
    MFShutdown();
    CoUninitialize();
    return (got > 0) ? 0 : 4;
}
