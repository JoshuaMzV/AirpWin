#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace airp::log {

enum class Level {
    Debug,
    Info,
    Warn,
    Error,
    Net,
};

void init_console();
void write(Level level, std::string_view tag, std::string_view message);
void hex_preview(std::string_view tag, std::span<const uint8_t> data, size_t max_bytes = 96);

} // namespace airp::log
