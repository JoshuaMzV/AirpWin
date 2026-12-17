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

    HSTRING class_id = nullptr;
    const wchar_t* class_name = RuntimeClass_Windows_Media_SystemMediaTransportControls;
    hr = WindowsCreateString(class_name, static_cast<UINT32>(wcslen(class_name)), &class_id);
    if (FAILED(hr)) {
        shutdown();
        return false;
    }

    ComPtr<ISystemMediaTransportControlsInterop> interop;
    hr = RoGetActivationFactory(class_id, IID_PPV_ARGS(&interop));
    WindowsDeleteString(class_id);
    if (FAILED(hr) || !interop) {
        shutdown();
        return false;
    }

    hr = interop->GetForWindow(hwnd, IID_PPV_ARGS(&impl_->smtc));
    if (FAILED(hr) || !impl_->smtc) {
        shutdown();
        return false;
    }

    impl_->smtc->put_IsEnabled(TRUE);
    impl_->smtc->put_IsPlayEnabled(TRUE);
    impl_->smtc->put_IsPauseEnabled(TRUE);
    impl_->smtc->put_IsNextEnabled(FALSE);
    impl_->smtc->put_IsPreviousEnabled(FALSE);
    impl_->smtc->put_PlaybackStatus(WMedia::MediaPlaybackStatus_Closed);

    if (SUCCEEDED(impl_->smtc->get_DisplayUpdater(&impl_->updater)) && impl_->updater) {
        impl_->updater->put_Type(WMedia::MediaPlaybackType_Music);
        impl_->updater->get_MusicProperties(&impl_->music_props);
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
