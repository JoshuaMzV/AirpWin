#include "protocol/pairing.hpp"

#include "core/logger.hpp"

#include <openssl/evp.h>
#include <openssl/sha.h>

#include <cstring>
#include <format>

namespace airp::protocol {

namespace {

bool derive_aes_key_iv(
    const std::array<uint8_t, 32>& shared_secret,
    std::array<uint8_t, 16>& key_out,
    std::array<uint8_t, 16>& iv_out
) {
    auto sha512_label = [&](const char* label, std::array<uint8_t, 16>& out) {
        uint8_t digest[SHA512_DIGEST_LENGTH]{};
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        if (!ctx) return false;
        const bool ok =
            EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, label, std::strlen(label)) == 1 &&
            EVP_DigestUpdate(ctx, shared_secret.data(), shared_secret.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        if (ok) {
            std::memcpy(out.data(), digest, 16);
        }
        return ok;
    };

    return sha512_label("Pair-Verify-AES-Key", key_out) &&
           sha512_label("Pair-Verify-AES-IV", iv_out);
}

} // namespace

PairVerifySession::PairVerifySession() = default;

PairVerifySession::~PairVerifySession() {
    if (aes_ctx) {
        EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX*>(aes_ctx));
        aes_ctx = nullptr;
    }
}

PairingContext::PairingContext() = default;

PairingContext::~PairingContext() {
    if (ed25519_pkey_) {
        EVP_PKEY_free(static_cast<EVP_PKEY*>(ed25519_pkey_));
        ed25519_pkey_ = nullptr;
    }
}

bool PairingContext::init() {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (!pctx) return false;

    EVP_PKEY* pkey = nullptr;
    const bool ok =
        EVP_PKEY_keygen_init(pctx) == 1 &&
        EVP_PKEY_keygen(pctx, &pkey) == 1;
    EVP_PKEY_CTX_free(pctx);
    if (!ok || !pkey) return false;

    size_t pub_len = pub_key_.size();
    if (EVP_PKEY_get_raw_public_key(pkey, pub_key_.data(), &pub_len) != 1 || pub_len != 32) {
        EVP_PKEY_free(pkey);
        return false;
    }

    ed25519_pkey_ = pkey;
    log::write(log::Level::Info, "CRYPTO", std::format("Ed25519 identity ready (pk={}...)",
                                                       ed25519_public_key_hex().substr(0, 16)));
    return true;
}

std::string PairingContext::ed25519_public_key_hex() const {
    std::string out;
    out.reserve(64);
    for (uint8_t b : pub_key_) {
        out += std::format("{:02x}", b);
    }
    return out;
}

bool PairingContext::handle_pair_setup(std::span<const uint8_t> request, std::vector<uint8_t>& response) const {
    if (!ed25519_pkey_ || request.size() != 32) {
        return false;
    }
    response.assign(pub_key_.begin(), pub_key_.end());
    return true;
}

bool PairingContext::handle_pair_verify(
    PairVerifySession& session,
    std::span<const uint8_t> request,
    std::vector<uint8_t>& response,
    std::string& error_out
) const {
    if (!ed25519_pkey_) {
        error_out = "PairingContext not initialized";
        return false;
    }
    if (request.size() < 4) {
        error_out = "pair-verify request too short";
        return false;
    }

    const uint8_t stage = request[0];
    if (stage == 1) {
        if (request.size() != 68) {
            error_out = std::format("pair-verify stage 1 expected 68 bytes, got {}", request.size());
            return false;
        }

        // Reset any previous session state.
        if (session.aes_ctx) {
            EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX*>(session.aes_ctx));
            session.aes_ctx = nullptr;
        }
        session.stage1_done = false;
        session.verified = false;

        std::memcpy(session.client_ecdh_pub.data(), request.data() + 4, 32);
        std::memcpy(session.client_ed_pub.data(), request.data() + 36, 32);

        // Generate ephemeral X25519 (Curve25519) keypair.
        EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
        EVP_PKEY* server_ecdh = nullptr;
        if (!kctx || EVP_PKEY_keygen_init(kctx) != 1 || EVP_PKEY_keygen(kctx, &server_ecdh) != 1) {
            if (kctx) EVP_PKEY_CTX_free(kctx);
            error_out = "Failed to generate X25519 keypair";
            return false;
        }
        EVP_PKEY_CTX_free(kctx);

        size_t spub_len = 32;
        if (EVP_PKEY_get_raw_public_key(server_ecdh, session.server_ecdh_pub.data(), &spub_len) != 1) {
            EVP_PKEY_free(server_ecdh);
            error_out = "Failed to export X25519 public key";
            return false;
        }

        EVP_PKEY* client_ecdh = EVP_PKEY_new_raw_public_key(
            EVP_PKEY_X25519, nullptr, session.client_ecdh_pub.data(), 32);
        if (!client_ecdh) {
            EVP_PKEY_free(server_ecdh);
            error_out = "Invalid client X25519 public key";
            return false;
        }

        EVP_PKEY_CTX* dctx = EVP_PKEY_CTX_new(server_ecdh, nullptr);
        size_t secret_len = 32;
        const bool derive_ok =
            dctx &&
            EVP_PKEY_derive_init(dctx) == 1 &&
            EVP_PKEY_derive_set_peer(dctx, client_ecdh) == 1 &&
            EVP_PKEY_derive(dctx, session.shared_secret.data(), &secret_len) == 1 &&
            secret_len == 32;
        if (dctx) EVP_PKEY_CTX_free(dctx);
        EVP_PKEY_free(client_ecdh);
        EVP_PKEY_free(server_ecdh);

        if (!derive_ok) {
            error_out = "X25519 shared secret derivation failed";
            return false;
        }

        std::array<uint8_t, 16> aes_key{};
        std::array<uint8_t, 16> aes_iv{};
        if (!derive_aes_key_iv(session.shared_secret, aes_key, aes_iv)) {
            error_out = "Failed to derive AES-128-CTR key/iv";
            return false;
        }

        // Sign (server_ecdh_pub || client_ecdh_pub) with server Ed25519 private key.
        std::array<uint8_t, 64> msg{};
        std::memcpy(msg.data(), session.server_ecdh_pub.data(), 32);
        std::memcpy(msg.data() + 32, session.client_ecdh_pub.data(), 32);

        std::array<uint8_t, 64> signature{};
        size_t sig_len = 64;
        EVP_MD_CTX* mctx = EVP_MD_CTX_new();
        const bool sign_ok =
            mctx &&
            EVP_DigestSignInit(mctx, nullptr, nullptr, nullptr, static_cast<EVP_PKEY*>(ed25519_pkey_)) == 1 &&
            EVP_DigestSign(mctx, signature.data(), &sig_len, msg.data(), msg.size()) == 1 &&
            sig_len == 64;
        if (mctx) EVP_MD_CTX_free(mctx);
        if (!sign_ok) {
            error_out = "Ed25519 signing failed";
            return false;
        }

        // Encrypt 64-byte signature with AES-128-CTR and retain context for stage 2!
        EVP_CIPHER_CTX* cctx = EVP_CIPHER_CTX_new();
        if (!cctx ||
            EVP_EncryptInit_ex(cctx, EVP_aes_128_ctr(), nullptr, aes_key.data(), aes_iv.data()) != 1) {
            if (cctx) EVP_CIPHER_CTX_free(cctx);
            error_out = "AES-128-CTR init failed";
            return false;
        }

        std::array<uint8_t, 64> enc_sig{};
        int out_len = 0;
        if (EVP_EncryptUpdate(cctx, enc_sig.data(), &out_len, signature.data(), static_cast<int>(signature.size())) != 1 ||
            out_len != 64) {
            EVP_CIPHER_CTX_free(cctx);
            error_out = "AES-128-CTR encrypt failed";
            return false;
        }

        session.aes_ctx = cctx;
        session.stage1_done = true;

        response.resize(96);
        std::memcpy(response.data(), session.server_ecdh_pub.data(), 32);
        std::memcpy(response.data() + 32, enc_sig.data(), 64);
        return true;
    }

    if (stage == 0) {
        if (!session.stage1_done || !session.aes_ctx) {
            error_out = "pair-verify stage 2 received before stage 1";
            return false;
        }
        if (request.size() != 68) {
            error_out = std::format("pair-verify stage 2 expected 68 bytes, got {}", request.size());
            return false;
        }

        std::array<uint8_t, 64> dec_sig{};
        int out_len = 0;
        auto* cctx = static_cast<EVP_CIPHER_CTX*>(session.aes_ctx);
        if (EVP_EncryptUpdate(cctx, dec_sig.data(), &out_len, request.data() + 4, 64) != 1 || out_len != 64) {
            error_out = "AES-128-CTR decrypt of client signature failed";
            return false;
        }

        EVP_CIPHER_CTX_free(cctx);
        session.aes_ctx = nullptr;

        // Verify client Ed25519 signature over (client_ecdh_pub || server_ecdh_pub).
        std::array<uint8_t, 64> msg{};
        std::memcpy(msg.data(), session.client_ecdh_pub.data(), 32);
        std::memcpy(msg.data() + 32, session.server_ecdh_pub.data(), 32);

        EVP_PKEY* client_ed = EVP_PKEY_new_raw_public_key(
            EVP_PKEY_ED25519, nullptr, session.client_ed_pub.data(), 32);
        if (!client_ed) {
            error_out = "Invalid client Ed25519 public key";
            return false;
        }

        EVP_MD_CTX* vctx = EVP_MD_CTX_new();
        const bool verified =
            vctx &&
            EVP_DigestVerifyInit(vctx, nullptr, nullptr, nullptr, client_ed) == 1 &&
            EVP_DigestVerify(vctx, dec_sig.data(), dec_sig.size(), msg.data(), msg.size()) == 1;
        if (vctx) EVP_MD_CTX_free(vctx);
        EVP_PKEY_free(client_ed);

        if (!verified) {
            error_out = "Client Ed25519 signature verification failed";
            return false;
        }

        session.verified = true;
        response.clear();
        return true;
    }

    error_out = std::format("Unknown pair-verify stage byte: 0x{:02X}", stage);
    return false;
}

} // namespace airp::protocol
