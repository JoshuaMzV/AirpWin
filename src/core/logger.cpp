#include "core/logger.hpp"

#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <mutex>

namespace airp::log {

namespace {
std::mutex g_log_mutex;

const char* level_code(Level level) {
    switch (level) {
    case Level::Debug: return "DBG";
    case Level::Info:  return "INF";
    case Level::Warn:  return "WRN";
    case Level::Error: return "ERR";
    case Level::Net:   return "NET";
    }
    return "LOG";
}

const char* level_color(Level level) {
    switch (level) {
    case Level::Debug: return "\x1b[90m";
    case Level::Info:  return "\x1b[36m";
    case Level::Warn:  return "\x1b[33m";
    case Level::Error: return "\x1b[31m";
    case Level::Net:   return "\x1b[32m";
    }
    return "\x1b[0m";
}

std::string timestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &tt);
    return std::format("{:02}:{:02}:{:02}.{:03}", tm.tm_hour, tm.tm_min, tm.tm_sec, ms.count());
}
} // namespace

void init_console() {
    SetConsoleOutputCP(CP_UTF8);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(out, &mode)) {
            SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
}

void write(Level level, std::string_view tag, std::string_view message) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    const std::string ts = timestamp();
    std::fprintf(
        stdout,
        "%s%s [%s] [%.*s]\x1b[0m %.*s\n",
        level_color(level),
        ts.c_str(),
        level_code(level),
        static_cast<int>(tag.size()),
        tag.data(),
        static_cast<int>(message.size()),
        message.data()
    );
    std::fflush(stdout);
}

void hex_preview(std::string_view tag, std::span<const uint8_t> data, size_t max_bytes) {
    if (data.empty()) {
        return;
    }
    const size_t shown = data.size() < max_bytes ? data.size() : max_bytes;
    std::string hex;
    std::string ascii;
    hex.reserve(shown * 3);
    ascii.reserve(shown);
    for (size_t i = 0; i < shown; ++i) {
        const uint8_t b = data[i];
        hex += std::format("{:02X} ", b);
        ascii.push_back((b >= 32 && b < 127) ? static_cast<char>(b) : '.');
    }
    std::string suffix = (data.size() > shown)
        ? std::format("... ({} bytes total)", data.size())
        : std::format("({} bytes)", data.size());
    write(Level::Debug, tag, std::format("{}| {} {}", hex, ascii, suffix));
}

} // namespace airp::log
