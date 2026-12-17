#pragma once

#include "video/video_frame_sink.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace airp::video {

// Runs a complete AirPlay mirroring TCP session (128-byte packet framing,
// AES-128-CTR decryption, AVCC->Annex-B, FFmpeg H.264 D3D11VA/SW decode, D3D11 render).
void run_mirror_video_session(
    uintptr_t client_socket,
    const std::array<uint8_t, 16>& aes_ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    uint64_t stream_connection_id,
    IVideoFrameSink& window
);

} // namespace airp::video
