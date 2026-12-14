#include "protocol/airplay_capabilities.hpp"

#include <plist/plist.h>

#include <format>

namespace airp::protocol {

namespace {
std::string features_string() {
    return std::format("0x{:X},0x{:X}", kAirPlayFeatures, kAirPlayFeaturesHigh);
}
} // namespace

std::vector<std::pair<std::string, std::string>> build_airplay_txt(const net::DeviceIdentity& id) {
    return {
        {"deviceid", id.mac_colon},
        {"features", features_string()},
        {"flags", "0x4"},
        {"model", "AppleTV3,2"},
        {"pi", id.pi_uuid},
        {"pk", id.pk_hex},
        {"srcvers", "220.68"},
        {"vv", "2"},
    };
}

std::vector<std::pair<std::string, std::string>> build_raop_txt(const net::DeviceIdentity& id) {
    return {
        {"ch", "2"},
        {"cn", "0,1,2,3"},
        {"da", "true"},
        {"et", "0,3,5"},
        {"vv", "2"},
        {"ft", features_string()},
        {"am", "AppleTV3,2"},
        {"md", "0,1,2"},
        {"rhd", "5.6.0.0"},
        {"pw", "false"},
        {"sr", "44100"},
        {"ss", "16"},
        {"sv", "false"},
        {"tp", "UDP"},
        {"txtvers", "1"},
        {"sf", "0x4"},
        {"vs", "220.68"},
        {"vn", "65537"},
        {"pk", id.pk_hex},
    };
}

std::string build_server_info_plist(const net::DeviceIdentity& id, uint16_t port) {
    (void)port;
    const uint64_t combined = (kAirPlayFeaturesHigh << 32) | kAirPlayFeatures;
    return std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>deviceid</key><string>{}</string>\n"
        "  <key>features</key><integer>{}</integer>\n"
        "  <key>model</key><string>AppleTV3,2</string>\n"
        "  <key>protovers</key><string>1.0</string>\n"
        "  <key>srcvers</key><string>220.68</string>\n"
        "  <key>vv</key><integer>2</integer>\n"
        "</dict>\n"
        "</plist>\n",
        id.mac_colon,
        combined
    );
}

std::vector<uint8_t> build_info_binary_plist(
    const net::DeviceIdentity& id,
    const std::array<uint8_t, 32>& ed25519_pub
) {
    plist_t root = plist_new_dict();
    const uint64_t combined = (kAirPlayFeaturesHigh << 32) | kAirPlayFeatures;

    plist_dict_set_item(root, "deviceID", plist_new_string(id.mac_colon.c_str()));
    plist_dict_set_item(root, "macAddress", plist_new_string(id.mac_colon.c_str()));
    plist_dict_set_item(root, "model", plist_new_string("AppleTV3,2"));
    plist_dict_set_item(root, "name", plist_new_string(id.display_name.c_str()));
    plist_dict_set_item(root, "pi", plist_new_string(id.pi_uuid.c_str()));
    plist_dict_set_item(root, "pk", plist_new_data(reinterpret_cast<const char*>(ed25519_pub.data()), ed25519_pub.size()));
    plist_dict_set_item(root, "sourceVersion", plist_new_string("220.68"));
    plist_dict_set_item(root, "statusFlags", plist_new_uint(4));
    plist_dict_set_item(root, "features", plist_new_uint(combined));
    plist_dict_set_item(root, "vv", plist_new_uint(2));
    plist_dict_set_item(root, "keepAliveLowPower", plist_new_bool(1));
    plist_dict_set_item(root, "keepAliveSendStatsAsBody", plist_new_bool(1));

    // Display descriptor
    plist_t displays = plist_new_array();
    plist_t disp = plist_new_dict();
    plist_dict_set_item(disp, "uuid", plist_new_string("e5f7a68d-7b0f-4305-984b-974f677a150b"));
    plist_dict_set_item(disp, "width", plist_new_uint(1920));
    plist_dict_set_item(disp, "height", plist_new_uint(1080));
    plist_dict_set_item(disp, "widthPixels", plist_new_uint(1920));
    plist_dict_set_item(disp, "heightPixels", plist_new_uint(1080));
    plist_dict_set_item(disp, "widthPhysical", plist_new_uint(0));
    plist_dict_set_item(disp, "heightPhysical", plist_new_uint(0));
    plist_dict_set_item(disp, "refreshRate", plist_new_real(60.0));
    plist_dict_set_item(disp, "maxFPS", plist_new_uint(60));
    plist_dict_set_item(disp, "features", plist_new_uint(14));
    plist_dict_set_item(disp, "overscanned", plist_new_bool(0));
    plist_dict_set_item(disp, "rotation", plist_new_bool(0));
    plist_array_append_item(displays, disp);
    plist_dict_set_item(root, "displays", displays);

    // Audio formats & latencies (AAC-ELD + ALAC)
    plist_t audio_formats = plist_new_array();
    plist_t fmt0 = plist_new_dict();
    plist_dict_set_item(fmt0, "type", plist_new_uint(100));
    plist_dict_set_item(fmt0, "audioInputFormats", plist_new_uint(0x03FFFFFC));
    plist_dict_set_item(fmt0, "audioOutputFormats", plist_new_uint(0x03FFFFFC));
    plist_array_append_item(audio_formats, fmt0);
    plist_t fmt1 = plist_new_dict();
    plist_dict_set_item(fmt1, "type", plist_new_uint(101));
    plist_dict_set_item(fmt1, "audioInputFormats", plist_new_uint(0x03FFFFFC));
    plist_dict_set_item(fmt1, "audioOutputFormats", plist_new_uint(0x03FFFFFC));
    plist_array_append_item(audio_formats, fmt1);
    plist_dict_set_item(root, "audioFormats", audio_formats);

    plist_t audio_latencies = plist_new_array();
    plist_t lat = plist_new_dict();
    plist_dict_set_item(lat, "type", plist_new_uint(100));
    plist_dict_set_item(lat, "audioType", plist_new_string("default"));
    plist_dict_set_item(lat, "inputLatencyMicros", plist_new_uint(0));
    plist_dict_set_item(lat, "outputLatencyMicros", plist_new_uint(0));
    plist_array_append_item(audio_latencies, lat);
    plist_dict_set_item(root, "audioLatencies", audio_latencies);

    char* bin_data = nullptr;
    uint32_t bin_len = 0;
    plist_to_bin(root, &bin_data, &bin_len);
    plist_free(root);

    std::vector<uint8_t> out;
    if (bin_data && bin_len > 0) {
        out.assign(reinterpret_cast<uint8_t*>(bin_data), reinterpret_cast<uint8_t*>(bin_data) + bin_len);
        plist_mem_free(bin_data);
    }
    return out;
}

} // namespace airp::protocol
