#include "audio/audio_player.hpp"

#include "core/logger.hpp"

#include <WinSock2.h>
#include <Windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")

namespace airp::audio {

namespace {

// Standard AirPlay audio key = SHA-512(ekey_16 || ecdh_secret_32)[0..16]
bool derive_audio_key(
    const std::array<uint8_t, 16>& ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    std::array<uint8_t, 16>& key_out
) {
    uint8_t digest[SHA512_DIGEST_LENGTH]{};
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    const bool ok =
        EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1 &&
        EVP_DigestUpdate(ctx, ekey.data(), ekey.size()) == 1 &&
        EVP_DigestUpdate(ctx, ecdh_secret.data(), ecdh_secret.size()) == 1 &&
        EVP_DigestFinal_ex(ctx, digest, nullptr) == 1;
    EVP_MD_CTX_free(ctx);
    if (ok) {
        std::memcpy(key_out.data(), digest, 16);
    }
    return ok;
}

float db_to_linear(float db) {
    if (db <= -144.0f) return 0.0f;
    if (db >= 0.0f) return 1.0f;
    return std::pow(10.0f, db / 20.0f);
}

uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

// Simple thread-safe interleaved PCM16 FIFO ring buffer.
class PcmRingBuffer {
public:
    PcmRingBuffer(size_t capacity_frames, size_t channels)
        : channels_(channels), cap_frames_(capacity_frames), buf_(capacity_frames * channels, 0) {}

    void push(const int16_t* data, size_t frames) {
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < frames; ++i) {
            if (size_frames_ == cap_frames_) {
                // Buffer full: drop oldest frame to bound latency smoothly.
                read_pos_ = (read_pos_ + 1) % cap_frames_;
                --size_frames_;
            }
            const size_t dst = write_pos_ * channels_;
            const size_t src = i * channels_;
            for (size_t c = 0; c < channels_; ++c) {
                buf_[dst + c] = data[src + c];
            }
            write_pos_ = (write_pos_ + 1) % cap_frames_;
            ++size_frames_;
        }
    }

    size_t pop(int16_t* dst, size_t max_frames, float gain) {
        std::lock_guard<std::mutex> lock(mu_);
        const size_t count = (std::min)(max_frames, size_frames_);
        for (size_t i = 0; i < count; ++i) {
            const size_t src = read_pos_ * channels_;
            const size_t d = i * channels_;
            for (size_t c = 0; c < channels_; ++c) {
                const float v = static_cast<float>(buf_[src + c]) * gain;
                dst[d + c] = static_cast<int16_t>(std::clamp(v, -32768.0f, 32767.0f));
            }
            read_pos_ = (read_pos_ + 1) % cap_frames_;
            --size_frames_;
        }
        return count;
    }

    size_t buffered_frames() const {
        std::lock_guard<std::mutex> lock(mu_);
        return size_frames_;
    }

private:
    size_t channels_;
    size_t cap_frames_;
    std::vector<int16_t> buf_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t size_frames_ = 0;
    mutable std::mutex mu_;
};

struct WasapiOut {
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    UINT32 buffer_frames = 0;
    bool initialized = false;
    bool com_inited = false;

    bool init(int sample_rate, int channels) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_inited = SUCCEEDED(hr);

        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr)) return false;

        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr)) return false;

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
        if (FAILED(hr)) return false;

        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = static_cast<WORD>(channels);
        wf.nSamplesPerSec = static_cast<DWORD>(sample_rate);
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = static_cast<WORD>(wf.nChannels * (wf.wBitsPerSample / 8));
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

        const REFERENCE_TIME buffer_duration = 1200000; // 120 ms WASAPI shared buffer
        const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer_duration, 0, &wf, nullptr);
        if (FAILED(hr)) {
            log::write(log::Level::Error, "AUDIO", std::format("WASAPI Initialize failed: 0x{:08X}", static_cast<uint32_t>(hr)));
            return false;
        }

        hr = client->GetBufferSize(&buffer_frames);
        if (FAILED(hr)) return false;

        hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render));
        if (FAILED(hr)) return false;

        hr = client->Start();
        if (FAILED(hr)) return false;

        initialized = true;
        log::write(log::Level::Info, "AUDIO",
                   std::format("WASAPI output ready ({} Hz, {} ch, buf={} frames)", sample_rate, channels, buffer_frames));
        return true;
    }

    void cleanup() {
        if (client && initialized) client->Stop();
        if (render) { render->Release(); render = nullptr; }
        if (client) { client->Release(); client = nullptr; }
        if (device) { device->Release(); device = nullptr; }
        if (enumerator) { enumerator->Release(); enumerator = nullptr; }
        initialized = false;
        if (com_inited) {
            CoUninitialize();
            com_inited = false;
        }
    }

    ~WasapiOut() { cleanup(); }
};

inline bool seq_less(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(a - b) < 0;
}

} // namespace

void run_audio_session(
    uintptr_t data_socket,
    uintptr_t control_socket,
    uint8_t codec_type,
    const std::array<uint8_t, 16>& aes_ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    const std::array<uint8_t, 16>& aes_eiv,
    const std::atomic<float>& volume_db,
    std::atomic<bool>& stop_flag
) {
    (void)control_socket;
    SOCKET dsock = static_cast<SOCKET>(data_socket);

    // Generous kernel UDP receive buffer so Wi-Fi bursts never drop packets.
    int rcv_buf = 256 * 1024;
    setsockopt(dsock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv_buf), sizeof(rcv_buf));
    DWORD timeout_ms = 50;
    setsockopt(dsock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    std::array<uint8_t, 16> audio_key{};
    if (!derive_audio_key(aes_ekey, ecdh_secret, audio_key)) {
        log::write(log::Level::Error, "AUDIO", "Failed to derive AirPlay audio AES key");
        return;
    }

    const AVCodecID codec_id = (codec_type == 2) ? AV_CODEC_ID_ALAC : AV_CODEC_ID_AAC;
    const AVCodec* codec = avcodec_find_decoder(codec_id);
    if (!codec) {
        log::write(log::Level::Error, "AUDIO", std::format("FFmpeg audio decoder not found for ct={}", codec_type));
        return;
    }

    constexpr int kSampleRate = 44100;
    constexpr int kChannels = 2;

    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (codec_type == 8) {
        // AAC-ELD 44.1 kHz stereo, 480 samples/frame (standard AirPlay mirroring audio)
        static const uint8_t eld_asc[4] = {0xF8, 0xE8, 0x50, 0x00};
        dec->extradata = static_cast<uint8_t*>(av_mallocz(sizeof(eld_asc) + AV_INPUT_BUFFER_PADDING_SIZE));
        std::memcpy(dec->extradata, eld_asc, sizeof(eld_asc));
        dec->extradata_size = sizeof(eld_asc);
        dec->sample_rate = kSampleRate;
        av_channel_layout_default(&dec->ch_layout, kChannels);
    } else if (codec_type == 4) {
        // AAC-LC 44.1 kHz stereo
        static const uint8_t lc_asc[2] = {0x12, 0x10};
        dec->extradata = static_cast<uint8_t*>(av_mallocz(sizeof(lc_asc) + AV_INPUT_BUFFER_PADDING_SIZE));
        std::memcpy(dec->extradata, lc_asc, sizeof(lc_asc));
        dec->extradata_size = sizeof(lc_asc);
        dec->sample_rate = kSampleRate;
        av_channel_layout_default(&dec->ch_layout, kChannels);
    } else if (codec_type == 2) {
        // ALAC 44.1 kHz 16-bit stereo, 352 samples/frame (standard AirPlay RAOP ALAC)
        static const uint8_t alac_ext[36] = {
            0x00, 0x00, 0x00, 0x24, 'a', 'l', 'a', 'c', 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x60, // frameLength = 352
            0x00,                   // compatibleVersion = 0
            0x10,                   // bitDepth = 16
            0x28, 0x0A, 0x0E,       // pb=40, mb=10, kb=14
            0x02,                   // numChannels = 2
            0x00, 0xFF,             // maxRun = 255
            0x00, 0x00, 0x00, 0x00, // maxFrameBytes = 0
            0x00, 0x00, 0x00, 0x00, // avgBitRate = 0
            0x00, 0x00, 0xAC, 0x44  // sampleRate = 44100
        };
        dec->extradata = static_cast<uint8_t*>(av_mallocz(sizeof(alac_ext) + AV_INPUT_BUFFER_PADDING_SIZE));
        std::memcpy(dec->extradata, alac_ext, sizeof(alac_ext));
        dec->extradata_size = sizeof(alac_ext);
        dec->sample_rate = kSampleRate;
        av_channel_layout_default(&dec->ch_layout, kChannels);
    } else {
        dec->sample_rate = kSampleRate;
        av_channel_layout_default(&dec->ch_layout, kChannels);
    }

    if (avcodec_open2(dec, codec, nullptr) < 0) {
        log::write(log::Level::Error, "AUDIO", std::format("avcodec_open2 failed for ct={}", codec_type));
        avcodec_free_context(&dec);
        return;
    }

    log::write(log::Level::Info, "AUDIO",
               std::format("Audio decoder ready (ct={}, codec={})", codec_type, codec->name));

    // ~600 ms PCM ring buffer for rock-solid jitter absorption (especially ALAC bursts).
    constexpr size_t kRingFrames = (kSampleRate * 600) / 1000;
    constexpr size_t kPrebufferFrames = (kSampleRate * 120) / 1000; // Wait 120 ms before starting output
    PcmRingBuffer ring(kRingFrames, kChannels);

    std::atomic<bool> render_stop{false};
    std::thread render_thread([&]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        WasapiOut wasapi;
        if (!wasapi.init(kSampleRate, kChannels)) {
            log::write(log::Level::Error, "AUDIO", "Failed to initialize WASAPI output");
            return;
        }
        bool started = false;
        while (!render_stop.load() && !stop_flag.load()) {
            if (!started) {
                if (ring.buffered_frames() < kPrebufferFrames) {
                    Sleep(5);
                    continue;
                }
                started = true;
                log::write(log::Level::Info, "AUDIO", "Jitter buffer primed — playback started smoothly");
            }

            UINT32 padding = 0;
            if (FAILED(wasapi.client->GetCurrentPadding(&padding))) {
                Sleep(5);
                continue;
            }
            const UINT32 avail = wasapi.buffer_frames > padding ? (wasapi.buffer_frames - padding) : 0;
            const size_t ready = ring.buffered_frames();
            const UINT32 to_write = static_cast<UINT32>((std::min)(static_cast<size_t>(avail), ready));

            if (to_write > 0) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(wasapi.render->GetBuffer(to_write, &dst)) && dst) {
                    const float gain = db_to_linear(volume_db.load());
                    const size_t got = ring.pop(reinterpret_cast<int16_t*>(dst), to_write, gain);
                    wasapi.render->ReleaseBuffer(static_cast<UINT32>(got), 0);
                }
            } else if (padding == 0) {
                // Re-prime cleanly after an underrun instead of rapid clicking.
                started = false;
            }
            Sleep(4);
        }
    });

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    EVP_CIPHER_CTX* aes_ctx = EVP_CIPHER_CTX_new();
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwrContext* swr = nullptr;
    int swr_in_rate = 0;
    int swr_in_fmt = -1;
    std::vector<int16_t> pcm_buf(4096 * kChannels);

    // Small RTP reorder queue keyed by 16-bit sequence number.
    std::map<uint16_t, std::vector<uint8_t>> reorder_map;
    bool have_expected_seq = false;
    uint16_t expected_seq = 0;
    constexpr size_t kMaxReorderDepth = 16;

    uint8_t udp_buf[4096];
    std::vector<uint8_t> decrypted;
    uint64_t packet_count = 0;
    uint64_t frame_count = 0;

    auto decode_payload = [&](const std::vector<uint8_t>& rtp_payload) {
        decrypted = rtp_payload;
        const size_t enc_len = rtp_payload.size() & ~static_cast<size_t>(15);
        if (enc_len > 0 && aes_ctx) {
            EVP_CIPHER_CTX_reset(aes_ctx);
            if (EVP_DecryptInit_ex(aes_ctx, EVP_aes_128_cbc(), nullptr, audio_key.data(), aes_eiv.data()) == 1) {
                EVP_CIPHER_CTX_set_padding(aes_ctx, 0);
                int out_len = 0;
                EVP_DecryptUpdate(aes_ctx, decrypted.data(), &out_len, rtp_payload.data(), static_cast<int>(enc_len));
            }
        }

        av_new_packet(pkt, static_cast<int>(decrypted.size()));
        std::memcpy(pkt->data, decrypted.data(), decrypted.size());
        const int sr = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (sr < 0) return;

        while (avcodec_receive_frame(dec, frame) == 0) {
            if (!swr || swr_in_rate != frame->sample_rate || swr_in_fmt != frame->format) {
                if (swr) swr_free(&swr);
                AVChannelLayout out_ch{};
                av_channel_layout_default(&out_ch, kChannels);
                swr_alloc_set_opts2(
                    &swr,
                    &out_ch, AV_SAMPLE_FMT_S16, kSampleRate,
                    &frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate,
                    0, nullptr);
                swr_init(swr);
                swr_in_rate = frame->sample_rate;
                swr_in_fmt = frame->format;
            }

            if (swr) {
                uint8_t* out_data[1] = {reinterpret_cast<uint8_t*>(pcm_buf.data())};
                const int max_out = static_cast<int>(pcm_buf.size() / kChannels);
                const int out_frames = swr_convert(
                    swr, out_data, max_out,
                    const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
                if (out_frames > 0) {
                    ring.push(pcm_buf.data(), static_cast<size_t>(out_frames));
                    ++frame_count;
                    if (frame_count == 1) {
                        log::write(log::Level::Info, "AUDIO",
                                   std::format("First decoded audio frame queued ({} samples, vol={:.1f} dB)",
                                               out_frames, volume_db.load()));
                    }
                }
            }
            av_frame_unref(frame);
        }
    };

    while (!stop_flag.load()) {
        sockaddr_in from{};
        int flen = sizeof(from);
        const int n = recvfrom(dsock, reinterpret_cast<char*>(udp_buf), sizeof(udp_buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &flen);
        if (n < 12) {
            if (n == 0) break;
            const int err = WSAGetLastError();
            if (err == WSAETIMEDOUT) continue;
            if (stop_flag.load() || err == WSAENOTSOCK || err == WSAECONNRESET) continue;
            break;
        }

        const uint16_t seq = read_be16(udp_buf + 2);
        const size_t payload_len = static_cast<size_t>(n - 12);
        if (payload_len == 0) continue;

        ++packet_count;
        if (packet_count == 1) {
            log::write(log::Level::Net, "AUDIO",
                       std::format("First RTP audio packet received (seq={}, {}B payload)", seq, payload_len));
        }

        if (!have_expected_seq) {
            expected_seq = seq;
            have_expected_seq = true;
        }

        // Ignore very old duplicate packets
        if (seq_less(seq, expected_seq)) {
            continue;
        }

        if (seq == expected_seq) {
            std::vector<uint8_t> p(udp_buf + 12, udp_buf + 12 + payload_len);
            decode_payload(p);
            ++expected_seq;

            while (true) {
                auto it = reorder_map.find(expected_seq);
                if (it == reorder_map.end()) break;
                decode_payload(it->second);
                reorder_map.erase(it);
                ++expected_seq;
            }
        } else {
            // Out-of-order packet: hold briefly until missing packet arrives.
            if (reorder_map.size() >= kMaxReorderDepth) {
                // Skip lost packet and drain oldest buffered packet.
                auto it = reorder_map.begin();
                expected_seq = it->first;
                decode_payload(it->second);
                reorder_map.erase(it);
                ++expected_seq;
                while (true) {
                    auto nx = reorder_map.find(expected_seq);
                    if (nx == reorder_map.end()) break;
                    decode_payload(nx->second);
                    reorder_map.erase(nx);
                    ++expected_seq;
                }
            }
            reorder_map[seq].assign(udp_buf + 12, udp_buf + 12 + payload_len);
        }
    }

    render_stop.store(true);
    if (render_thread.joinable()) render_thread.join();

    log::write(log::Level::Net, "AUDIO",
               std::format("Audio session closed ({} pkts, {} frames played)", packet_count, frame_count));

    if (swr) swr_free(&swr);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    if (aes_ctx) EVP_CIPHER_CTX_free(aes_ctx);
    avcodec_free_context(&dec);
}

} // namespace airp::audio
