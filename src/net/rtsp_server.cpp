#include "net/rtsp_server.hpp"

#include "core/logger.hpp"
#include "core/session_manager.hpp"
#include "audio/audio_player.hpp"
#include "protocol/airplay_capabilities.hpp"
#include "protocol/fairplay_v3.hpp"
#include "video/mirror_decoder.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <plist/plist.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace airp::net {

namespace {

struct HttpRequest {
    std::string method;
    std::string target;
    std::string version;
    std::map<std::string, std::string> headers; // lowercase keys
    std::vector<uint8_t> body;
};

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    return s;
}

bool send_all(SOCKET sock, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = send(sock, data + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string build_response(
    std::string_view proto,
    int status,
    std::string_view reason,
    std::string_view cseq,
    std::string_view content_type,
    std::string_view body
) {
    std::string resp = std::format("{} {} {}\r\n", proto, status, reason);
    resp += "Server: AirTunes/220.68\r\n";
    if (!cseq.empty()) {
        resp += std::format("CSeq: {}\r\n", cseq);
    }
    if (!content_type.empty()) {
        resp += std::format("Content-Type: {}\r\n", content_type);
    }
    resp += std::format("Content-Length: {}\r\n", body.size());
    resp += "\r\n";
    resp.append(body);
    return resp;
}

bool read_request(SOCKET sock, std::vector<uint8_t>& pending, HttpRequest& req) {
    constexpr size_t kMaxHeaderBytes = 64 * 1024;
    constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;
    const std::string sep = "\r\n\r\n";

    size_t header_end = std::string::npos;
    while (true) {
        auto it = std::search(pending.begin(), pending.end(), sep.begin(), sep.end());
        if (it != pending.end()) {
            header_end = static_cast<size_t>(it - pending.begin());
            break;
        }
        if (pending.size() > kMaxHeaderBytes) return false;

        char buf[4096];
        const int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        pending.insert(pending.end(), buf, buf + n);
    }

    const std::string header_text(reinterpret_cast<const char*>(pending.data()), header_end);
    std::istringstream iss(header_text);
    std::string line;
    if (!std::getline(iss, line)) return false;
    line = trim(line);
    {
        std::istringstream rline(line);
        if (!(rline >> req.method >> req.target >> req.version)) return false;
    }

    while (std::getline(iss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        const auto pos = line.find(':');
        if (pos == std::string::npos) continue;
        std::string key = to_lower(trim(line.substr(0, pos)));
        std::string val = trim(line.substr(pos + 1));
        req.headers[std::move(key)] = std::move(val);
    }

    const size_t body_start = header_end + sep.size();
    size_t content_length = 0;
    if (auto it = req.headers.find("content-length"); it != req.headers.end()) {
        try {
            content_length = static_cast<size_t>(std::stoull(it->second));
        } catch (...) {
            return false;
        }
    }
    if (content_length > kMaxBodyBytes) return false;

    while (pending.size() - body_start < content_length) {
        char buf[4096];
        const int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        pending.insert(pending.end(), buf, buf + n);
    }

    req.body.assign(pending.begin() + static_cast<ptrdiff_t>(body_start),
                    pending.begin() + static_cast<ptrdiff_t>(body_start + content_length));
    pending.erase(pending.begin(),
                  pending.begin() + static_cast<ptrdiff_t>(body_start + content_length));
    return true;
}

void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

void write_ntp_now(uint8_t* out8) {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    // FILETIME epoch = 1601-01-01; NTP epoch = 1900-01-01 (diff = 9435484800 seconds)
    constexpr uint64_t kTicksPerSec = 10000000ULL;
    constexpr uint64_t kNtpToFiletimeDiffSec = 9435484800ULL;
    const uint64_t sec_1601 = uli.QuadPart / kTicksPerSec;
    const uint64_t rem_ticks = uli.QuadPart % kTicksPerSec;
    const uint32_t ntp_sec = static_cast<uint32_t>(sec_1601 - kNtpToFiletimeDiffSec);
    const uint32_t ntp_frac = static_cast<uint32_t>((rem_ticks * 4294967296ULL) / kTicksPerSec);
    write_be32(out8, ntp_sec);
    write_be32(out8 + 4, ntp_frac);
}

} // namespace

RtspServer::RtspServer(
    DeviceIdentity identity,
    const protocol::PairingContext& pairing,
    video::D3D11Window& window,
    uint16_t port
)
    : identity_(std::move(identity)), pairing_(pairing), window_(window), port_(port) {}

RtspServer::~RtspServer() {
    stop();
}

void RtspServer::stop() {
    running_.store(false);
    const SOCKET s = static_cast<SOCKET>(listen_socket_.exchange(static_cast<uintptr_t>(INVALID_SOCKET)));
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
}

bool RtspServer::listen_socket_open() {
    if (listen_socket_.load() != static_cast<uintptr_t>(INVALID_SOCKET)) {
        return true;
    }

    last_error_ = 0;
    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) {
        last_error_ = WSAGetLastError();
        log::write(log::Level::Error, "RTSP", std::format("socket() failed: {}", last_error_));
        return false;
    }

    BOOL exclusive = TRUE;
    setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);

    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        last_error_ = WSAGetLastError();
        log::write(log::Level::Error, "RTSP", std::format("bind(:{}) failed: {}", port_, last_error_));
        closesocket(listen_sock);
        return false;
    }

    if (listen(listen_sock, SOMAXCONN) == SOCKET_ERROR) {
        last_error_ = WSAGetLastError();
        log::write(log::Level::Error, "RTSP", std::format("listen() failed: {}", last_error_));
        closesocket(listen_sock);
        return false;
    }

    listen_socket_.store(static_cast<uintptr_t>(listen_sock));
    running_.store(true);
    log::write(log::Level::Info, "RTSP",
               std::format("Listening on 0.0.0.0:{} (LAN IP {})", port_, identity_.ipv4));
    return true;
}

bool RtspServer::run() {
    if (!listen_socket_open()) {
        return false;
    }

    SOCKET listen_sock = static_cast<SOCKET>(listen_socket_.load());

    while (running_.load()) {
        sockaddr_in client_addr{};
        int client_len = sizeof(client_addr);
        SOCKET client = accept(listen_sock, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client == INVALID_SOCKET) {
            if (!running_.load()) break;
            log::write(log::Level::Warn, "RTSP", std::format("accept() failed: {}", WSAGetLastError()));
            continue;
        }

        char ip_buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
        const uint16_t peer_port = ntohs(client_addr.sin_port);

        std::thread([this, client, ip = std::string(ip_buf), peer_port]() {
            handle_client(static_cast<uintptr_t>(client), ip, peer_port);
        }).detach();
    }

    return true;
}

void RtspServer::handle_client(uintptr_t socket_handle, const std::string& peer_ip, uint16_t peer_port) {
    SOCKET sock = static_cast<SOCKET>(socket_handle);
    BOOL nodelay = TRUE;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    BOOL keepalive = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));
    log::write(log::Level::Net, "CONN", std::format("Client connected {}:{}", peer_ip, peer_port));

    std::vector<uint8_t> pending;
    protocol::PairVerifySession pv_session;
    protocol::FairPlayV3Session fp_session;
    std::array<uint8_t, 16> session_ekey{};
    std::array<uint8_t, 16> session_eiv{};
    bool has_session_ekey = false;
    std::string client_name = peer_ip;
    std::string client_device_id;

    static core::SessionManager g_session_manager;
    auto session = g_session_manager.create_session(peer_ip, window_);
    video::D3D11Window& win = *session->target_window;
    bool has_session_eiv = false;
    std::atomic<float> audio_volume_db{-15.0f};
    std::atomic<bool> audio_stop{false};
    std::vector<SOCKET> stream_sockets;
    std::vector<std::thread> audio_threads;
    while (running_.load()) {
        HttpRequest req;
        if (!read_request(sock, pending, req)) {
            break;
        }

        const std::string cseq = req.headers.contains("cseq") ? req.headers.at("cseq") : "";
        const std::string ua = req.headers.contains("user-agent") ? req.headers.at("user-agent") : "";
        const std::string ct = req.headers.contains("content-type") ? req.headers.at("content-type") : "";

        log::write(
            log::Level::Net,
            "REQ",
            std::format("{} {} {} | from={}:{} | CSeq={} | CT='{}' | UA='{}' | body={}B",
                        req.method, req.target, req.version, peer_ip, peer_port, cseq, ct, ua, req.body.size())
        );

        for (const auto& [k, v] : req.headers) {
            if (k == "cseq" || k == "user-agent" || k == "content-type" || k == "content-length") continue;
            log::write(log::Level::Debug, "HDR", std::format("  {}: {}", k, v));
        }

        if (!req.body.empty()) {
            log::hex_preview("BODY", req.body, 96);
        }

        const std::string proto = req.version.starts_with("RTSP") ? "RTSP/1.0" : "HTTP/1.1";
        std::string resp;

        if (req.method == "GET" && req.target.starts_with("/info")) {
            const auto bplist = protocol::build_info_binary_plist(identity_, pairing_.ed25519_public_key());
            std::string_view sv(reinterpret_cast<const char*>(bplist.data()), bplist.size());
            resp = build_response(proto, 200, "OK", cseq, "application/x-apple-binary-plist", sv);
            log::write(log::Level::Info, "RSP", std::format("200 OK (/info bplist00 {}B)", bplist.size()));
        } else if (req.method == "GET" && req.target == "/server-info") {
            const std::string body = protocol::build_server_info_plist(identity_, port_);
            resp = build_response(proto, 200, "OK", cseq, "text/x-apple-plist+xml", body);
            log::write(log::Level::Info, "RSP", "200 OK (/server-info XML plist)");
        } else if (req.method == "POST" && req.target == "/pair-setup") {
            std::vector<uint8_t> out;
            if (pairing_.handle_pair_setup(req.body, out)) {
                std::string_view sv(reinterpret_cast<const char*>(out.data()), out.size());
                resp = build_response(proto, 200, "OK", cseq, "application/octet-stream", sv);
                log::write(log::Level::Info, "RSP", "200 OK (POST /pair-setup — Ed25519 32B sent)");
            } else {
                resp = build_response(proto, 400, "Bad Request", cseq, "", "");
                log::write(log::Level::Error, "RSP", "400 Bad Request (POST /pair-setup)");
            }
        } else if (req.method == "POST" && req.target == "/pair-verify") {
            std::vector<uint8_t> out;
            std::string err;
            if (pairing_.handle_pair_verify(pv_session, req.body, out, err)) {
                std::string_view sv(reinterpret_cast<const char*>(out.data()), out.size());
                resp = build_response(proto, 200, "OK", cseq, out.empty() ? "" : "application/octet-stream", sv);
                if (pv_session.verified) {
                    log::write(log::Level::Info, "RSP", "200 OK (POST /pair-verify stage 2 — PAIRING VERIFIED!)");
                } else {
                    log::write(log::Level::Info, "RSP", std::format("200 OK (POST /pair-verify stage 1 — {}B sent)", out.size()));
                }
            } else {
                resp = build_response(proto, 401, "Unauthorized", cseq, "", "");
                log::write(log::Level::Error, "RSP", std::format("401 Unauthorized (POST /pair-verify): {}", err));
            }
        } else if (req.method == "POST" && req.target == "/fp-setup2") {
            resp = build_response(proto, 404, "Not Found", cseq, "", "");
            log::write(log::Level::Info, "RSP", "404 Not Found (POST /fp-setup2 — keep client in mirroring mode)");
        } else if (req.method == "POST" && req.target == "/fp-setup") {
            std::vector<uint8_t> out;
            std::string err;
            if (fp_session.handle_fp_setup(req.body, out, err)) {
                std::string_view sv(reinterpret_cast<const char*>(out.data()), out.size());
                resp = build_response(proto, 200, "OK", cseq, "application/octet-stream", sv);
                log::write(log::Level::Info, "RSP",
                           std::format("200 OK (POST /fp-setup {}B -> {}B)", req.body.size(), out.size()));
            } else {
                resp = build_response(proto, 400, "Bad Request", cseq, "", "");
                log::write(log::Level::Error, "RSP", std::format("400 Bad Request (POST /fp-setup): {}", err));
            }
        } else if (req.method == "SETUP") {
            plist_t req_plist = nullptr;
            if (!req.body.empty()) {
                plist_from_memory(reinterpret_cast<const char*>(req.body.data()),
                                  static_cast<uint32_t>(req.body.size()), &req_plist, nullptr);
            }
            if (req_plist && plist_get_node_type(req_plist) == PLIST_DICT) {
                // Log top-level keys (timingPort, ekey, eiv, streams, etc.)
                plist_dict_iter it = nullptr;
                plist_dict_new_iter(req_plist, &it);
                plist_t val = nullptr;
                char* key = nullptr;
                while (it) {
                    plist_dict_next_item(req_plist, it, &key, &val);
                    if (!key) break;
                    const plist_type t = plist_get_node_type(val);
                    if (t == PLIST_UINT) {
                        uint64_t u = 0;
                        plist_get_uint_val(val, &u);
                        log::write(log::Level::Info, "SETUP", std::format("  {} = {}", key, u));
                    } else if (t == PLIST_STRING) {
                        char* s = nullptr;
                        plist_get_string_val(val, &s);
                        if (std::string(key) == "name" && s && *s) {
                            client_name = s;
                        } else if (std::string(key) == "deviceID" && s && *s) {
                            client_device_id = s;
                        }
                        log::write(log::Level::Info, "SETUP", std::format("  {} = '{}'", key, s ? s : ""));
                        if (s) plist_mem_free(s);
                    } else if (t == PLIST_DATA) {
                        uint64_t dlen = 0;
                        const char* dptr = plist_get_data_ptr(val, &dlen);
                        if (std::string(key) == "ekey" && dlen == 72 && fp_session.has_keymsg()) {
                            if (fp_session.decrypt_ekey({reinterpret_cast<const uint8_t*>(dptr), 72}, session_ekey)) {
                                has_session_ekey = true;
                                log::write(log::Level::Info, "SETUP", "  ekey (72B) DECRYPTED to AES-128 key OK!");
                            }
                        } else if (std::string(key) == "eiv" && dlen == 16 && dptr) {
                            std::memcpy(session_eiv.data(), dptr, 16);
                            has_session_eiv = true;
                            log::write(log::Level::Info, "SETUP", "  eiv (16B) saved");
                        } else {
                            log::write(log::Level::Info, "SETUP", std::format("  {} = <data {}B>", key, dlen));
                        }
                    } else if (t == PLIST_ARRAY && std::string(key) == "streams") {
                        const uint32_t sc = plist_array_get_size(val);
                        log::write(log::Level::Info, "SETUP", std::format("  streams = [{} item(s)]", sc));
                    }
                    free(key);
                }
                free(it);
                g_session_manager.update_session_identity(session->id, client_device_id, client_name);

                // Build minimal SETUP response bplist00 with eventPort / timingPort / streams.
                plist_t rsp_plist = plist_new_dict();
                plist_t streams_in = plist_dict_get_item(req_plist, "streams");
                if (streams_in && plist_get_node_type(streams_in) == PLIST_ARRAY) {
                    plist_t streams_out = plist_new_array();
                    const uint32_t count = plist_array_get_size(streams_in);
                    for (uint32_t i = 0; i < count; ++i) {
                        plist_t st = plist_array_get_item(streams_in, i);
                        if (!st || plist_get_node_type(st) != PLIST_DICT) continue;
                        uint64_t stype = 0;
                        uint64_t stream_conn_id = 0;
                        if (plist_t tn = plist_dict_get_item(st, "type")) {
                            plist_get_uint_val(tn, &stype);
                        }
                        if (plist_t cn = plist_dict_get_item(st, "streamConnectionID")) {
                            plist_get_uint_val(cn, &stream_conn_id);
                        }
                        uint8_t audio_ct = 8;
                        if (plist_t ct_n = plist_dict_get_item(st, "ct")) {
                            uint64_t ct_v = 0;
                            plist_get_uint_val(ct_n, &ct_v);
                            audio_ct = static_cast<uint8_t>(ct_v);
                            log::write(log::Level::Info, "SETUP",
                                       std::format("    stream[{}]: type={} ct={} (audio codec)", i, stype, ct_v));
                        } else {
                            log::write(log::Level::Info, "SETUP",
                                       std::format("    stream[{}]: type={}", i, stype));
                        }
                        plist_t so = plist_new_dict();
                        plist_dict_set_item(so, "type", plist_new_uint(stype));

                        if (stype == 110) {
                            // Mirroring TCP data port (diagnostic listener)
                            SOCKET vs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                            sockaddr_in va{};
                            va.sin_family = AF_INET;
                            va.sin_addr.s_addr = htonl(INADDR_ANY);
                            va.sin_port = 0;
                            if (vs != INVALID_SOCKET && bind(vs, reinterpret_cast<sockaddr*>(&va), sizeof(va)) == 0 && listen(vs, 2) == 0) {
                                int vlen = sizeof(va);
                                getsockname(vs, reinterpret_cast<sockaddr*>(&va), &vlen);
                                const uint16_t vport = ntohs(va.sin_port);
                                stream_sockets.push_back(vs);
                                plist_dict_set_item(so, "dataPort", plist_new_uint(vport));
                                log::write(log::Level::Info, "VIDEO",
                                           std::format("Mirroring TCP listener ready on port {} (connID={})", vport, stream_conn_id));
                                const auto ekey_copy = session_ekey;
                                const auto ecdh_copy = pv_session.shared_secret;
                                const bool has_key = has_session_ekey;
                                std::thread([this, session, vs, vport, ekey_copy, ecdh_copy, has_key, stream_conn_id]() {
                                    SOCKET c = accept(vs, nullptr, nullptr);
                                    if (c != INVALID_SOCKET) {
                                        BOOL nodelay = TRUE;
                                        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
                                        int rcv_buf = 2 * 1024 * 1024;
                                        setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv_buf), sizeof(rcv_buf));
                                        log::write(log::Level::Net, "VIDEO",
                                                   std::format("iPhone connected to video stream port {}!", vport));
                                        if (has_key) {
                                            video::run_mirror_video_session(
                                                static_cast<uintptr_t>(c), ekey_copy, ecdh_copy, stream_conn_id, *session->video_sink);
                                        } else {
                                            log::write(log::Level::Error, "VIDEO", "Missing decrypted ekey; cannot decrypt stream");
                                            closesocket(c);
                                        }
                                    }
                                }).detach();
                            }
                        } else if (stype == 96) {
                            // Audio UDP data + control ports
                            SOCKET as = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                            SOCKET cs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                            sockaddr_in aa{};
                            aa.sin_family = AF_INET;
                            aa.sin_addr.s_addr = htonl(INADDR_ANY);
                            aa.sin_port = 0;
                            uint16_t aport = 0, cport = 0;
                            if (as != INVALID_SOCKET && bind(as, reinterpret_cast<sockaddr*>(&aa), sizeof(aa)) == 0) {
                                int alen = sizeof(aa);
                                getsockname(as, reinterpret_cast<sockaddr*>(&aa), &alen);
                                aport = ntohs(aa.sin_port);
                                stream_sockets.push_back(as);
                            }
                            if (cs != INVALID_SOCKET) {
                                sockaddr_in ca{};
                                ca.sin_family = AF_INET;
                                ca.sin_addr.s_addr = htonl(INADDR_ANY);
                                ca.sin_port = 0;
                                if (bind(cs, reinterpret_cast<sockaddr*>(&ca), sizeof(ca)) == 0) {
                                    int clen = sizeof(ca);
                                    getsockname(cs, reinterpret_cast<sockaddr*>(&ca), &clen);
                                    cport = ntohs(ca.sin_port);
                                    stream_sockets.push_back(cs);
                                } else {
                                    closesocket(cs);
                                    cs = INVALID_SOCKET;
                                }
                            }
                            plist_dict_set_item(so, "dataPort", plist_new_uint(aport));
                            plist_dict_set_item(so, "controlPort", plist_new_uint(cport));
                            log::write(log::Level::Info, "AUDIO",
                                       std::format("Audio UDP ports ready: data={} control={} ct={}", aport, cport, audio_ct));
                            win.set_connected_device(client_name);
                            if (as != INVALID_SOCKET && has_session_ekey && has_session_eiv) {
                                // Clean up any previous audio stream thread before spawning the new one.
                                if (!audio_threads.empty()) {
                                    audio_stop.store(true);
                                    for (auto& t : audio_threads) {
                                        if (t.joinable()) t.join();
                                    }
                                    audio_threads.clear();
                                }
                                const auto ekey_copy = session_ekey;
                                const auto ecdh_copy = pv_session.shared_secret;
                                const auto eiv_copy = session_eiv;
                                audio_stop.store(false);
                                audio_threads.emplace_back([as, cs, audio_ct, ekey_copy, ecdh_copy, eiv_copy, &audio_volume_db, &audio_stop]() {
                                    audio::run_audio_session(
                                        static_cast<uintptr_t>(as),
                                        static_cast<uintptr_t>(cs),
                                        audio_ct,
                                        ekey_copy,
                                        ecdh_copy,
                                        eiv_copy,
                                        audio_volume_db,
                                        audio_stop
                                    );
                                });
                            }
                        }
                        plist_array_append_item(streams_out, so);
                    }
                    plist_dict_set_item(rsp_plist, "streams", streams_out);
                } else {
                    // First SETUP: open real eventPort (TCP listener) and timingPort (UDP NTP responder).
                    SOCKET es = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    uint16_t eport = 0;
                    sockaddr_in ea{};
                    ea.sin_family = AF_INET;
                    ea.sin_addr.s_addr = htonl(INADDR_ANY);
                    ea.sin_port = 0;
                    if (es != INVALID_SOCKET && bind(es, reinterpret_cast<sockaddr*>(&ea), sizeof(ea)) == 0 && listen(es, 2) == 0) {
                        int elen = sizeof(ea);
                        getsockname(es, reinterpret_cast<sockaddr*>(&ea), &elen);
                        eport = ntohs(ea.sin_port);
                        stream_sockets.push_back(es);
                        log::write(log::Level::Info, "EVENT", std::format("Event TCP listener ready on port {}", eport));
                        std::thread([es, eport]() {
                            SOCKET ec = accept(es, nullptr, nullptr);
                            if (ec != INVALID_SOCKET) {
                                log::write(log::Level::Net, "EVENT", std::format("Client connected to eventPort {}", eport));
                                char ebuf[1024];
                                while (recv(ec, ebuf, sizeof(ebuf), 0) > 0) {}
                                closesocket(ec);
                            }
                        }).detach();
                    }

                    SOCKET ts = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    uint16_t tport = 0;
                    sockaddr_in ta{};
                    ta.sin_family = AF_INET;
                    ta.sin_addr.s_addr = htonl(INADDR_ANY);
                    ta.sin_port = 0;
                    if (ts != INVALID_SOCKET && bind(ts, reinterpret_cast<sockaddr*>(&ta), sizeof(ta)) == 0) {
                        int tlen = sizeof(ta);
                        getsockname(ts, reinterpret_cast<sockaddr*>(&ta), &tlen);
                        tport = ntohs(ta.sin_port);
                        stream_sockets.push_back(ts);
                        log::write(log::Level::Info, "TIME", std::format("Timing UDP listener ready on port {}", tport));
                        std::thread([ts]() {
                            uint8_t pkt[64];
                            sockaddr_in from{};
                            while (true) {
                                int flen = sizeof(from);
                                const int n = recvfrom(ts, reinterpret_cast<char*>(pkt), sizeof(pkt), 0,
                                                       reinterpret_cast<sockaddr*>(&from), &flen);
                                if (n <= 0) break;
                                // Proper NTP timing reply (32 bytes) with real Receive & Transmit timestamps.
                                if (n >= 32 && (pkt[1] == 0x52 || pkt[1] == 0xD2)) {
                                    uint8_t reply[32]{};
                                    reply[0] = 0x80;
                                    reply[1] = 0xD3;
                                    reply[2] = pkt[2];
                                    reply[3] = pkt[3];
                                    // Originate timestamp = client's transmit timestamp (bytes 24..31)
                                    std::memcpy(reply + 8, pkt + 24, 8);
                                    // Receive timestamp (bytes 16..23) & Transmit timestamp (bytes 24..31)
                                    write_ntp_now(reply + 16);
                                    std::memcpy(reply + 24, reply + 16, 8);
                                    sendto(ts, reinterpret_cast<const char*>(reply), sizeof(reply), 0,
                                           reinterpret_cast<sockaddr*>(&from), flen);
                                }
                            }
                        }).detach();
                    }

                    plist_dict_set_item(rsp_plist, "eventPort", plist_new_uint(eport));
                    plist_dict_set_item(rsp_plist, "timingPort", plist_new_uint(tport));
                }

                char* bdata = nullptr;
                uint32_t blen = 0;
                plist_to_bin(rsp_plist, &bdata, &blen);
                plist_free(rsp_plist);
                plist_free(req_plist);

                std::string_view sv(bdata ? bdata : "", blen);
                resp = build_response(proto, 200, "OK", cseq, "application/x-apple-binary-plist", sv);
                if (bdata) plist_mem_free(bdata);
                log::write(log::Level::Info, "RSP", std::format("200 OK (SETUP bplist00 {}B)", blen));
            } else {
                if (req_plist) plist_free(req_plist);
                resp = build_response(proto, 200, "OK", cseq, "", "");
                log::write(log::Level::Warn, "RSP", "200 OK (SETUP without bplist body)");
            }
        } else if (req.method == "RECORD" || req.target == "/feedback" ||
                   req.target == "/audioMode" || req.target.starts_with("/setProperty")) {
            resp = build_response(proto, 200, "OK", cseq, "", "");
            log::write(log::Level::Info, "RSP", std::format("200 OK ({})", req.target));
        } else if (req.method == "OPTIONS") {
            std::string body;
            resp = std::format("{} 200 OK\r\nServer: AirTunes/220.68\r\n", proto);
            if (!cseq.empty()) resp += std::format("CSeq: {}\r\n", cseq);
            resp += "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER, POST, GET\r\n";
            resp += "Content-Length: 0\r\n\r\n";
            log::write(log::Level::Info, "RSP", "200 OK (OPTIONS)");
        } else if (req.method == "GET_PARAMETER") {
            const std::string body_str(reinterpret_cast<const char*>(req.body.data()), req.body.size());
            if (body_str.find("volume") != std::string::npos) {
                const float v = audio_volume_db.load();
                const std::string reply_body = std::format("volume: {:.6f}\r\n", v);
                resp = build_response(proto, 200, "OK", cseq, "text/parameters", reply_body);
                log::write(log::Level::Info, "RSP", std::format("200 OK (GET_PARAMETER volume: {:.6f})", v));
            } else {
                resp = build_response(proto, 200, "OK", cseq, "", "");
                log::write(log::Level::Info, "RSP", "200 OK (GET_PARAMETER)");
            }
        } else if (req.method == "SET_PARAMETER") {
            const std::string body_str(reinterpret_cast<const char*>(req.body.data()), req.body.size());
            const auto pos = body_str.find("volume:");
            if (pos != std::string::npos) {
                try {
                    const float new_vol = std::stof(trim(body_str.substr(pos + 7)));
                    audio_volume_db.store(new_vol);
                    log::write(log::Level::Info, "AUDIO", std::format("Volume updated: {:.2f} dB", new_vol));
                } catch (...) {}
            } else if (const auto ppos = body_str.find("progress:"); ppos != std::string::npos) {
                try {
                    const std::string pstr = trim(body_str.substr(ppos + 9));
                    const auto s1 = pstr.find('/');
                    const auto s2 = (s1 != std::string::npos) ? pstr.find('/', s1 + 1) : std::string::npos;
                    if (s1 != std::string::npos && s2 != std::string::npos) {
                        const uint64_t t_start = std::stoull(pstr.substr(0, s1));
                        const uint64_t t_curr  = std::stoull(pstr.substr(s1 + 1, s2 - s1 - 1));
                        const uint64_t t_end   = std::stoull(pstr.substr(s2 + 1));
                        if (t_end > t_start) {
                            const int dur_s = static_cast<int>((t_end - t_start) / 44100);
                            const int pos_s = (t_curr >= t_start) ? static_cast<int>((t_curr - t_start) / 44100) : 0;
                            win.set_now_playing("", "", pos_s, dur_s);
                        }
                    }
                } catch (...) {}
            } else if (req.body.size() > 8) {
                auto read_dmap_tag = [&](const char* tag) -> std::string {
                    for (size_t i = 0; i + 8 <= req.body.size(); ++i) {
                        if (std::memcmp(&req.body[i], tag, 4) == 0) {
                            const uint32_t len = (static_cast<uint32_t>(req.body[i + 4]) << 24) |
                                                 (static_cast<uint32_t>(req.body[i + 5]) << 16) |
                                                 (static_cast<uint32_t>(req.body[i + 6]) << 8) |
                                                 static_cast<uint32_t>(req.body[i + 7]);
                            if (len > 0 && i + 8 + len <= req.body.size()) {
                                return std::string(reinterpret_cast<const char*>(&req.body[i + 8]), len);
                            }
                        }
                    }
                    return {};
                };
                const std::string title = read_dmap_tag("minm");
                const std::string artist = read_dmap_tag("asar");
                if (!title.empty() || !artist.empty()) {
                    win.set_now_playing(title, artist, 0, 0);
                }
            }
            resp = build_response(proto, 200, "OK", cseq, "", "");
            log::write(log::Level::Info, "RSP", "200 OK (SET_PARAMETER)");
        } else if (req.method == "FLUSH" || req.method == "TEARDOWN") {
            resp = build_response(proto, 200, "OK", cseq, "", "");
            log::write(log::Level::Info, "RSP", std::format("200 OK ({})", req.method));
        } else {
            // Diagnostic Phase 1: log handshake endpoints (/pair-setup, /pair-verify, /fp-setup, SETUP, etc.)
            // and reply 501 so iOS does not hang waiting for a cryptographic reply we implement in Phase 2.
            resp = build_response(proto, 501, "Not Implemented", cseq, "", "");
            log::write(log::Level::Warn, "RSP",
                       std::format("501 Not Implemented ({} {}) — logged for Phase 2 handshake", req.method, req.target));
        }

        if (!send_all(sock, resp.data(), resp.size())) {
            break;
        }
        if (req.method == "TEARDOWN") {
            // Only close the whole RTSP connection if TEARDOWN has no "streams" array (full session teardown).
            bool full_teardown = true;
            if (!req.body.empty()) {
                plist_t td = nullptr;
                plist_from_memory(reinterpret_cast<const char*>(req.body.data()),
                                  static_cast<uint32_t>(req.body.size()), &td, nullptr);
                if (td && plist_get_node_type(td) == PLIST_DICT) {
                    if (plist_dict_get_item(td, "streams") != nullptr) {
                        full_teardown = false;
                        log::write(log::Level::Info, "RTSP", "Per-stream TEARDOWN handled; keeping RTSP session alive");
                    }
                }
                if (td) plist_free(td);
            }
            if (full_teardown) {
                break;
            }
        }
    }

    audio_stop.store(true);
    for (SOCKET s : stream_sockets) {
        closesocket(s);
    }
    for (auto& t : audio_threads) {
        if (t.joinable()) t.join();
    }
    closesocket(sock);
    g_session_manager.remove_session(session->id);
    log::write(log::Level::Net, "CONN", std::format("Client disconnected {}:{} (session #{})", peer_ip, peer_port, session->id));
}

} // namespace airp::net
