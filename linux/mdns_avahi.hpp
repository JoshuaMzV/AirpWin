#pragma once
#include <cstdint>
#include <string>

namespace airp::linux_port {

class MdnsAvahi {
public:
    MdnsAvahi() = default;
    ~MdnsAvahi();

    bool publish(const std::string& name, uint16_t port, const std::string& mac_hex);
    void stop();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace airp::linux_port
