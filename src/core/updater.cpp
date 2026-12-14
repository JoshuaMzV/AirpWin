#include "core/updater.hpp"

#include "net/net_utils.hpp"

#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <sstream>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace airp::core {

namespace {

std::vector<int> parse_semver(std::string v) {
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    std::vector<int> parts;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, '.')) {
        try {
            parts.push_back(std::stoi(item));
        } catch (...) {
            parts.push_back(0);
        }
    }
    while (parts.size() < 3) parts.push_back(0);
    return parts;
}

bool is_newer(const std::string& remote, const std::string& local) {
    const auto r = parse_semver(remote);
    const auto l = parse_semver(local);
    for (size_t i = 0; i < 3; ++i) {
        if (r[i] > l[i]) return true;
        if (r[i] < l[i]) return false;
    }
    return false;
}

std::string extract_json_string(const std::string& json, const std::string& key) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return {};
    size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) return {};
    return json.substr(pos + 1, end - pos - 1);
}

std::string extract_setup_url(const std::string& json) {
    size_t pos = 0;
    while ((pos = json.find("\"browser_download_url\"", pos)) != std::string::npos) {
        size_t q1 = json.find('"', pos + 22);
        if (q1 == std::string::npos) break;
        size_t q2 = json.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string url = json.substr(q1 + 1, q2 - q1 - 1);
        if (url.find("AirpWin-Setup.exe") != std::string::npos) {
            return url;
        }
        pos = q2 + 1;
    }
    return {};
}

bool http_get(const std::wstring& url_w, std::string& out_body, DWORD& out_status, std::wstring* out_file = nullptr) {
    out_status = 0;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);

    if (!WinHttpCrackUrl(url_w.c_str(), 0, 0, &uc)) return false;

    HINTERNET hSession = WinHttpOpen(L"AirpWin/0.9.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD status = 0;
        DWORD status_sz = sizeof(status);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            nullptr, &status, &status_sz, nullptr);
        out_status = status;
        if (status >= 200 && status < 300) {
            HANDLE hFile = INVALID_HANDLE_VALUE;
            if (out_file) {
                hFile = CreateFileW(out_file->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            }
            DWORD avail = 0;
            char buf[8192];
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                DWORD read = 0;
                const DWORD to_read = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
                if (!WinHttpReadData(hRequest, buf, to_read, &read) || read == 0) break;
                if (hFile != INVALID_HANDLE_VALUE) {
                    DWORD written = 0;
                    WriteFile(hFile, buf, read, &written, nullptr);
                } else {
                    out_body.append(buf, read);
                }
            }
            if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
            ok = true;
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

} // namespace

UpdateInfo check_github_release(const std::string& repo_slug, const std::string& current_version) {
    UpdateInfo info;
    const std::wstring url = net::utf8_to_wide("https://api.github.com/repos/" + repo_slug + "/releases/latest");
    std::string body;
    DWORD status = 0;
    if (!http_get(url, body, status)) {
        if (status == 404) {
            info.available = false;
            return info;
        }
        info.error = "No se pudo conectar con el servidor de actualizaciones.";
        return info;
    }
    const std::string tag = extract_json_string(body, "tag_name");
    if (tag.empty()) {
        info.error = "No hay releases publicados aún.";
        return info;
    }
    info.latest_version = tag;
    info.download_url = extract_setup_url(body);
    info.available = is_newer(tag, current_version);
    return info;
}

std::wstring download_file_to_temp(const std::string& url, const std::wstring& filename) {
    wchar_t temp_dir[MAX_PATH]{};
    if (GetTempPathW(_countof(temp_dir), temp_dir) == 0) return {};
    std::wstring dest = std::wstring(temp_dir) + filename;
    std::string unused;
    DWORD status = 0;
    if (!http_get(net::utf8_to_wide(url), unused, status, &dest)) {
        return {};
    }
    return dest;
}

} // namespace airp::core
