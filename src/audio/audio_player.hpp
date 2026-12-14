#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace airp::audio {

// Runs a complete AirPlay/RAOP audio UDP session (RTP -> AES-128-CBC decrypt ->
// FFmpeg AAC-ELD / ALAC decode -> swresample -> WASAPI output).
void run_audio_session(
    uintptr_t data_socket,
    uintptr_t control_socket,
    uint8_t codec_type, // ct: 8=AAC-ELD, 4=AAC-LC, 2=ALAC
    const std::array<uint8_t, 16>& aes_ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    const std::array<uint8_t, 16>& aes_eiv,
    const std::atomic<float>& volume_db,
    std::atomic<bool>& stop_flag
);

} // namespace airp::audio
