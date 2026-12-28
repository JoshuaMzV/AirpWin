#include "audio/smtc_controller.hpp"
#include "net/net_utils.hpp"

#include <roapi.h>
#include <winstring.h>
#include <wrl/client.h>
#include <windows.media.h>
#include <SystemMediaTransportControlsInterop.h>

using Microsoft::WRL::ComPtr;
namespace WMedia = ABI::Windows::Media;

namespace airpwin::audio {

struct SmtcController::Impl {
    ComPtr<WMedia::ISystemMediaTransportControls> smtc;
    ComPtr<WMedia::ISystemMediaTransportControlsDisplayUpdater> updater;
    ComPtr<WMedia::IMusicDisplayProperties> music_props;
    bool ro_initialized = false;
};

SmtcController::~SmtcController() {
    shutdown();
}

static bool try_init_smtc_seh(HWND hwnd,
                              WMedia::ISystemMediaTransportControls** out_smtc,
                              WMedia::ISystemMediaTransportControlsDisplayUpdater** out_updater,
                              WMedia::IMusicDisplayProperties** out_music) {
    __try {
        HSTRING class_id = nullptr;
        const wchar_t* class_name = RuntimeClass_Windows_Media_SystemMediaTransportControls;
        HRESULT hr = WindowsCreateString(class_name, static_cast<UINT32>(wcslen(class_name)), &class_id);
        if (FAILED(hr)) return false;

        ISystemMediaTransportControlsInterop* interop = nullptr;
        hr = RoGetActivationFactory(class_id, __uuidof(ISystemMediaTransportControlsInterop), reinterpret_cast<void**>(&interop));
        WindowsDeleteString(class_id);
        if (FAILED(hr) || !interop) return false;

        hr = interop->GetForWindow(hwnd, __uuidof(WMedia::ISystemMediaTransportControls), reinterpret_cast<void**>(out_smtc));
        interop->Release();
        if (FAILED(hr) || !*out_smtc) return false;

        (*out_smtc)->put_IsEnabled(TRUE);
        (*out_smtc)->put_IsPlayEnabled(TRUE);
        (*out_smtc)->put_IsPauseEnabled(TRUE);
        (*out_smtc)->put_IsNextEnabled(FALSE);
        (*out_smtc)->put_IsPreviousEnabled(FALSE);
        (*out_smtc)->put_PlaybackStatus(WMedia::MediaPlaybackStatus_Closed);

        if (SUCCEEDED((*out_smtc)->get_DisplayUpdater(out_updater)) && *out_updater) {
            (*out_updater)->put_Type(WMedia::MediaPlaybackType_Music);
            (*out_updater)->get_MusicProperties(out_music);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SmtcController::init(HWND hwnd) {
    if (!hwnd) return false;
    if (impl_) return true;

    impl_ = new Impl();
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        impl_->ro_initialized = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
        impl_->ro_initialized = false;
    } else {
        delete impl_;
        impl_ = nullptr;
        return false;
    }

    WMedia::ISystemMediaTransportControls* raw_smtc = nullptr;
    WMedia::ISystemMediaTransportControlsDisplayUpdater* raw_updater = nullptr;
    WMedia::IMusicDisplayProperties* raw_music = nullptr;
    const bool ok = try_init_smtc_seh(hwnd, &raw_smtc, &raw_updater, &raw_music);
    impl_->smtc.Attach(raw_smtc);
    impl_->updater.Attach(raw_updater);
    impl_->music_props.Attach(raw_music);
    if (!ok) {
        shutdown();
        return false;
    }
    return true;
}

void SmtcController::shutdown() {
    if (!impl_) return;
    if (impl_->smtc) {
        impl_->smtc->put_PlaybackStatus(WMedia::MediaPlaybackStatus_Closed);
        impl_->smtc->put_IsEnabled(FALSE);
    }
    impl_->music_props.Reset();
    impl_->updater.Reset();
    impl_->smtc.Reset();
    if (impl_->ro_initialized) {
        RoUninitialize();
    }
    delete impl_;
    impl_ = nullptr;
}

void SmtcController::set_metadata(const std::string& title, const std::string& artist, const std::string& album) {
    if (!impl_ || !impl_->updater || !impl_->music_props) return;

    auto set_hstr = [](auto&& setter, const std::string& utf8) {
        if (utf8.empty()) return;
        const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (n <= 0) return;
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
        HSTRING hs = nullptr;
        if (SUCCEEDED(WindowsCreateString(w.c_str(), static_cast<UINT32>(w.size()), &hs))) {
            setter(hs);
            WindowsDeleteString(hs);
        }
    };

    impl_->updater->put_Type(WMedia::MediaPlaybackType_Music);
    set_hstr([&](HSTRING hs) { impl_->music_props->put_Title(hs); }, title);
    set_hstr([&](HSTRING hs) { impl_->music_props->put_Artist(hs); }, artist);
    (void)album;
    impl_->updater->Update();
}

void SmtcController::set_playing(bool playing) {
    if (!impl_ || !impl_->smtc) return;
    impl_->smtc->put_PlaybackStatus(
        playing ? WMedia::MediaPlaybackStatus_Playing : WMedia::MediaPlaybackStatus_Paused);
}

void SmtcController::clear() {
    if (!impl_ || !impl_->smtc) return;
    if (impl_->updater) {
        impl_->updater->ClearAll();
        impl_->updater->Update();
    }
    impl_->smtc->put_PlaybackStatus(WMedia::MediaPlaybackStatus_Stopped);
}

} // namespace airpwin::audio
