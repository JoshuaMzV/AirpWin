#pragma once

#include "net/net_utils.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace airp::net {

class MdnsPublisher {
public:
    MdnsPublisher();
    ~MdnsPublisher();

    MdnsPublisher(const MdnsPublisher&) = delete;
    MdnsPublisher& operator=(const MdnsPublisher&) = delete;

    bool register_service(
        const std::string& instance_name,
        const std::string& service_type,
        const std::string& host_name_local,
        uint16_t port,
        const std::vector<std::pair<std::string, std::string>>& txt_records
    );

    void unregister_all();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace airp::net
