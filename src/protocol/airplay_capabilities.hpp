#pragma once

#include "net/net_utils.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace airp::protocol {

// AirPlay / RAOP feature bitmask advertised over mDNS & /info.
// Clears Video (0x1), Photo (0x2), VideoFairPlay (0x4), VideoVolumeControl (0x8), and
// VideoHTTPLiveStreams (0x10), plus high bit 33 (0x2: SupportsAirPlayVideoPlayQueue)
// so FigPlayer_AP does not autoswitch YouTube to AirPlay Video (Selected_APV).
inline constexpr uint64_t kAirPlayFeatures = 0x5A7FFEE0; // low 32 bits (Mirroring + Audio)
inline constexpr uint64_t kAirPlayFeaturesHigh = 0x1C;   // high 32 bits (bit 33 cleared)

std::vector<std::pair<std::string, std::string>> build_airplay_txt(const net::DeviceIdentity& id);
std::vector<std::pair<std::string, std::string>> build_raop_txt(const net::DeviceIdentity& id);

std::string build_server_info_plist(const net::DeviceIdentity& id, uint16_t port);
std::vector<uint8_t> build_info_binary_plist(
    const net::DeviceIdentity& id,
    const std::array<uint8_t, 32>& ed25519_pub
);

} // namespace airp::protocol
