#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.Devices.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Storage.Streams.h>
#include <cstdio>

using namespace winrt;
using namespace Windows::Devices::Enumeration;
using namespace Windows::Media::Capture;
using namespace Windows::Media::MediaProperties;

static void test_cam(hstring const& id, const char* name) {
    std::printf("\n=== %s ===\n", name);
    try {
        MediaCapture mc;
        MediaCaptureInitializationSettings s;
        s.VideoDeviceId(id);
        s.StreamingCaptureMode(StreamingCaptureMode::AudioAndVideo);
        s.PhotoCaptureSource(PhotoCaptureSource::Auto);
        mc.InitializeAsync(s).get();
        std::printf("  [OK] Init(AudioAndVideo, Auto)\n");

        auto vdc = mc.VideoDeviceController();
        // Check VideoRecord + Photo SetMediaStreamPropertiesAsync
        for (auto st : { MediaStreamType::VideoPreview, MediaStreamType::VideoRecord, MediaStreamType::Photo }) {
            const char* sn = (st == MediaStreamType::VideoPreview) ? "Preview" : (st == MediaStreamType::VideoRecord) ? "Record" : "Photo";
            try {
                auto list = vdc.GetAvailableMediaStreamProperties(st);
                if (list.Size() > 0) {
                    vdc.SetMediaStreamPropertiesAsync(st, list.GetAt(0)).get();
                    std::printf("  [OK] SetMediaStreamProperties(%s, [0])\n", sn);
                }
            } catch (hresult_error const& e) {
                std::printf("  [FAIL] SetMediaStreamProperties(%s): hr=0x%08lX %ls\n", sn, (unsigned long)e.code().value, e.message().c_str());
            }
        }
        // Check LowLagPhotoCapture (JPEG)
        try {
            auto ll = mc.PrepareLowLagPhotoCaptureAsync(ImageEncodingProperties::CreateJpeg()).get();
            std::printf("  [OK] PrepareLowLagPhotoCaptureAsync(JPEG)\n");
            ll.FinishAsync().get();
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] PrepareLowLagPhotoCaptureAsync(JPEG): hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
        }
        // Check VideoPreview -> StartRecordToStreamAsync (or PrepareLowLagRecordToStreamAsync)
        try {
            Windows::Storage::Streams::InMemoryRandomAccessStream ms;
            auto prof = MediaEncodingProfile::CreateMp4(VideoEncodingQuality::HD720p);
            auto rec = mc.PrepareLowLagRecordToStreamAsync(prof, ms).get();
            std::printf("  [OK] PrepareLowLagRecordToStreamAsync(MP4 720p)\n");
            rec.FinishAsync().get();
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] PrepareLowLagRecordToStreamAsync: hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
        }
        // Check PhotoCaptureSource::VideoPreview + SetMediaStreamPropertiesAsync(Photo) with VideoEncodingProperties
        try {
            auto vp = vdc.GetMediaStreamProperties(MediaStreamType::VideoPreview);
            vdc.SetMediaStreamPropertiesAsync(MediaStreamType::Photo, vp).get();
            std::printf("  [OK] SetMediaStreamProperties(Photo, PreviewType)\n");
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] SetMediaStreamProperties(Photo, PreviewType): hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
        }
        // Check MediaCapture::PhotoConfirmation / MediaStreamType::Photo CapturePhotoToStreamAsync
        try {
            Windows::Storage::Streams::InMemoryRandomAccessStream pms;
            mc.CapturePhotoToStreamAsync(ImageEncodingProperties::CreateJpeg(), pms).get();
            std::printf("  [OK] CapturePhotoToStreamAsync(JPEG) bytes=%llu\n", (unsigned long long)pms.Size());
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] CapturePhotoToStreamAsync(JPEG): hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
        }
        // Check CaptureElement / MediaFrameReader with VideoPreview + Photo + Record
        try {
            auto pr = vdc.GetAvailableMediaStreamProperties(MediaStreamType::VideoPreview);
            std::printf("  [OK] Preview[0] ratio check, count=%u\n", pr.Size());
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] Preview list: hr=0x%08lX\n", (unsigned long)e.code().value);
        }
        // Check VideoDeviceController.SetMediaStreamProperties with ALL 3 resolutions
        try {
            auto list = vdc.GetAvailableMediaStreamProperties(MediaStreamType::VideoPreview);
            for (uint32_t i = 0; i < list.Size(); ++i) {
                auto p = list.GetAt(i);
                auto vp = p.try_as<VideoEncodingProperties>();
                if (vp) {
                    vdc.SetMediaStreamPropertiesAsync(MediaStreamType::VideoPreview, p).get();
                    std::printf("  [OK] SetPreview[%u] %ux%u\n", i, vp.Width(), vp.Height());
                }
            }
        } catch (hresult_error const& e) {
            std::printf("  [FAIL] SetPreview[i]: hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
        }
        mc.Close();
    } catch (hresult_error const& e) {
        std::printf("  [FAIL] Init: hr=0x%08lX %ls\n", (unsigned long)e.code().value, e.message().c_str());
    }
}

int main() {
    init_apartment(apartment_type::multi_threaded);
    auto devs = DeviceInformation::FindAllAsync(DeviceClass::VideoCapture).get();
    hstring acerId, moId;
    for (auto const& d : devs) {
        if (d.Name() == L"ACER HD User Facing") acerId = d.Id();
        if (std::wstring(d.Name()).find(L"MobileBridge Camera") != std::wstring::npos) moId = d.Id();
    }
    if (!acerId.empty()) test_cam(acerId, "ACER HD User Facing");
    if (!moId.empty()) test_cam(moId, "MobileBridge Camera");
    return 0;
}
