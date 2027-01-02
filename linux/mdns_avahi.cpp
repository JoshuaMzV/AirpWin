#include "mdns_avahi.hpp"

#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/error.h>
#include <avahi-common/strlst.h>
#include <avahi-common/thread-watch.h>

#include <cstdio>

namespace airp::linux_port {

struct MdnsAvahi::Impl {
    AvahiThreadedPoll* poll = nullptr;
    AvahiClient* client = nullptr;
    AvahiEntryGroup* group = nullptr;
    std::string name;
    uint16_t port = 7000;
    std::string mac_hex;
};

static void entry_group_cb(AvahiEntryGroup*, AvahiEntryGroupState state, void*) {
    if (state == AVAHI_ENTRY_GROUP_FAILURE) {
        std::fprintf(stderr, "[mDNS] Entry group failure\n");
    }
}

static void create_services(MdnsAvahi::Impl* d) {
    if (!d->group) {
        d->group = avahi_entry_group_new(d->client, entry_group_cb, d);
    }
    if (!d->group || !avahi_entry_group_is_empty(d->group)) return;

    AvahiStringList* txt_airplay = avahi_string_list_new(
        "deviceid=D8:BB:C1:67:34:A1",
        "features=0x5A7FFEE0,0x1E",
        "flags=0x4",
        "model=AppleTV3,2",
        "pi=d8bbc167-5a1b-4c2d-9e3f-d8bbc16734a1",
        "srcvers=220.68",
        "vv=2",
        nullptr);

    avahi_entry_group_add_service_strlst(
        d->group, AVAHI_IF_UNSPEC, AVAHI_PROTO_INET, static_cast<AvahiPublishFlags>(0),
        d->name.c_str(), "_airplay._tcp", nullptr, nullptr, d->port, txt_airplay);
    avahi_string_list_free(txt_airplay);

    const std::string raop_name = d->mac_hex + "@" + d->name;
    AvahiStringList* txt_raop = avahi_string_list_new(
        "cn=0,1,2,3",
        "et=0,3,5",
        "md=0,1,2",
        "sr=44100",
        "ss=16",
        "ch=2",
        "tp=UDP",
        "vn=65537",
        "vs=220.68",
        "am=AppleTV3,2",
        "sf=0x4",
        nullptr);

    avahi_entry_group_add_service_strlst(
        d->group, AVAHI_IF_UNSPEC, AVAHI_PROTO_INET, static_cast<AvahiPublishFlags>(0),
        raop_name.c_str(), "_raop._tcp", nullptr, nullptr, d->port, txt_raop);
    avahi_string_list_free(txt_raop);

    avahi_entry_group_commit(d->group);
    std::printf("[mDNS] Published %s._airplay._tcp & %s._raop._tcp on port %u\n",
                d->name.c_str(), raop_name.c_str(), d->port);
}

static void client_cb(AvahiClient* c, AvahiClientState state, void* userdata) {
    auto* d = static_cast<MdnsAvahi::Impl*>(userdata);
    d->client = c;
    if (state == AVAHI_CLIENT_S_RUNNING) {
        create_services(d);
    }
}

MdnsAvahi::~MdnsAvahi() {
    stop();
}

bool MdnsAvahi::publish(const std::string& name, uint16_t port, const std::string& mac_hex) {
    stop();
    impl_ = new Impl();
    impl_->name = name;
    impl_->port = port;
    impl_->mac_hex = mac_hex;

    impl_->poll = avahi_threaded_poll_new();
    if (!impl_->poll) return false;

    int err = 0;
    impl_->client = avahi_client_new(
        avahi_threaded_poll_get(impl_->poll),
        static_cast<AvahiClientFlags>(0),
        client_cb,
        impl_,
        &err);
    if (!impl_->client) {
        std::fprintf(stderr, "[mDNS] avahi_client_new failed: %s\n", avahi_strerror(err));
        return false;
    }

    avahi_threaded_poll_start(impl_->poll);
    return true;
}

void MdnsAvahi::stop() {
    if (!impl_) return;
    if (impl_->poll) avahi_threaded_poll_stop(impl_->poll);
    if (impl_->group) avahi_entry_group_free(impl_->group);
    if (impl_->client) avahi_client_free(impl_->client);
    if (impl_->poll) avahi_threaded_poll_free(impl_->poll);
    delete impl_;
    impl_ = nullptr;
}

} // namespace airp::linux_port
