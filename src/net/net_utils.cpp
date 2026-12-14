#include "net/net_utils.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>

#include <format>
#include <vector>

namespace airp::net {

namespace {

std::string bytes_to_hex(const uint8_t* data, size_t len) {
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out += std::format("{:02x}", data[i]);
    }
    return out;
}

std::array<uint8_t, 32> random_bytes_32() {
    std::array<uint8_t, 32> buf{};
    BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return buf;
}

std::string make_uuid_from_mac(const std::array<uint8_t, 6>& mac) {
    // Deterministic RFC4122-shaped ID derived from adapter MAC for Phase 1.
    return std::format(
        "{:02x}{:02x}{:02x}{:02x}-5a1b-4c2d-9e3f-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        mac[0], mac[1], mac[2], mac[3],
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
    );
}

} // namespace

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) {
        return {};
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

DeviceIdentity detect_device_identity(const std::string& display_name) {
    DeviceIdentity id;
    id.display_name = display_name;

    // Hostname
    wchar_t comp[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD comp_len = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(comp, &comp_len)) {
        id.host_name = wide_to_utf8(std::wstring(comp, comp_len));
    } else {
        id.host_name = "AirpWin-PC";
    }

    // Default fallback MAC (locally administered) in case no LAN adapter is up.
    id.mac = {0x02, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5};
    id.ipv4 = "0.0.0.0";

    ULONG buf_size = 16384;
    std::vector<uint8_t> buffer(buf_size);
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_GATEWAYS, nullptr,
                                     reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buf_size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(buf_size);
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_GATEWAYS, nullptr,
                                   reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buf_size);
    }

    if (ret == NO_ERROR) {
        PIP_ADAPTER_ADDRESSES best = nullptr;
        for (auto* a = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()); a != nullptr; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (a->PhysicalAddressLength != 6) continue;
            if (!a->FirstUnicastAddress) continue;

            // Prefer adapters that have a default gateway (real LAN/Wi-Fi).
            if (a->FirstGatewayAddress != nullptr) {
                best = a;
                break;
            }
            if (best == nullptr) {
                best = a;
            }
        }

        if (best != nullptr) {
            for (size_t i = 0; i < 6; ++i) {
                id.mac[i] = best->PhysicalAddress[i];
            }
            char ip_buf[INET_ADDRSTRLEN]{};
            auto* sa = reinterpret_cast<sockaddr_in*>(best->FirstUnicastAddress->Address.lpSockaddr);
            if (sa && inet_ntop(AF_INET, &sa->sin_addr, ip_buf, sizeof(ip_buf))) {
                id.ipv4 = ip_buf;
            }
        }
    }

    id.mac_colon = std::format("{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
                               id.mac[0], id.mac[1], id.mac[2], id.mac[3], id.mac[4], id.mac[5]);
    id.mac_compact = std::format("{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
                                 id.mac[0], id.mac[1], id.mac[2], id.mac[3], id.mac[4], id.mac[5]);
    id.pi_uuid = make_uuid_from_mac(id.mac);

    const auto pk = random_bytes_32();
    id.pk_hex = bytes_to_hex(pk.data(), pk.size());

    return id;
}

} // namespace airp::net
