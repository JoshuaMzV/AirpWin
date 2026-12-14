#pragma once

#include "net/net_utils.hpp"
#include "protocol/pairing.hpp"
#include "video/d3d11_window.hpp"

#include <atomic>
#include <cstdint>

namespace airp::net {

class RtspServer {
public:
    RtspServer(
        DeviceIdentity identity,
        const protocol::PairingContext& pairing,
        video::D3D11Window& window,
        uint16_t port
    );
    ~RtspServer();

    RtspServer(const RtspServer&) = delete;
    RtspServer& operator=(const RtspServer&) = delete;

    // Binds and starts listening. Returns false if bind/listen fails (last_error set).
    bool listen_socket_open();
    // Blocks in accept loop until stop() is called. Calls listen_socket_open() if not yet open.
    bool run();
    void stop();
    int last_error() const { return last_error_; }
    uint16_t port() const { return port_; }
    void set_port(uint16_t port) { port_ = port; }

private:
    void handle_client(uintptr_t socket_handle, const std::string& peer_ip, uint16_t peer_port);

    DeviceIdentity identity_;
    const protocol::PairingContext& pairing_;
    video::D3D11Window& window_;
    uint16_t port_;
    int last_error_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<uintptr_t> listen_socket_{static_cast<uintptr_t>(~0ULL)};
};

} // namespace airp::net
