#include "core/logger.hpp"
#include "net/mdns_publisher.hpp"
#include "net/net_utils.hpp"
#include "net/rtsp_server.hpp"
#include "protocol/airplay_capabilities.hpp"
#include "protocol/pairing.hpp"
#include "video/d3d11_window.hpp"

#include <WinSock2.h>
#include <Windows.h>
#include <shobjidl.h>

#include <cstdlib>
#include <cstdio>
#include <format>
#include <string>

namespace {
airp::net::RtspServer* g_server = nullptr;
airp::net::MdnsPublisher* g_mdns = nullptr;

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        airp::log::write(airp::log::Level::Info, "SYS", "Shutting down AirpWin...");
        if (g_mdns) g_mdns->unregister_all();
        if (g_server) g_server->stop();
        return TRUE;
    }
    return FALSE;
}
} // namespace

int main(int argc, char* argv[]);

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return main(__argc, __argv);
}

static LONG WINAPI crash_handler(EXCEPTION_POINTERS* ep) {
    char mod_path[MAX_PATH] = "unknown";
    HMODULE hmod = nullptr;
    uintptr_t addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    uintptr_t base = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &hmod) && hmod) {
        GetModuleFileNameA(hmod, mod_path, MAX_PATH);
        base = reinterpret_cast<uintptr_t>(hmod);
    }
    char msg[512]{};
    snprintf(msg, sizeof(msg),
             "Crash: 0x%08lX\nModule: %s\nOffset: 0x%llX",
             ep->ExceptionRecord->ExceptionCode,
             mod_path,
             static_cast<unsigned long long>(addr - base));
    MessageBoxA(nullptr, msg, "AirpWin Crash Report", MB_OK | MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char* argv[]) {
    SetUnhandledExceptionFilter(crash_handler);
    SetCurrentProcessExplicitAppUserModelID(L"AirpWin.AirPlay2.Receiver");
    {
        HKEY hkey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Classes\\AppUserModelId\\AirpWin.AirPlay2.Receiver",
                            0, nullptr, 0, KEY_WRITE, nullptr, &hkey, nullptr) == ERROR_SUCCESS) {
            const wchar_t* name = L"AirpWin";
            RegSetValueExW(hkey, L"DisplayName", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(name),
                           static_cast<DWORD>((wcslen(name) + 1) * sizeof(wchar_t)));
            wchar_t exe_path[MAX_PATH]{};
            DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                RegSetValueExW(hkey, L"IconUri", 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(exe_path),
                               static_cast<DWORD>((len + 1) * sizeof(wchar_t)));
            }
            RegCloseKey(hkey);
        }
    }
    airp::log::init_console();

    std::string display_name = "AirpWin";
    uint16_t port = 7000;
    bool explicit_port = false;
    bool show_console = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if ((arg == "-n" || arg == "--name") && i + 1 < argc) {
            display_name = argv[++i];
        } else if ((arg == "-p" || arg == "--port") && i + 1 < argc) {
            port = static_cast<uint16_t>(std::stoi(argv[++i]));
            explicit_port = true;
        } else if (arg == "--console") {
            show_console = true;
        } else if (arg == "-h" || arg == "--help") {
            airp::log::write(airp::log::Level::Info, "HELP",
                             "Usage: AirpWin.exe [-n|--name <DisplayName>] [-p|--port <Port>] [--console]");
            return 0;
        }
    }

    if (!show_console) {
        if (HWND con = GetConsoleWindow()) {
            ShowWindow(con, SW_HIDE);
        }
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        airp::log::write(airp::log::Level::Error, "SYS", "WSAStartup failed");
        return 1;
    }

    auto identity = airp::net::detect_device_identity(display_name);
    const std::string host_local = identity.host_name + ".local";

    airp::protocol::PairingContext pairing;
    if (!pairing.init()) {
        airp::log::write(airp::log::Level::Error, "CRYPTO", "Failed to initialize Ed25519 pairing context");
        WSACleanup();
        return 1;
    }
    identity.pk_hex = pairing.ed25519_public_key_hex();

    airp::log::write(airp::log::Level::Info, "INIT",
                     std::format("AirpWin v0.8.0 (Zero-Copy GPU + Direct2D UI + System Tray)"));
    airp::log::write(airp::log::Level::Info, "INIT",
                     std::format("Name='{}' | Host='{}' | LAN IP={} | MAC={}",
                                 identity.display_name, host_local, identity.ipv4, identity.mac_colon));

    airp::video::D3D11Window window;
    if (!window.start(identity.display_name)) {
        airp::log::write(airp::log::Level::Error, "D3D11", "Failed to initialize Direct3D 11 window");
        WSACleanup();
        return 1;
    }
    window.set_device_info(identity.display_name, identity.ipv4);

    airp::net::MdnsPublisher mdns;
    airp::net::RtspServer server(identity, pairing, window, port);
    g_mdns = &mdns;
    g_server = &server;
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    // Bind TCP socket BEFORE registering mDNS so we never advertise a dead port.
    bool bound = server.listen_socket_open();
    if (!bound && !explicit_port && server.last_error() == WSAEADDRINUSE) {
        airp::log::write(airp::log::Level::Warn, "RTSP",
                         std::format("Port {} is already in use (e.g. LonelyScreen running). Trying fallback ports 7001-7010...", port));
        for (uint16_t candidate = 7001; candidate <= 7010; ++candidate) {
            server.set_port(candidate);
            if (server.listen_socket_open()) {
                port = candidate;
                bound = true;
                break;
            }
        }
    }

    if (!bound) {
        airp::log::write(airp::log::Level::Error, "RTSP",
                         "Could not bind any port. Close other AirPlay receivers and try again.");
        std::printf("\nPress Enter to exit...");
        std::getchar();
        g_server = nullptr;
        g_mdns = nullptr;
        WSACleanup();
        return 1;
    }

    airp::log::write(airp::log::Level::Info, "INIT",
                     std::format("Port={} | UUID={} | Ctrl+C to stop", port, identity.pi_uuid));

    const auto airplay_txt = airp::protocol::build_airplay_txt(identity);
    const auto raop_txt = airp::protocol::build_raop_txt(identity);

    const bool ok_airplay = mdns.register_service(
        identity.display_name,
        "_airplay._tcp",
        host_local,
        port,
        airplay_txt
    );
    const bool ok_raop = mdns.register_service(
        identity.mac_compact + "@" + identity.display_name,
        "_raop._tcp",
        host_local,
        port,
        raop_txt
    );

    if (!ok_airplay && !ok_raop) {
        airp::log::write(airp::log::Level::Warn, "mDNS",
                         "No mDNS services registered; server will still listen on TCP port for direct tests.");
    } else {
        airp::log::write(airp::log::Level::Info, "READY",
                         std::format("Look for '{}' in iPhone Screen Mirroring / AirPlay menu.",
                                     identity.display_name));
    }

    const bool server_ok = server.run();

    g_server = nullptr;
    g_mdns = nullptr;
    mdns.unregister_all();
    window.stop();
    WSACleanup();
    return server_ok ? 0 : 1;
}
