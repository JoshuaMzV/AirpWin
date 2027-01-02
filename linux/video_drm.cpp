#include "video_drm.hpp"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

namespace airp::linux_port {

namespace {

bool create_dumb_fb(int fd, uint32_t w, uint32_t h, DrmOutput::Buffer& out) {
    drm_mode_create_dumb creq{};
    creq.width = w;
    creq.height = h;
    creq.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return false;

    out.handle = creq.handle;
    out.pitch = creq.pitch;
    out.size = creq.size;

    if (drmModeAddFB(fd, w, h, 24, 32, out.pitch, out.handle, &out.fb_id) != 0) {
        drm_mode_destroy_dumb dreq{};
        dreq.handle = out.handle;
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        out.handle = 0;
        return false;
    }

    drm_mode_map_dumb mreq{};
    mreq.handle = out.handle;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) != 0) return false;

    void* ptr = mmap(nullptr, out.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (ptr == MAP_FAILED) return false;
    out.map = static_cast<uint8_t*>(ptr);
    std::memset(out.map, 0, out.size);
    return true;
}

void destroy_dumb_fb(int fd, DrmOutput::Buffer& b) {
    if (b.map && b.size) munmap(b.map, b.size);
    if (b.fb_id) drmModeRmFB(fd, b.fb_id);
    if (b.handle) {
        drm_mode_destroy_dumb dreq{};
        dreq.handle = b.handle;
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    b = {};
}

} // namespace

DrmOutput::~DrmOutput() {
    close();
}

bool DrmOutput::open() {
    close();
    const char* cards[] = {"/dev/dri/card0", "/dev/dri/card1", "/dev/dri/card2"};
    for (const char* path : cards) {
        int fd = ::open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        drmModeRes* res = drmModeGetResources(fd);
        if (!res) {
            ::close(fd);
            continue;
        }

        drmModeConnector* conn = nullptr;
        drmModeModeInfo mode{};
        for (int i = 0; i < res->count_connectors; ++i) {
            drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
            if (!c) continue;
            if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
                conn = c;
                mode = c->modes[0];
                for (int m = 0; m < c->count_modes; ++m) {
                    if (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                        mode = c->modes[m];
                        break;
                    }
                }
                break;
            }
            drmModeFreeConnector(c);
        }

        if (!conn) {
            drmModeFreeResources(res);
            ::close(fd);
            continue;
        }

        uint32_t crtc = 0;
        if (conn->encoder_id) {
            drmModeEncoder* enc = drmModeGetEncoder(fd, conn->encoder_id);
            if (enc) {
                crtc = enc->crtc_id;
                drmModeFreeEncoder(enc);
            }
        }
        if (!crtc && res->count_crtcs > 0) {
            crtc = res->crtcs[0];
        }

        if (!crtc) {
            drmModeFreeConnector(conn);
            drmModeFreeResources(res);
            ::close(fd);
            continue;
        }

        fd_ = fd;
        conn_id_ = conn->connector_id;
        crtc_id_ = crtc;
        width_ = mode.hdisplay;
        height_ = mode.vdisplay;

        if (!create_dumb_fb(fd_, width_, height_, bufs_[0]) ||
            !create_dumb_fb(fd_, width_, height_, bufs_[1])) {
            drmModeFreeConnector(conn);
            drmModeFreeResources(res);
            close();
            return false;
        }

        drmModeSetCrtc(fd_, crtc_id_, bufs_[0].fb_id, 0, 0, &conn_id_, 1, &mode);
        front_ = 0;
        std::printf("[DRM] Opened %s (%ux%u @ %uHz)\n", path, width_, height_, mode.vrefresh);

        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return true;
    }

    std::fprintf(stderr, "[DRM] No connected HDMI/display found in /dev/dri/card*\n");
    return false;
}

void DrmOutput::close() {
    if (fd_ >= 0) {
        destroy_dumb_fb(fd_, bufs_[0]);
        destroy_dumb_fb(fd_, bufs_[1]);
        ::close(fd_);
        fd_ = -1;
    }
    conn_id_ = 0;
    crtc_id_ = 0;
    width_ = 0;
    height_ = 0;
}

static void page_flip_handler(int /*fd*/, unsigned int /*frame*/,
                              unsigned int /*sec*/, unsigned int /*usec*/,
                              void* data) {
    *static_cast<bool*>(data) = false;
}

void DrmOutput::wait_flip() {
    if (fd_ < 0 || !flip_pending_) return;
    drmEventContext ev{};
    ev.version = 2;
    ev.page_flip_handler = page_flip_handler;
    pollfd pfd{fd_, POLLIN, 0};
    while (flip_pending_) {
        if (poll(&pfd, 1, 50) <= 0) {
            flip_pending_ = false;
            break;
        }
        drmHandleEvent(fd_, &ev);
    }
}

uint8_t* DrmOutput::map_back_buffer(uint32_t& out_stride) {
    wait_flip();
    int back = 1 - front_;
    out_stride = bufs_[back].pitch;
    return bufs_[back].map;
}

void DrmOutput::clear_both() {
    wait_flip();
    for (int i = 0; i < 2; ++i) {
        if (bufs_[i].map && bufs_[i].size) {
            std::memset(bufs_[i].map, 0, bufs_[i].size);
        }
    }
}

bool DrmOutput::present() {
    if (fd_ < 0) return false;
    wait_flip();
    int back = 1 - front_;
    flip_pending_ = true;
    if (drmModePageFlip(fd_, crtc_id_, bufs_[back].fb_id, DRM_MODE_PAGE_FLIP_EVENT, &flip_pending_) != 0) {
        flip_pending_ = false;
        return false;
    }
    front_ = back;
    return true;
}

} // namespace airp::linux_port
