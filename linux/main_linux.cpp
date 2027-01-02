#include "audio_alsa.hpp"
#include "video_drm.hpp"
#include "core/logger.hpp"
#include "mdns_avahi.hpp"
#include "protocol/airplay_capabilities.hpp"
#include "protocol/fairplay_v3.hpp"
#include "protocol/pairing.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <plist/plist.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <map>
#include <vector>

namespace airp::log {
void write(Level, std::string_view tag, std::string_view msg) {
    std::fprintf(stderr, "[%.*s] %.*s\n",
                 static_cast<int>(tag.size()), tag.data(),
                 static_cast<int>(msg.size()), msg.data());
}
} // namespace airp::log

namespace {
std::atomic<bool> g_running{true};
int g_srv_fd = -1;
void sig_handler(int) {
    g_running.store(false);
    if (g_srv_fd >= 0) {
        shutdown(g_srv_fd, SHUT_RDWR);
        close(g_srv_fd);
        g_srv_fd = -1;
    }
}

int bind_udp_port(uint16_t& port_out) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_out);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    port_out = ntohs(addr.sin_port);
    return fd;
}

int bind_tcp_port(uint16_t& port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_out);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    port_out = ntohs(addr.sin_port);
    return fd;
}

bool recv_exact(int fd, uint8_t* dst, size_t len, std::atomic<bool>& stop_flag) {
    size_t got = 0;
    while (got < len && !stop_flag.load() && g_running.load()) {
        ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return got == len;
}

void run_tcp_video(int listen_fd, std::array<uint8_t, 16> raw_ekey,
                   std::array<uint8_t, 32> ecdh_secret, uint64_t stream_conn_id,
                   std::atomic<bool>& stop_flag) {
    timeval tv{1, 0};
    setsockopt(listen_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int cli = -1;
    while (!stop_flag.load() && g_running.load()) {
        cli = accept(listen_fd, nullptr, nullptr);
        if (cli >= 0) break;
    }
    close(listen_fd);
    if (cli < 0) return;

    std::printf("[VIDEO] iPhone connected to mirroring TCP stream (connID=%llu)\n",
                static_cast<unsigned long long>(stream_conn_id));

    airp::linux_port::DrmOutput drm;
    if (!drm.open()) {
        close(cli);
        return;
    }

    uint8_t cat[48]{};
    std::memcpy(cat, raw_ekey.data(), 16);
    std::memcpy(cat + 16, ecdh_secret.data(), 32);
    uint8_t eaes[64]{};
    SHA512(cat, sizeof(cat), eaes);

    auto derive = [&](const std::string& label, std::array<uint8_t, 16>& out) {
        uint8_t d[64]{};
        EVP_MD_CTX* m = EVP_MD_CTX_new();
        EVP_DigestInit_ex(m, EVP_sha512(), nullptr);
        EVP_DigestUpdate(m, label.data(), label.size());
        EVP_DigestUpdate(m, eaes, 16);
        EVP_DigestFinal_ex(m, d, nullptr);
        EVP_MD_CTX_free(m);
        std::memcpy(out.data(), d, 16);
    };
    std::array<uint8_t, 16> skey{}, siv{};
    derive("AirPlayStreamKey" + std::to_string(stream_conn_id), skey);
    derive("AirPlayStreamIV" + std::to_string(stream_conn_id), siv);

    EVP_CIPHER_CTX* aes = EVP_CIPHER_CTX_new();
    EVP_DecryptInit_ex(aes, EVP_aes_128_ctr(), nullptr, skey.data(), siv.data());

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (ctx) {
        ctx->thread_count = 4;
        ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx->skip_loop_filter = AVDISCARD_ALL;
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
        }
    }
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws = nullptr;
    int last_w = 0, last_h = 0, last_fmt = -1;
    std::vector<uint8_t> rgb_tmp;
    std::vector<int> sx_tab, sy_tab;
    int nalu_len_size = 4;
    std::vector<uint8_t> sps_pps;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> annexb;

    using clk = std::chrono::steady_clock;
    auto stat_t0 = clk::now();
    int stat_frames = 0, stat_flips = 0, stat_busy = 0;
    double sum_dec = 0, sum_sws = 0, sum_copy = 0, sum_flip = 0;

    uint8_t hdr[128];
    while (!stop_flag.load() && g_running.load()) {
        if (!recv_exact(cli, hdr, 128, stop_flag)) break;
        uint32_t plen = 0;
        std::memcpy(&plen, hdr, 4);
        uint16_t ptype = 0;
        std::memcpy(&ptype, hdr + 4, 2);
        if (plen == 0 || plen > 8 * 1024 * 1024) break;

        payload.resize(plen);
        if (!recv_exact(cli, payload.data(), plen, stop_flag)) break;

        if ((ptype & 0xFF) == 1) {
            if (plen >= 7 && payload[0] == 1) {
                nalu_len_size = (payload[4] & 0x03) + 1;
                sps_pps.clear();
                size_t pos = 5;
                int nsps = payload[pos++] & 0x1F;
                for (int i = 0; i < nsps && pos + 2 <= plen; ++i) {
                    uint16_t l = static_cast<uint16_t>((payload[pos] << 8) | payload[pos + 1]);
                    pos += 2;
                    if (pos + l <= plen) {
                        sps_pps.insert(sps_pps.end(), {0, 0, 0, 1});
                        sps_pps.insert(sps_pps.end(), payload.begin() + pos, payload.begin() + pos + l);
                        pos += l;
                    }
                }
                if (pos < plen) {
                    int npps = payload[pos++];
                    for (int i = 0; i < npps && pos + 2 <= plen; ++i) {
                        uint16_t l = static_cast<uint16_t>((payload[pos] << 8) | payload[pos + 1]);
                        pos += 2;
                        if (pos + l <= plen) {
                            sps_pps.insert(sps_pps.end(), {0, 0, 0, 1});
                            sps_pps.insert(sps_pps.end(), payload.begin() + pos, payload.begin() + pos + l);
                            pos += l;
                        }
                    }
                }
            }
            continue;
        }

        if ((ptype & 0xFF) != 0) continue;

        int outl = 0;
        EVP_DecryptUpdate(aes, payload.data(), &outl, payload.data(), static_cast<int>(plen));

        annexb = sps_pps;
        sps_pps.clear();
        size_t pos = 0;
        while (pos + static_cast<size_t>(nalu_len_size) <= plen) {
            uint32_t nl = 0;
            for (int i = 0; i < nalu_len_size; ++i) nl = (nl << 8) | payload[pos + i];
            pos += static_cast<size_t>(nalu_len_size);
            if (nl == 0 || pos + nl > plen) break;
            annexb.insert(annexb.end(), {0, 0, 0, 1});
            annexb.insert(annexb.end(), payload.begin() + pos, payload.begin() + pos + nl);
            pos += nl;
        }

        if (ctx && pkt && frame && !annexb.empty()) {
            auto t0 = clk::now();
            pkt->data = annexb.data();
            pkt->size = static_cast<int>(annexb.size());
            if (avcodec_send_packet(ctx, pkt) >= 0) {
                while (avcodec_receive_frame(ctx, frame) >= 0) {
                    auto t1 = clk::now();
                    const uint32_t sw = drm.screen_width();
                    const uint32_t sh = drm.screen_height();
                    if (sw == 0 || sh == 0 || frame->width <= 0 || frame->height <= 0) continue;

                    double scale = std::min(static_cast<double>(sw) / frame->width,
                                            static_cast<double>(sh) / frame->height);
                    int dw = static_cast<int>(frame->width * scale) & ~1;
                    int dh = static_cast<int>(frame->height * scale) & ~1;
                    int dx = (static_cast<int>(sw) - dw) / 2;
                    int dy = (static_cast<int>(sh) - dh) / 2;

                    if (!sws || last_w != frame->width || last_h != frame->height || last_fmt != frame->format) {
                        if (sws) sws_freeContext(sws);
                        sws = nullptr;
                        if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) {
                            sws = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                                 dw, dh, AV_PIX_FMT_BGRA, SWS_POINT, nullptr, nullptr, nullptr);
                        }
                        last_w = frame->width;
                        last_h = frame->height;
                        last_fmt = frame->format;
                        rgb_tmp.resize(static_cast<size_t>(dw) * dh * 4);
                        sx_tab.resize(dw);
                        for (int x = 0; x < dw; ++x) sx_tab[x] = (x * frame->width) / dw;
                        sy_tab.resize(dh);
                        for (int y = 0; y < dh; ++y) sy_tab[y] = (y * frame->height) / dh;
                        drm.clear_both();
                    }
                    {
                        if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
                            // Fast 4-thread integer YUV420P -> BGRA nearest-neighbor
                            const uint8_t* Yp = frame->data[0];
                            const uint8_t* Up = frame->data[1];
                            const uint8_t* Vp = frame->data[2];
                            const int ys = frame->linesize[0];
                            const int us = frame->linesize[1];
                            const int vs = frame->linesize[2];
                            const int sw_src = frame->width;
                            const int sh_src = frame->height;

                            auto worker = [&](int y0, int y1) {
                                for (int y = y0; y < y1; ++y) {
                                    const int sy = sy_tab[y];
                                    const uint8_t* yrow = Yp + sy * ys;
                                    const uint8_t* urow = Up + (sy >> 1) * us;
                                    const uint8_t* vrow = Vp + (sy >> 1) * vs;
                                    uint32_t* dst_row = reinterpret_cast<uint32_t*>(rgb_tmp.data() + static_cast<size_t>(y) * dw * 4);
                                    for (int x = 0; x < dw; ++x) {
                                        const int sx = sx_tab[x];
                                        const int c = static_cast<int>(yrow[sx]) - 16;
                                        const int d = static_cast<int>(urow[sx >> 1]) - 128;
                                        const int e = static_cast<int>(vrow[sx >> 1]) - 128;
                                        int r = (298 * c + 409 * e + 128) >> 8;
                                        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                                        int b = (298 * c + 516 * d + 128) >> 8;
                                        r = r < 0 ? 0 : (r > 255 ? 255 : r);
                                        g = g < 0 ? 0 : (g > 255 ? 255 : g);
                                        b = b < 0 ? 0 : (b > 255 ? 255 : b);
                                        dst_row[x] = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                                     (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                                    }
                                }
                            };
                            std::thread t_a(worker, 0, dh / 4);
                            std::thread t_b(worker, dh / 4, dh / 2);
                            std::thread t_c(worker, dh / 2, (3 * dh) / 4);
                            worker((3 * dh) / 4, dh);
                            t_a.join();
                            t_b.join();
                            t_c.join();
                        } else if (sws) {
                            uint8_t* tmp_dst[1] = {rgb_tmp.data()};
                            int tmp_stride[1] = {dw * 4};
                            sws_scale(sws, frame->data, frame->linesize, 0, frame->height, tmp_dst, tmp_stride);
                        }
                        auto t2 = clk::now();

                        uint32_t stride = 0;
                        uint8_t* fb = drm.map_back_buffer(stride);
                        if (fb) {
                            const size_t row_bytes = static_cast<size_t>(dw) * 4;
                            for (int y = 0; y < dh; ++y) {
                                std::memcpy(fb + (dy + y) * stride + dx * 4,
                                            rgb_tmp.data() + y * row_bytes, row_bytes);
                            }
                            auto t3 = clk::now();
                            bool flipped = drm.present();
                            auto t4 = clk::now();

                            sum_dec += std::chrono::duration<double, std::milli>(t1 - t0).count();
                            sum_sws += std::chrono::duration<double, std::milli>(t2 - t1).count();
                            sum_copy += std::chrono::duration<double, std::milli>(t3 - t2).count();
                            sum_flip += std::chrono::duration<double, std::milli>(t4 - t3).count();
                            ++stat_frames;
                            if (flipped) ++stat_flips; else ++stat_busy;

                            double elapsed = std::chrono::duration<double>(t4 - stat_t0).count();
                            if (elapsed >= 2.0) {
                                std::printf("[VIDEO] %dx%d -> %dx%d | %.1f fps | dec=%.1fms sws=%.1fms copy=%.1fms flip=%.1fms (ok=%d busy=%d)\n",
                                            frame->width, frame->height, dw, dh,
                                            stat_frames / elapsed,
                                            sum_dec / stat_frames, sum_sws / stat_frames,
                                            sum_copy / stat_frames, sum_flip / stat_frames,
                                            stat_flips, stat_busy);
                                stat_t0 = t4;
                                stat_frames = stat_flips = stat_busy = 0;
                                sum_dec = sum_sws = sum_copy = sum_flip = 0;
                            }
                        }
                    }
                    t0 = clk::now();
                }
            }
        }
    }

    if (sws) sws_freeContext(sws);
    if (aes) EVP_CIPHER_CTX_free(aes);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    if (ctx) avcodec_free_context(&ctx);
    drm.close();
    close(cli);
    std::printf("[VIDEO] Mirroring stream ended\n");
}

void run_udp_audio(int data_fd, int ctrl_fd,
                   std::array<uint8_t, 16> aes_key,
                   std::array<uint8_t, 16> aes_iv,
                   bool has_crypto,
                   std::atomic<bool>& stop_flag) {
    airp::linux_port::AlsaOutput alsa;
    if (!alsa.open(44100, 2)) {
        close(data_fd);
        if (ctrl_fd >= 0) close(ctrl_fd);
        return;
    }

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (ctx) {
        ctx->sample_rate = 44100;
        ctx->ch_layout = AV_CHANNEL_LAYOUT_STEREO;
        static const uint8_t kAacEldExtradata[4] = {0xF8, 0xE8, 0x50, 0x00};
        ctx->extradata = static_cast<uint8_t*>(av_mallocz(4 + AV_INPUT_BUFFER_PADDING_SIZE));
        if (ctx->extradata) {
            std::memcpy(ctx->extradata, kAacEldExtradata, 4);
            ctx->extradata_size = 4;
        }
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
        }
    }
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwrContext* swr = nullptr;
    EVP_CIPHER_CTX* evp = EVP_CIPHER_CTX_new();

    timeval tv{0, 200000};
    setsockopt(data_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[4096];
    uint8_t dec[4096];
    std::vector<int16_t> pcm_out(4096 * 2);
    bool first_pkt = true;
    std::map<uint16_t, std::vector<uint8_t>> jitter;
    bool primed = false;
    uint16_t next_seq = 0;

    auto decode_and_play = [&](const uint8_t* raw, int raw_len) {
        if (raw_len <= 12) return;
        const uint8_t* payload = raw + 12;
        int plen = raw_len - 12;
        if (has_crypto && evp && plen >= 16) {
            const int blocks = (plen / 16) * 16;
            int outl = 0;
            EVP_DecryptInit_ex(evp, EVP_aes_128_cbc(), nullptr, aes_key.data(), aes_iv.data());
            EVP_CIPHER_CTX_set_padding(evp, 0);
            EVP_DecryptUpdate(evp, dec, &outl, payload, blocks);
            if (plen > blocks) {
                std::memcpy(dec + blocks, payload + blocks, static_cast<size_t>(plen - blocks));
            }
            payload = dec;
        }
        if (ctx && pkt && frame) {
            pkt->data = const_cast<uint8_t*>(payload);
            pkt->size = plen;
            if (avcodec_send_packet(ctx, pkt) >= 0) {
                while (avcodec_receive_frame(ctx, frame) >= 0) {
                    if (!swr) {
                        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
                        swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, 44100,
                                            &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
                                            frame->sample_rate, 0, nullptr);
                        if (swr) swr_init(swr);
                    }
                    if (swr) {
                        uint8_t* out_ptr[1] = {reinterpret_cast<uint8_t*>(pcm_out.data())};
                        int converted = swr_convert(swr, out_ptr, static_cast<int>(pcm_out.size() / 2),
                                                    const_cast<const uint8_t**>(frame->data), frame->nb_samples);
                        if (converted > 0) {
                            alsa.write_s16(pcm_out.data(), static_cast<size_t>(converted));
                        }
                    }
                }
            }
        }
    };

    while (!stop_flag.load() && g_running.load()) {
        ssize_t n = recvfrom(data_fd, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n <= 12) continue;

        if (first_pkt) {
            first_pkt = false;
            std::printf("[AUDIO] First RTP audio packet (%zd bytes, crypto=%d)\n", n, has_crypto ? 1 : 0);
        }

        uint16_t seq = static_cast<uint16_t>((buf[2] << 8) | buf[3]);
        if (primed && static_cast<int16_t>(seq - next_seq) < 0) {
            continue; // Discard old or duplicate packet
        }
        jitter.emplace(seq, std::vector<uint8_t>(buf, buf + n));

        if (!primed) {
            if (jitter.size() < 12) continue;
            primed = true;
            next_seq = jitter.begin()->first;
        }

        while (true) {
            auto it = jitter.find(next_seq);
            if (it != jitter.end()) {
                decode_and_play(it->second.data(), static_cast<int>(it->second.size()));
                jitter.erase(it);
                next_seq = static_cast<uint16_t>(next_seq + 1);
            } else if (jitter.size() > 24) {
                // Skip lost packet: advance to next available sequence
                next_seq = static_cast<uint16_t>(next_seq + 1);
            } else {
                break;
            }
        }
    }

    if (evp) EVP_CIPHER_CTX_free(evp);
    if (swr) swr_free(&swr);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    if (ctx) avcodec_free_context(&ctx);
    close(data_fd);
    if (ctrl_fd >= 0) close(ctrl_fd);
}

void send_rtsp_response(int fd, int cseq, int code, const char* status,
                        const std::string& content_type, const std::vector<uint8_t>& body) {
    std::string hdr = "RTSP/1.0 " + std::to_string(code) + " " + status + "\r\n";
    hdr += "CSeq: " + std::to_string(cseq) + "\r\n";
    if (!content_type.empty()) hdr += "Content-Type: " + content_type + "\r\n";
    hdr += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    send(fd, hdr.data(), hdr.size(), 0);
    if (!body.empty()) send(fd, body.data(), body.size(), 0);
}

void handle_client(int client_fd, const airp::protocol::PairingContext& pairing_ctx,
                   const std::vector<uint8_t>& info_bplist) {
    airp::protocol::PairVerifySession pv_sess;
    airp::protocol::FairPlayV3Session fp_sess;
    std::array<uint8_t, 16> raw_ekey{};
    std::array<uint8_t, 16> aes_key{};
    std::array<uint8_t, 16> aes_iv{};
    bool has_crypto = false;
    std::atomic<bool> audio_stop{false};
    std::thread audio_thread;
    std::atomic<bool> video_stop{false};
    std::thread video_thread;

    std::string rx;
    char tmp[4096];
    while (g_running.load()) {
        ssize_t n = recv(client_fd, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        rx.append(tmp, static_cast<size_t>(n));

        while (true) {
            size_t hdr_end = rx.find("\r\n\r\n");
            if (hdr_end == std::string::npos) break;

            std::string hdr = rx.substr(0, hdr_end);
            size_t cl = 0;
            int cseq = 0;
            if (auto p = hdr.find("Content-Length:"); p != std::string::npos) {
                cl = static_cast<size_t>(std::strtoul(hdr.c_str() + p + 15, nullptr, 10));
            }
            if (auto p = hdr.find("CSeq:"); p != std::string::npos) {
                cseq = std::atoi(hdr.c_str() + p + 5);
            }
            if (rx.size() < hdr_end + 4 + cl) break;

            std::vector<uint8_t> body(rx.begin() + hdr_end + 4, rx.begin() + hdr_end + 4 + cl);
            rx.erase(0, hdr_end + 4 + cl);

            const auto eol = hdr.find("\r\n");
            const std::string req_line = (eol == std::string::npos) ? hdr : hdr.substr(0, eol);
            std::printf("[RTSP] %s (body=%zuB)\n", req_line.c_str(), body.size());

            if (hdr.rfind("GET /info", 0) == 0) {
                send_rtsp_response(client_fd, cseq, 200, "OK", "application/x-apple-binary-plist", info_bplist);
            } else if (hdr.rfind("POST /pair-setup", 0) == 0) {
                std::vector<uint8_t> rsp;
                pairing_ctx.handle_pair_setup(body, rsp);
                send_rtsp_response(client_fd, cseq, 200, "OK", "application/octet-stream", rsp);
            } else if (hdr.rfind("POST /pair-verify", 0) == 0) {
                std::vector<uint8_t> rsp;
                std::string err;
                pairing_ctx.handle_pair_verify(pv_sess, body, rsp, err);
                send_rtsp_response(client_fd, cseq, 200, "OK", "application/octet-stream", rsp);
            } else if (hdr.rfind("POST /fp-setup", 0) == 0) {
                std::vector<uint8_t> rsp;
                std::string err;
                fp_sess.handle_fp_setup(body, rsp, err);
                send_rtsp_response(client_fd, cseq, 200, "OK", "application/octet-stream", rsp);
            } else if (hdr.rfind("SETUP", 0) == 0) {
                plist_t req_pl = nullptr;
                if (!body.empty()) {
                    plist_from_memory(reinterpret_cast<const char*>(body.data()), static_cast<uint32_t>(body.size()), &req_pl, nullptr);
                }
                plist_t req_streams = req_pl ? plist_dict_get_item(req_pl, "streams") : nullptr;
                plist_t resp = plist_new_dict();

                if (!req_streams) {
                    // SETUP #1: session / timing / eventPort / ekey / eiv
                    if (req_pl) {
                        plist_t ek = plist_dict_get_item(req_pl, "ekey");
                        plist_t ei = plist_dict_get_item(req_pl, "eiv");
                        if (ek && plist_get_node_type(ek) == PLIST_DATA && ei && plist_get_node_type(ei) == PLIST_DATA) {
                            uint64_t ek_l = 0, ei_l = 0;
                            const char* ek_p = plist_get_data_ptr(ek, &ek_l);
                            const char* ei_p = plist_get_data_ptr(ei, &ei_l);
                            if (ek_p && ek_l == 72 && ei_p && ei_l == 16) {
                                std::array<uint8_t, 72> ek72{};
                                std::memcpy(ek72.data(), ek_p, 72);
                                std::memcpy(aes_iv.data(), ei_p, 16);
                                std::array<uint8_t, 16> raw_key{};
                                if (fp_sess.decrypt_ekey(ek72, raw_key)) {
                                    raw_ekey = raw_key;
                                    uint8_t cat[48]{};
                                    std::memcpy(cat, raw_key.data(), 16);
                                    std::memcpy(cat + 16, pv_sess.shared_secret.data(), 32);
                                    uint8_t digest[64]{};
                                    SHA512(cat, sizeof(cat), digest);
                                    std::memcpy(aes_key.data(), digest, 16);
                                    has_crypto = true;
                                }
                            }
                        }
                    }
                    uint16_t tport = 0;
                    int tfd = bind_udp_port(tport);
                    if (tfd >= 0) {
                        std::thread([tfd]() {
                            uint8_t buf[64];
                            timeval tv{0, 500000};
                            setsockopt(tfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                            while (g_running.load()) {
                                sockaddr_in cli{};
                                socklen_t clen = sizeof(cli);
                                ssize_t n = recvfrom(tfd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&cli), &clen);
                                if (n >= 32 && (buf[1] & 0x7F) == 82) {
                                    buf[1] = 0xD3; // NTP timing response (PT=83)
                                    sendto(tfd, buf, 32, 0, reinterpret_cast<sockaddr*>(&cli), clen);
                                }
                            }
                            close(tfd);
                        }).detach();
                    }
                    plist_dict_set_item(resp, "eventPort", plist_new_uint(0));
                    plist_dict_set_item(resp, "timingPort", plist_new_uint(tport));
                } else {
                    // SETUP #2: audio (type 96) or video mirroring (type 110)
                    plist_t streams = plist_new_array();
                    uint32_t nstreams = plist_array_get_size(req_streams);
                    for (uint32_t i = 0; i < nstreams; ++i) {
                        plist_t item = plist_array_get_item(req_streams, i);
                        plist_t tnode = item ? plist_dict_get_item(item, "type") : nullptr;
                        uint64_t stype = 0;
                        if (tnode) plist_get_uint_val(tnode, &stype);

                        if (stype == 110) {
                            uint64_t conn_id = 0;
                            plist_t cnode = plist_dict_get_item(item, "streamConnectionID");
                            if (cnode) plist_get_uint_val(cnode, &conn_id);
                            uint16_t vport = 0;
                            int vfd = bind_tcp_port(vport);
                            if (vfd >= 0) {
                                video_stop.store(true);
                                if (video_thread.joinable()) video_thread.join();
                                video_stop.store(false);
                                video_thread = std::thread(run_tcp_video, vfd, raw_ekey,
                                                           pv_sess.shared_secret, conn_id,
                                                           std::ref(video_stop));
                            }
                            plist_t s = plist_new_dict();
                            plist_dict_set_item(s, "type", plist_new_uint(110));
                            plist_dict_set_item(s, "dataPort", plist_new_uint(vport));
                            plist_array_append_item(streams, s);
                        } else {
                            uint16_t dport = 0, cport = 0;
                            int dfd = bind_udp_port(dport);
                            int cfd = bind_udp_port(cport);
                            if (dfd >= 0) {
                                audio_stop.store(true);
                                if (audio_thread.joinable()) audio_thread.join();
                                audio_stop.store(false);
                                audio_thread = std::thread(run_udp_audio, dfd, cfd, aes_key, aes_iv, has_crypto, std::ref(audio_stop));
                            }
                            plist_t s = plist_new_dict();
                            plist_dict_set_item(s, "type", plist_new_uint(96));
                            plist_dict_set_item(s, "dataPort", plist_new_uint(dport));
                            plist_dict_set_item(s, "controlPort", plist_new_uint(cport));
                            plist_array_append_item(streams, s);
                        }
                    }
                    plist_dict_set_item(resp, "streams", streams);
                }

                if (req_pl) plist_free(req_pl);
                char* bin = nullptr;
                uint32_t blen = 0;
                plist_to_bin(resp, &bin, &blen);
                std::vector<uint8_t> out(reinterpret_cast<uint8_t*>(bin), reinterpret_cast<uint8_t*>(bin) + blen);
                plist_mem_free(bin);
                plist_free(resp);
                send_rtsp_response(client_fd, cseq, 200, "OK", "application/x-apple-binary-plist", out);
            } else if (hdr.rfind("GET_PARAMETER", 0) == 0) {
                std::string vol = "volume: -15.000000\r\n";
                std::vector<uint8_t> out(vol.begin(), vol.end());
                send_rtsp_response(client_fd, cseq, 200, "OK", "text/parameters", out);
            } else if (hdr.rfind("TEARDOWN", 0) == 0) {
                audio_stop.store(true);
                send_rtsp_response(client_fd, cseq, 200, "OK", "", {});
                break;
            } else {
                send_rtsp_response(client_fd, cseq, 200, "OK", "", {});
            }
        }
    }
    audio_stop.store(true);
    if (audio_thread.joinable()) audio_thread.join();
    video_stop.store(true);
    if (video_thread.joinable()) video_thread.join();
    close(client_fd);
}
} // namespace

int main(int argc, char* argv[]) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::signal(SIGINT, sig_handler);
    std::signal(SIGTERM, sig_handler);

    std::string name = "AirpWin-Box";
    uint16_t port = 7000;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--name" && i + 1 < argc) name = argv[++i];
        if (std::string(argv[i]) == "--port" && i + 1 < argc) port = static_cast<uint16_t>(std::atoi(argv[++i]));
    }

    airp::linux_port::MdnsAvahi mdns;
    if (!mdns.publish(name, port, "D8BBC16734A1")) {
        std::fprintf(stderr, "Failed to publish mDNS via Avahi\n");
        return 1;
    }

    airp::protocol::PairingContext pairing_ctx;
    if (!pairing_ctx.init()) {
        std::fprintf(stderr, "Failed to init PairingContext\n");
        return 1;
    }

    airp::net::DeviceIdentity id{};
    id.display_name = name;
    id.mac_colon = "D8:BB:C1:67:34:A1";
    id.pi_uuid = "d8bbc167-5a1b-4c2d-9e3f-d8bbc16734a1";
    const auto info_bplist = airp::protocol::build_info_binary_plist(id, pairing_ctx.ed25519_public_key());

    g_srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    int srv = g_srv_fd;
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(srv, 8) < 0) {
        std::perror("bind/listen");
        return 1;
    }

    std::printf("[READY] %s listening on port %u (armhf Linux AirPlay Audio)\n", name.c_str(), port);
    while (g_running.load()) {
        int cfd = accept(srv, nullptr, nullptr);
        if (cfd >= 0) {
            std::thread(handle_client, cfd, std::cref(pairing_ctx), std::cref(info_bplist)).detach();
        }
    }

    close(srv);
    mdns.stop();
    return 0;
}
