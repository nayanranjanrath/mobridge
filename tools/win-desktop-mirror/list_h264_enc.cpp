#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <cstdio>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };
    struct Mode { const char* name; UINT32 flags; };
    Mode modes[] = {
        { "ALL", MFT_ENUM_FLAG_ALL | MFT_ENUM_FLAG_SORTANDFILTER },
        { "HARDWARE", MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER },
        { "SYNC_LOCAL", MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER },
    };
    for (auto& m : modes) {
        IMFActivate** acts = nullptr; UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, m.flags, nullptr, &out_info, &acts, &count);
        std::printf("=== %s (hr=0x%08lX count=%u) ===\n", m.name, hr, count);
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr; UINT32 len = 0;
            acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len);
            UINT32 flags = 0;
            acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &flags);
            std::printf("  [%u] %ls (flags=0x%x)\n", i, name ? name : L"<unnamed>", flags);
            if (name) CoTaskMemFree(name);
            acts[i]->Release();
        }
        if (acts) CoTaskMemFree(acts);
    }
    MFShutdown();
    CoUninitialize();
    return 0;
}
