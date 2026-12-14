#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace airp::protocol {

// Per-connection FairPlay v3 (FPLY 0x03) session state.
class FairPlayV3Session {
public:
    bool handle_fp_setup(
        std::span<const uint8_t> request,
        std::vector<uint8_t>& response,
        std::string& error_out
    );

    bool has_keymsg() const { return has_keymsg_; }

    // Decrypts the 72-byte AirPlay ekey from SETUP into a 16-byte AES-128 key.
    bool decrypt_ekey(std::span<const uint8_t> ekey72, std::array<uint8_t, 16>& aes_key_out);

private:
    std::array<uint8_t, 164> keymsg_{};
    bool has_keymsg_ = false;
};

} // namespace airp::protocol
