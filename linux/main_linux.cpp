#include "audio_alsa.hpp"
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
}

#include <atomic>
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
    std::array<uint8_t, 16> aes_key{};
    std::array<uint8_t, 16> aes_iv{};
    bool has_crypto = false;
    std::atomic<bool> audio_stop{false};
    std::thread audio_thread;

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
                    // SETUP #2: audio stream
                    uint16_t dport = 0, cport = 0;
                    int dfd = bind_udp_port(dport);
                    int cfd = bind_udp_port(cport);
                    if (dfd >= 0) {
                        audio_stop.store(true);
                        if (audio_thread.joinable()) audio_thread.join();
                        audio_stop.store(false);
                        audio_thread = std::thread(run_udp_audio, dfd, cfd, aes_key, aes_iv, has_crypto, std::ref(audio_stop));
                    }
                    plist_t streams = plist_new_array();
                    plist_t s = plist_new_dict();
                    plist_dict_set_item(s, "type", plist_new_uint(96));
                    plist_dict_set_item(s, "dataPort", plist_new_uint(dport));
                    plist_dict_set_item(s, "controlPort", plist_new_uint(cport));
                    plist_array_append_item(streams, s);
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
