#include "video/mirror_decoder.hpp"
#include "video/video_frame_sink.hpp"

#include "core/logger.hpp"

#include <WinSock2.h>
#include <d3d11.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <string>
#include <vector>

namespace airp::video {

namespace {

bool recv_exact(SOCKET s, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool derive_mirror_key_iv(
    const std::array<uint8_t, 16>& ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    uint64_t stream_conn_id,
    std::array<uint8_t, 16>& key_out,
    std::array<uint8_t, 16>& iv_out
) {
    // Step 1: AirPlay 2 combines FairPlay ekey (16B) with pair-verify X25519 shared secret (32B).
    std::array<uint8_t, 16> eaes_key{};
    {
        uint8_t digest[SHA512_DIGEST_LENGTH]{};
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        if (!ctx) return false;
        const bool ok =
            EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, ekey.data(), ekey.size()) == 1 &&
            EVP_DigestUpdate(ctx, ecdh_secret.data(), ecdh_secret.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        if (!ok) return false;
        std::memcpy(eaes_key.data(), digest, 16);
    }

    // Step 2: Derive per-stream AES-128-CTR key & IV.
    const std::string conn_str = std::to_string(stream_conn_id);
    const std::string key_label = "AirPlayStreamKey" + conn_str;
    const std::string iv_label = "AirPlayStreamIV" + conn_str;

    auto derive = [&](const std::string& label, std::array<uint8_t, 16>& out) {
        uint8_t digest[SHA512_DIGEST_LENGTH]{};
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        if (!ctx) return false;
        const bool ok =
            EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr) == 1 &&
            EVP_DigestUpdate(ctx, label.data(), label.size()) == 1 &&
            EVP_DigestUpdate(ctx, eaes_key.data(), eaes_key.size()) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, nullptr) == 1;
        EVP_MD_CTX_free(ctx);
        if (ok) std::memcpy(out.data(), digest, 16);
        return ok;
    };

    return derive(key_label, key_out) && derive(iv_label, iv_out);
}

// Converts an ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC) into Annex-B SPS/PPS NALUs.
bool avcc_to_annexb(const uint8_t* data, size_t len, std::vector<uint8_t>& out, int& nalu_len_size) {
    out.clear();
    if (len < 7 || data[0] != 1) return false;
    nalu_len_size = (data[4] & 0x03) + 1;
    size_t pos = 5;

    const int num_sps = data[pos++] & 0x1F;
    for (int i = 0; i < num_sps; ++i) {
        if (pos + 2 > len) return false;
        const uint16_t sps_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        pos += 2;
        if (pos + sps_len > len) return false;
        out.insert(out.end(), {0x00, 0x00, 0x00, 0x01});
        out.insert(out.end(), data + pos, data + pos + sps_len);
        pos += sps_len;
    }

    if (pos + 1 > len) return false;
    const int num_pps = data[pos++];
    for (int i = 0; i < num_pps; ++i) {
        if (pos + 2 > len) return false;
        const uint16_t pps_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        pos += 2;
        if (pos + pps_len > len) return false;
        out.insert(out.end(), {0x00, 0x00, 0x00, 0x01});
        out.insert(out.end(), data + pos, data + pos + pps_len);
        pos += pps_len;
    }
    return !out.empty();
}

// Converts length-prefixed AVCC NALUs in-place style into Annex-B.
void avcc_nalus_to_annexb(const uint8_t* src, size_t len, int nalu_len_size, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(len + 16);
    size_t pos = 0;
    while (pos + static_cast<size_t>(nalu_len_size) <= len) {
        uint32_t nalu_size = 0;
        if (nalu_len_size == 4) {
            nalu_size = read_be32(src + pos);
        } else {
            for (int i = 0; i < nalu_len_size; ++i) {
                nalu_size = (nalu_size << 8) | src[pos + static_cast<size_t>(i)];
            }
        }
        pos += static_cast<size_t>(nalu_len_size);
        if (nalu_size == 0 || pos + nalu_size > len) break;
        out.insert(out.end(), {0x00, 0x00, 0x00, 0x01});
        out.insert(out.end(), src + pos, src + pos + nalu_size);
        pos += nalu_size;
    }
}

enum AVPixelFormat get_d3d11_format(AVCodecContext*, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) {
            return *p;
        }
    }
    return pix_fmts[0];
}

} // namespace

void run_mirror_video_session(
    uintptr_t client_socket,
    const std::array<uint8_t, 16>& aes_ekey,
    const std::array<uint8_t, 32>& ecdh_secret,
    uint64_t stream_connection_id,
    IVideoFrameSink& window
) {
    SOCKET sock = static_cast<SOCKET>(client_socket);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    // Derive AES-128-CTR key & IV for the video stream.
    std::array<uint8_t, 16> stream_key{};
    std::array<uint8_t, 16> stream_iv{};
    if (!derive_mirror_key_iv(aes_ekey, ecdh_secret, stream_connection_id, stream_key, stream_iv)) {
        log::write(log::Level::Error, "VIDEO", "Failed to derive AirPlayStreamKey/IV");
        closesocket(sock);
        return;
    }

    EVP_CIPHER_CTX* aes_ctx = EVP_CIPHER_CTX_new();
    if (!aes_ctx || EVP_DecryptInit_ex(aes_ctx, EVP_aes_128_ctr(), nullptr, stream_key.data(), stream_iv.data()) != 1) {
        log::write(log::Level::Error, "VIDEO", "Failed to init AES-128-CTR decryptor");
        if (aes_ctx) EVP_CIPHER_CTX_free(aes_ctx);
        closesocket(sock);
        return;
    }
    log::write(log::Level::Info, "VIDEO", std::format("AES-128-CTR stream decryptor ready (connID={})", stream_connection_id));

    // Initialize FFmpeg H.264 decoder (try D3D11VA hardware decode first, fallback to SW).
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        log::write(log::Level::Error, "VIDEO", "FFmpeg H.264 decoder not found");
        EVP_CIPHER_CTX_free(aes_ctx);
        closesocket(sock);
        return;
    }

    AVCodecContext* dec = avcodec_alloc_context3(codec);
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    dec->flags2 |= AV_CODEC_FLAG2_FAST;
    dec->thread_type = FF_THREAD_SLICE;

    AVBufferRef* hw_device = nullptr;
    bool using_hw = false;
    bool zero_copy = false;
    if (ID3D11Device* shared_dev = window.d3d_device()) {
        hw_device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (hw_device) {
            auto* dev_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_device->data);
            auto* d3d11_ctx = static_cast<AVD3D11VADeviceContext*>(dev_ctx->hwctx);
            shared_dev->AddRef();
            d3d11_ctx->device = shared_dev;
            if (av_hwdevice_ctx_init(hw_device) >= 0) {
                dec->hw_device_ctx = av_buffer_ref(hw_device);
                dec->get_format = get_d3d11_format;
                using_hw = true;
                zero_copy = true;
                log::write(log::Level::Info, "VIDEO", "FFmpeg D3D11VA ZERO-COPY hardware H.264 decoder enabled!");
            } else {
                av_buffer_unref(&hw_device);
            }
        }
    }
    if (!using_hw) {
        if (av_hwdevice_ctx_create(&hw_device, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) >= 0) {
            dec->hw_device_ctx = av_buffer_ref(hw_device);
            dec->get_format = get_d3d11_format;
            using_hw = true;
            log::write(log::Level::Info, "VIDEO", "FFmpeg D3D11VA hardware H.264 decoder enabled (copy fallback)");
        } else {
            dec->thread_count = 4;
            log::write(log::Level::Warn, "VIDEO", "D3D11VA unavailable; using multi-threaded CPU H.264 decoder");
        }
    }

    if (avcodec_open2(dec, codec, nullptr) < 0) {
        log::write(log::Level::Error, "VIDEO", "avcodec_open2(H264) failed");
        if (hw_device) av_buffer_unref(&hw_device);
        avcodec_free_context(&dec);
        EVP_CIPHER_CTX_free(aes_ctx);
        closesocket(sock);
        return;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* sw_frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = -1;
    std::vector<uint8_t> bgra_buf;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> decrypted;
    std::vector<uint8_t> annexb;
    std::vector<uint8_t> sps_pps_annexb;
    int nalu_len_size = 4;
    bool pending_sps_pps = false;
    uint64_t frame_count = 0;
    uint64_t pkt_count = 0;

    // Live 2-second [PERF] telemetry
    using Clock = std::chrono::steady_clock;
    auto perf_window_start = Clock::now();
    auto last_frame_time = Clock::now();
    uint64_t perf_frames = 0;
    uint64_t perf_bytes = 0;
    double perf_dec_ms_sum = 0.0;
    double perf_dec_ms_max = 0.0;
    double perf_gap_ms_max = 0.0;
    uint64_t prev_rendered = window.rendered_frames();
    uint64_t prev_overwritten = window.overwritten_frames();
    int cur_w = 0, cur_h = 0;

    uint8_t hdr[128];
    while (recv_exact(sock, hdr, sizeof(hdr))) {
        const uint32_t payload_size = read_le32(hdr);
        const uint16_t payload_type = static_cast<uint16_t>(read_le16(hdr + 4) & 0xFF);
        if (payload_size == 0 || payload_size > 16 * 1024 * 1024) {
            continue;
        }

        payload.resize(payload_size);
        if (!recv_exact(sock, payload.data(), payload_size)) {
            break;
        }

        if (payload_type == 1) {
            // Codec config (AVCC SPS/PPS) — prepend to next video frame.
            if (avcc_to_annexb(payload.data(), payload.size(), sps_pps_annexb, nalu_len_size)) {
                pending_sps_pps = true;
                log::write(log::Level::Info, "VIDEO",
                           std::format("H.264 SPS/PPS received ({}B avcC -> {}B Annex-B, naluLen={})",
                                       payload.size(), sps_pps_annexb.size(), nalu_len_size));
            }
            continue;
        }

        if (payload_type != 0) {
            continue;
        }

        // Video frame payload: AES-128-CTR decrypt -> AVCC NALUs -> Annex-B
        decrypted.resize(payload.size());
        int out_len = 0;
        if (EVP_DecryptUpdate(aes_ctx, decrypted.data(), &out_len, payload.data(), static_cast<int>(payload.size())) != 1) {
            continue;
        }
        decrypted.resize(static_cast<size_t>(out_len));
        ++pkt_count;

        avcc_nalus_to_annexb(decrypted.data(), decrypted.size(), nalu_len_size, annexb);
        if (annexb.empty()) {
            if (pkt_count <= 3) {
                log::write(log::Level::Warn, "VIDEO",
                           std::format("Packet #{} ({}B) produced 0 NALUs after decrypt; first bytes:", pkt_count, decrypted.size()));
                log::hex_preview("DECRYPT", decrypted, 32);
            }
            continue;
        }

        if (pending_sps_pps && !sps_pps_annexb.empty()) {
            std::vector<uint8_t> combined;
            combined.reserve(sps_pps_annexb.size() + annexb.size());
            combined.insert(combined.end(), sps_pps_annexb.begin(), sps_pps_annexb.end());
            combined.insert(combined.end(), annexb.begin(), annexb.end());
            annexb.swap(combined);
            pending_sps_pps = false;
        }

        av_new_packet(pkt, static_cast<int>(annexb.size()));
        std::memcpy(pkt->data, annexb.data(), annexb.size());
        perf_bytes += payload.size();
        const auto dec_t0 = Clock::now();
        const int send_ret = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (send_ret < 0) {
            continue;
        }

        while (avcodec_receive_frame(dec, frame) == 0) {
            const auto dec_t1 = Clock::now();
            const double dec_ms = std::chrono::duration<double, std::milli>(dec_t1 - dec_t0).count();
            const double gap_ms = (frame_count > 0)
                ? std::chrono::duration<double, std::milli>(dec_t1 - last_frame_time).count()
                : 0.0;
            last_frame_time = dec_t1;
            perf_dec_ms_sum += dec_ms;
            perf_dec_ms_max = (std::max)(perf_dec_ms_max, dec_ms);
            perf_gap_ms_max = (std::max)(perf_gap_ms_max, gap_ms);
            ++perf_frames;
            cur_w = frame->width;
            cur_h = frame->height;

            // Emit detailed [PERF] stats every 2 seconds
            const double win_sec = std::chrono::duration<double>(dec_t1 - perf_window_start).count();
            if (win_sec >= 2.0) {
                const double dec_fps = static_cast<double>(perf_frames) / win_sec;
                const uint64_t cur_ren = window.rendered_frames();
                const uint64_t cur_ovr = window.overwritten_frames();
                const double ren_fps = static_cast<double>(cur_ren - prev_rendered) / win_sec;
                const uint64_t ovr_delta = cur_ovr - prev_overwritten;
                const double mbps = (static_cast<double>(perf_bytes) * 8.0) / (win_sec * 1e6);
                const double avg_dec = perf_frames > 0 ? (perf_dec_ms_sum / static_cast<double>(perf_frames)) : 0.0;
                log::write(
                    (perf_gap_ms_max > 50.0 || ovr_delta > 0) ? log::Level::Warn : log::Level::Info,
                    "PERF",
                    std::format("{}x{} | dec={:.1f} fps | ren={:.1f} fps | {:.2f} Mbps | decode avg={:.2f}ms max={:.2f}ms | maxGap={:.1f}ms | ovr={} | {}",
                                cur_w, cur_h, dec_fps, ren_fps, mbps, avg_dec, perf_dec_ms_max, perf_gap_ms_max, ovr_delta,
                                zero_copy ? "ZeroCopy" : (using_hw ? "D3D11Copy" : "SW"))
                );
                window.set_title(std::format("AirpWin — {}x{} | {:.0f} FPS | {:.1f} Mbps | dec {:.1f}ms | {}",
                                             cur_w, cur_h, ren_fps, mbps, avg_dec,
                                             zero_copy ? "Zero-Copy GPU" : "Fallback"));
                perf_window_start = dec_t1;
                perf_frames = 0;
                perf_bytes = 0;
                perf_dec_ms_sum = 0.0;
                perf_dec_ms_max = 0.0;
                perf_gap_ms_max = 0.0;
                prev_rendered = cur_ren;
                prev_overwritten = cur_ovr;
            }

            // Fast path: TRUE ZERO-COPY GPU NV12 texture render!
            if (zero_copy && frame->format == AV_PIX_FMT_D3D11 && frame->data[0]) {
                auto* tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
                const uint32_t subresource = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frame->data[1]));
                window.submit_nv12_d3d11_texture(tex, subresource, frame->width, frame->height);
                ++frame_count;
                if (frame_count == 1) {
                    log::write(log::Level::Info, "VIDEO",
                               std::format("First ZERO-COPY GPU frame: {}x{} (NV12->RGB HLSL)", frame->width, frame->height));
                }
                av_frame_unref(frame);
                continue;
            }

            AVFrame* src = frame;
            if (using_hw && frame->format == AV_PIX_FMT_D3D11) {
                av_frame_unref(sw_frame);
                if (av_hwframe_transfer_data(sw_frame, frame, 0) < 0) {
                    av_frame_unref(frame);
                    continue;
                }
                src = sw_frame;
            }

            if (src->width > 0 && src->height > 0) {
                if (!sws || sws_w != src->width || sws_h != src->height || sws_fmt != src->format) {
                    if (sws) sws_freeContext(sws);
                    sws = sws_getContext(
                        src->width, src->height, static_cast<AVPixelFormat>(src->format),
                        src->width, src->height, AV_PIX_FMT_BGRA,
                        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                    sws_w = src->width;
                    sws_h = src->height;
                    sws_fmt = src->format;
                    bgra_buf.resize(static_cast<size_t>(src->width) * static_cast<size_t>(src->height) * 4);
                    log::write(log::Level::Info, "VIDEO",
                               std::format("First decoded frame: {}x{} (fmt={} {})",
                                           src->width, src->height, src->format, using_hw ? "D3D11VA->CPU" : "SW"));
                    window.set_title(std::format("AirpWin — {}x{} ({})",
                                                 src->width, src->height, using_hw ? "D3D11VA" : "CPU"));
                }

                uint8_t* dst_data[4] = {bgra_buf.data(), nullptr, nullptr, nullptr};
                int dst_linesize[4] = {src->width * 4, 0, 0, 0};
                sws_scale(sws, src->data, src->linesize, 0, src->height, dst_data, dst_linesize);
                window.submit_bgra_frame(bgra_buf.data(), src->width * 4, src->width, src->height);
                ++frame_count;
                if (frame_count == 1 || frame_count % 300 == 0) {
                    log::write(log::Level::Debug, "VIDEO", std::format("Rendered frame #{} ({}x{})", frame_count, src->width, src->height));
                }
            }
            av_frame_unref(frame);
        }
    }

    log::write(log::Level::Net, "VIDEO", std::format("Mirroring stream closed ({} frames rendered)", frame_count));

    if (sws) sws_freeContext(sws);
    av_frame_free(&sw_frame);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    if (hw_device) av_buffer_unref(&hw_device);
    avcodec_free_context(&dec);
    EVP_CIPHER_CTX_free(aes_ctx);
    closesocket(sock);
}

} // namespace airp::video
