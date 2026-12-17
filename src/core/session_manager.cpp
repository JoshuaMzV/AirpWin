#include "core/session_manager.hpp"

#include "video/d3d11_window.hpp"

#include <algorithm>
#include <format>

namespace airp::core {

namespace {
class SessionVideoSink final : public airp::video::IVideoFrameSink {
public:
    SessionVideoSink(uint64_t session_id, airp::video::D3D11Window& win)
        : session_id_(session_id), win_(win) {}

    ID3D11Device* d3d_device() const override { return win_.d3d_device(); }

    void submit_nv12_d3d11_texture(
        ID3D11Texture2D* src_tex,
        uint32_t src_subresource,
        int width,
        int height
    ) override {
        win_.submit_slot_nv12(session_id_, src_tex, src_subresource, width, height);
    }

    void submit_bgra_frame(const uint8_t* data, int stride, int width, int height) override {
        win_.submit_bgra_frame(data, stride, width, height);
    }

    void set_title(const std::string& title) override { win_.set_title(title); }
    uint64_t rendered_frames() const override { return win_.rendered_frames(); }
    uint64_t overwritten_frames() const override { return win_.overwritten_frames(); }

private:
    uint64_t session_id_;
    airp::video::D3D11Window& win_;
};
} // namespace

std::shared_ptr<AirPlaySession> SessionManager::create_session(
    const std::string& peer_ip,
    video::D3D11Window& primary_window
) {
    auto session = std::make_shared<AirPlaySession>();
    {
        std::lock_guard<std::mutex> lock(mu_);
        session->id = next_id_++;
        session->peer_ip = peer_ip;
        session->device_name = peer_ip;
        session->uses_primary_window = true;
        session->target_window = &primary_window;
        sessions_.push_back(session);
    }
    primary_window.register_slot(session->id, peer_ip);
    session->video_sink = std::make_unique<SessionVideoSink>(session->id, primary_window);
    return session;
}

void SessionManager::update_session_identity(
    uint64_t session_id,
    const std::string& device_id,
    const std::string& device_name
) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& s : sessions_) {
        if (s->id == session_id) {
            if (!device_id.empty()) s->device_id = device_id;
            if (!device_name.empty()) s->device_name = device_name;
            break;
        }
    }
}

void SessionManager::remove_session(uint64_t session_id) {
    std::shared_ptr<AirPlaySession> removed;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = std::find_if(sessions_.begin(), sessions_.end(),
                               [session_id](const auto& s) { return s->id == session_id; });
        if (it != sessions_.end()) {
            removed = *it;
            sessions_.erase(it);
        }
    }
    if (removed) {
        removed->active.store(false);
        if (removed->target_window) {
            removed->target_window->unregister_slot(removed->id);
            if (active_count() == 0) {
                removed->target_window->set_connected_device("");
            }
        }
    }
}

size_t SessionManager::active_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return sessions_.size();
}

std::vector<std::shared_ptr<AirPlaySession>> SessionManager::list_sessions() const {
    std::lock_guard<std::mutex> lock(mu_);
    return sessions_;
}

} // namespace airp::core
