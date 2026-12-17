#pragma once

#include <cstdint>
#include <string>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace airp::video {

// Abstract frame sink interface decoupling MirrorDecoder from D3D11Window
// so sessions can target either standalone windows or a future MultiviewRenderer.
class IVideoFrameSink {
public:
    virtual ~IVideoFrameSink() = default;

    virtual ID3D11Device* d3d_device() const = 0;

    virtual void submit_nv12_d3d11_texture(
        ID3D11Texture2D* src_tex,
        uint32_t src_subresource,
        int width,
        int height
    ) = 0;

    virtual void submit_bgra_frame(const uint8_t* data, int stride, int width, int height) = 0;

    virtual void set_title(const std::string& /*title*/) {}
    virtual uint64_t rendered_frames() const { return 0; }
    virtual uint64_t overwritten_frames() const { return 0; }
};

} // namespace airp::video
