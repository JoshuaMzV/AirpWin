#pragma once

#include "video/video_frame_sink.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace airp::video {
class D3D11Window;
}

namespace airp::core {

struct MediaSessionState {
    std::string title;
    std::string artist;
    std::string album;
    int pos_sec = 0;
    int dur_sec = 0;
    bool playing = false;
};

struct AirPlaySession {
    uint64_t id = 0;
    std::string peer_ip;
    std::string device_id;
    std::string device_name;
    std::atomic<bool> active{true};
    std::atomic<bool> has_video{false};
    std::atomic<bool> has_audio{false};
    std::atomic<bool> muted{false};
    std::atomic<float> volume_db{-15.0f};
    MediaSessionState media;

    bool uses_primary_window = false;
    std::unique_ptr<video::D3D11Window> owned_window;
    video::D3D11Window* target_window = nullptr;
    std::unique_ptr<video::IVideoFrameSink> video_sink;
};

class SessionManager {
public:
    SessionManager() = default;
    ~SessionManager() = default;

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    std::shared_ptr<AirPlaySession> create_session(
        const std::string& peer_ip,
        video::D3D11Window& primary_window
    );
    void update_session_identity(
        uint64_t session_id,
        const std::string& device_id,
        const std::string& device_name
    );
    void remove_session(uint64_t session_id);
    size_t active_count() const;
    std::vector<std::shared_ptr<AirPlaySession>> list_sessions() const;

    uint64_t active_smtc_session_id() const { return active_smtc_id_.load(); }
    void set_active_smtc_session_id(uint64_t id) { active_smtc_id_.store(id); }

private:
    mutable std::mutex mu_;
    uint64_t next_id_ = 1;
    std::atomic<uint64_t> active_smtc_id_{0};
    std::vector<std::shared_ptr<AirPlaySession>> sessions_;
};

} // namespace airp::core
