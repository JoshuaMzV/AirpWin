#pragma once
#include <string>
#include <windows.h>

namespace airpwin::audio {

class SmtcController {
public:
    SmtcController() = default;
    ~SmtcController();

    SmtcController(const SmtcController&) = delete;
    SmtcController& operator=(const SmtcController&) = delete;

    bool init(HWND hwnd);
    void shutdown();

    void set_metadata(const std::string& title, const std::string& artist, const std::string& album = "");
    void set_playing(bool playing);
    void clear();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace airpwin::audio
