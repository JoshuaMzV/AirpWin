#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace airp::protocol {

// Per-connection state for AirPlay 2 /pair-verify handshake.
class PairVerifySession {
public:
    PairVerifySession();
    ~PairVerifySession();

    PairVerifySession(const PairVerifySession&) = delete;
    PairVerifySession& operator=(const PairVerifySession&) = delete;

    std::array<uint8_t, 32> client_ecdh_pub{};
    std::array<uint8_t, 32> server_ecdh_pub{};
    std::array<uint8_t, 32> client_ed_pub{};
    std::array<uint8_t, 32> shared_secret{};
    bool stage1_done = false;
    bool verified = false;

    void* aes_ctx = nullptr; // EVP_CIPHER_CTX* kept across stage 1 -> stage 2 CTR stream
};

// Holds the receiver's persistent Ed25519 identity keypair.
class PairingContext {
public:
    PairingContext();
    ~PairingContext();

    PairingContext(const PairingContext&) = delete;
    PairingContext& operator=(const PairingContext&) = delete;

    bool init();

    const std::array<uint8_t, 32>& ed25519_public_key() const { return pub_key_; }
    std::string ed25519_public_key_hex() const;

    // POST /pair-setup (32-byte raw Ed25519 key -> 32-byte server Ed25519 pubkey)
    bool handle_pair_setup(std::span<const uint8_t> request, std::vector<uint8_t>& response) const;

    // POST /pair-verify (68-byte stage 1 -> 96-byte response; 68-byte stage 2 -> 0-byte 200 OK)
    bool handle_pair_verify(
        PairVerifySession& session,
        std::span<const uint8_t> request,
        std::vector<uint8_t>& response,
        std::string& error_out
    ) const;

private:
    void* ed25519_pkey_ = nullptr; // EVP_PKEY*
    std::array<uint8_t, 32> pub_key_{};
};

} // namespace airp::protocol
