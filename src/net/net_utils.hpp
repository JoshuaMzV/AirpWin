#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace airp::net {

struct DeviceIdentity {
    std::string display_name;      // e.g. "AirpWin"
    std::string host_name;         // e.g. "DESKTOP-XYZ"
    std::string ipv4;              // e.g. "192.168.1.50"
    std::array<uint8_t, 6> mac{};  // primary LAN adapter MAC
    std::string mac_colon;         // e.g. "AA:BB:CC:DD:EE:FF"
    std::string mac_compact;       // e.g. "AABBCCDDEEFF"
    std::string pi_uuid;           // deterministic-ish UUID string
    std::string pk_hex;            // 64 hex chars (32 bytes public key placeholder for Phase 1 probe)
};

DeviceIdentity detect_device_identity(const std::string& display_name);
std::wstring utf8_to_wide(const std::string& s);
std::string wide_to_utf8(const std::wstring& s);

} // namespace airp::net
