#pragma once

#include <cstdint>

namespace airp::linux_port {

class DrmOutput {
public:
    DrmOutput() = default;
    ~DrmOutput();

    DrmOutput(const DrmOutput&) = delete;
    DrmOutput& operator=(const DrmOutput&) = delete;

    bool open();
    void close();

    uint32_t screen_width() const { return width_; }
    uint32_t screen_height() const { return height_; }
    uint8_t* map_back_buffer(uint32_t& out_stride);
    void clear_both();
    bool present();

    struct Buffer {
        uint32_t fb_id = 0;
        uint32_t handle = 0;
        uint32_t pitch = 0;
        uint64_t size = 0;
        uint8_t* map = nullptr;
    };

private:
    int fd_ = -1;
    uint32_t conn_id_ = 0;
    uint32_t crtc_id_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    Buffer bufs_[2]{};
    int front_ = 0;
    bool flip_pending_ = false;
    void wait_flip();
};

} // namespace airp::linux_port
