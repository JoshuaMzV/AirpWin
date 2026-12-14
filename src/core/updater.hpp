#pragma once

#include <string>

namespace airp::core {

struct UpdateInfo {
    bool available = false;
    std::string latest_version;
    std::string download_url;
    std::string error;
};

// Checks GitHub Releases API (or a custom JSON endpoint) using native WinHTTP.
UpdateInfo check_github_release(const std::string& repo_slug, const std::string& current_version);

// Downloads the installer/file to %TEMP%\AirpWin-Setup.exe and returns its path (empty on failure).
std::wstring download_file_to_temp(const std::string& url, const std::wstring& filename);

} // namespace airp::core
