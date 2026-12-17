#pragma once

#include "video/video_frame_sink.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace airp::video {

// Lightweight Win32 + Direct3D 11 (DXGI Flip Model) video presentation window.
// Supports true zero-copy GPU NV12 frames from FFmpeg D3D11VA via shared ID3D11Device,
// plus a BGRA CPU fallback for software-decoded frames.
class D3D11Window : public IVideoFrameSink {
public:
    D3D11Window();
    ~D3D11Window();

    D3D11Window(const D3D11Window&) = delete;
    D3D11Window& operator=(const D3D11Window&) = delete;

    // Starts the window on its own dedicated UI/render thread.
    bool start(const std::string& title = "AirpWin");
    void stop();

    // Shared multithreaded D3D11 device for zero-copy FFmpeg D3D11VA decoding.
    ID3D11Device* d3d_device() const override;

    // Zero-copy GPU path: copies one NV12 slice directly on the GPU (no CPU readback).
    void submit_nv12_d3d11_texture(
        ID3D11Texture2D* src_tex,
        uint32_t src_subresource,
        int width,
        int height
    ) override;

    // Fallback CPU path: uploads a BGRA frame (DXGI_FORMAT_B8G8R8A8_UNORM).
    void submit_bgra_frame(const uint8_t* data, int stride, int width, int height) override;

    bool is_open() const { return running_.load(); }
    // Multi-session Multiview slots (Phase 3)
    void register_slot(uint64_t session_id, const std::string& device_name);
    void unregister_slot(uint64_t session_id);
    void submit_slot_nv12(uint64_t session_id, ID3D11Texture2D* src_tex, uint32_t src_subresource, int width, int height);

    void set_title(const std::string& title) override;

    // UI / Tray / HUD integration
    void set_device_info(const std::string& airplay_name, const std::string& lan_ip);
    void set_connected_device(const std::string& device_name);
    void set_now_playing(const std::string& title, const std::string& artist, int pos_sec, int dur_sec);
    void set_mute_callback(std::function<void(bool)> cb);
    void set_console_visible(bool visible);
    void toggle_always_on_top();
    void toggle_mute();

    uint64_t rendered_frames() const override { return rendered_frames_.load(); }
    uint64_t overwritten_frames() const override { return overwritten_frames_.load(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> rendered_frames_{0};
    std::atomic<uint64_t> overwritten_frames_{0};
};

} // namespace airp::video
