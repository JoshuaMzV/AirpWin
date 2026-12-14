#include "net/mdns_publisher.hpp"

#include "core/logger.hpp"

#include <Windows.h>
#include <windns.h>

#include <format>
#include <vector>

namespace airp::net {

namespace {

struct RegisteredEntry {
    std::wstring service_name;
    std::wstring host_name;
    std::vector<std::wstring> txt_keys;
    std::vector<std::wstring> txt_vals;
    std::vector<PWSTR> key_ptrs;
    std::vector<PWSTR> val_ptrs;
    DNS_SERVICE_INSTANCE instance{};
    DNS_SERVICE_CANCEL cancel{};
    HANDLE done_event = nullptr;
    DNS_STATUS status = ERROR_SUCCESS;
    bool registered = false;
};

void WINAPI on_register_complete(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
    auto* entry = static_cast<RegisteredEntry*>(context);
    if (instance) {
        DnsServiceFreeInstance(instance);
    }
    if (entry) {
        entry->status = static_cast<DNS_STATUS>(status);
        if (entry->done_event) {
            SetEvent(entry->done_event);
        }
    }
}

} // namespace

struct MdnsPublisher::Impl {
    std::vector<std::unique_ptr<RegisteredEntry>> entries;
};

MdnsPublisher::MdnsPublisher() : impl_(std::make_unique<Impl>()) {}

MdnsPublisher::~MdnsPublisher() {
    unregister_all();
}

bool MdnsPublisher::register_service(
    const std::string& instance_name,
    const std::string& service_type,
    const std::string& host_name_local,
    uint16_t port,
    const std::vector<std::pair<std::string, std::string>>& txt_records
) {
    auto entry = std::make_unique<RegisteredEntry>();
    entry->service_name = utf8_to_wide(instance_name + "." + service_type + ".local");
    entry->host_name = utf8_to_wide(host_name_local);
    entry->done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    const size_t n = txt_records.size();
    entry->txt_keys.reserve(n);
    entry->txt_vals.reserve(n);
    entry->key_ptrs.reserve(n);
    entry->val_ptrs.reserve(n);

    for (const auto& [k, v] : txt_records) {
        entry->txt_keys.push_back(utf8_to_wide(k));
        entry->txt_vals.push_back(utf8_to_wide(v));
    }
    for (size_t i = 0; i < n; ++i) {
        entry->key_ptrs.push_back(entry->txt_keys[i].data());
        entry->val_ptrs.push_back(entry->txt_vals[i].data());
    }

    entry->instance.pszInstanceName = entry->service_name.data();
    entry->instance.pszHostName = entry->host_name.data();
    entry->instance.ip4Address = nullptr;
    entry->instance.ip6Address = nullptr;
    entry->instance.wPort = port;
    entry->instance.wPriority = 0;
    entry->instance.wWeight = 0;
    entry->instance.dwPropertyCount = static_cast<DWORD>(n);
    entry->instance.keys = n ? entry->key_ptrs.data() : nullptr;
    entry->instance.values = n ? entry->val_ptrs.data() : nullptr;
    entry->instance.dwInterfaceIndex = 0;

    DNS_SERVICE_REGISTER_REQUEST req{};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.InterfaceIndex = 0;
    req.pServiceInstance = &entry->instance;
    req.pRegisterCompletionCallback = on_register_complete;
    req.pQueryContext = entry.get();
    req.hCredentials = nullptr;
    req.unicastEnabled = FALSE;

    const DWORD err = DnsServiceRegister(&req, &entry->cancel);
    if (err != DNS_REQUEST_PENDING && err != ERROR_SUCCESS) {
        log::write(log::Level::Error, "mDNS",
                   std::format("DnsServiceRegister failed for {}.{} (err={})", instance_name, service_type, err));
        if (entry->done_event) CloseHandle(entry->done_event);
        return false;
    }

    if (err == DNS_REQUEST_PENDING && entry->done_event) {
        const DWORD wait = WaitForSingleObject(entry->done_event, 5000);
        if (wait == WAIT_OBJECT_0 && entry->status != ERROR_SUCCESS) {
            log::write(log::Level::Error, "mDNS",
                       std::format("mDNS registration callback failed for {}.{} (status={})",
                                   instance_name, service_type, entry->status));
            CloseHandle(entry->done_event);
            return false;
        }
        if (wait == WAIT_TIMEOUT) {
            log::write(log::Level::Warn, "mDNS",
                       std::format("mDNS registration pending/timeout for {}.{} (continuing)",
                                   instance_name, service_type));
        }
    }

    entry->registered = true;
    log::write(log::Level::Info, "mDNS",
               std::format("Published {}.{} on port {} (host={})", instance_name, service_type, port, host_name_local));
    impl_->entries.push_back(std::move(entry));
    return true;
}

void MdnsPublisher::unregister_all() {
    for (auto& entry : impl_->entries) {
        if (!entry) continue;
        if (entry->registered) {
            DNS_SERVICE_REGISTER_REQUEST req{};
            req.Version = DNS_QUERY_REQUEST_VERSION1;
            req.InterfaceIndex = 0;
            req.pServiceInstance = &entry->instance;
            req.pRegisterCompletionCallback = on_register_complete;
            req.pQueryContext = entry.get();
            if (entry->done_event) ResetEvent(entry->done_event);
            const DWORD err = DnsServiceDeRegister(&req, nullptr);
            if (err == DNS_REQUEST_PENDING && entry->done_event) {
                WaitForSingleObject(entry->done_event, 2000);
            }
            entry->registered = false;
        }
        if (entry->done_event) {
            CloseHandle(entry->done_event);
            entry->done_event = nullptr;
        }
    }
    impl_->entries.clear();
}

} // namespace airp::net
