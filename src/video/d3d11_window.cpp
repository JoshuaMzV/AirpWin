#include "video/d3d11_window.hpp"

#include "audio/smtc_controller.hpp"
#include "core/logger.hpp"
#include "core/updater.hpp"
#include "net/net_utils.hpp"

#include <Windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winmm.lib")

namespace airp::video {

namespace {

constexpr const char* kShaderSrc = R"(
cbuffer UVScaleBuf : register(b0) {
    float2 uv_scale;
    float2 _pad;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    float2 uv = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv  = uv;
    return o;
}

Texture2D    texBGRA : register(t0);
Texture2D    texY    : register(t1);
Texture2D    texUV   : register(t2);
SamplerState samp0   : register(s0);

float4 PSMainBGRA(VSOut i) : SV_TARGET {
    return float4(texBGRA.Sample(samp0, i.uv).rgb, 1.0);
}

// BT.709 limited-range NV12 -> RGB conversion directly on GPU (zero CPU cost)
float4 PSMainNV12(VSOut i) : SV_TARGET {
    float2 suv = i.uv * uv_scale;
    float y  = texY.Sample(samp0, suv).r;
    float2 uv = texUV.Sample(samp0, suv).rg;

    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    float u = uv.x - 0.5;
    float v = uv.y - 0.5;

    float r = y + 1.5748 * v;
    float g = y - 0.1873 * u - 0.4681 * v;
    float b = y + 1.8556 * u;
    return float4(saturate(float3(r, g, b)), 1.0);
}
)";

struct FrameBuffer {
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
};

template <typename T>
void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

} // namespace

struct D3D11Window::Impl {
    std::thread ui_thread;
    HWND hwnd = nullptr;
    HANDLE ready_event = nullptr;
    HANDLE frame_event = nullptr;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> init_ok{false};
    std::atomic<bool> fullscreen{false};
    bool multiview_resized = false;
    airpwin::audio::SmtcController smtc;
    WINDOWPLACEMENT saved_placement{sizeof(WINDOWPLACEMENT)};

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain1* swap_chain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps_bgra = nullptr;
    ID3D11PixelShader* ps_nv12 = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11Buffer* uv_cb = nullptr;

    // Fallback BGRA texture
    ID3D11Texture2D* bgra_tex = nullptr;
    ID3D11ShaderResourceView* bgra_srv = nullptr;
    int bgra_tex_w = 0;
    int bgra_tex_h = 0;

    // Zero-copy GPU NV12 texture + Y/UV SRVs
    ID3D11Texture2D* nv12_tex = nullptr;
    ID3D11ShaderResourceView* nv12_y_srv = nullptr;
    ID3D11ShaderResourceView* nv12_uv_srv = nullptr;
    int nv12_tex_w = 0;
    int nv12_tex_h = 0;
    int nv12_visible_w = 0;
    int nv12_visible_h = 0;

    int last_video_w = 0;
    int last_video_h = 0;

    // Synchronizes GPU context access between FFmpeg D3D11VA thread and UI render thread.
    std::mutex d3d_mutex;
    std::atomic<bool> nv12_dirty{false};
    std::atomic<bool> active_is_nv12{false};

    // Multi-session Multiview slots (Phase 3)
    struct VideoSlot {
        uint64_t session_id = 0;
        std::string device_name;
        ID3D11Texture2D* nv12_tex = nullptr;
        ID3D11ShaderResourceView* y_srv = nullptr;
        ID3D11ShaderResourceView* uv_srv = nullptr;
        int tex_w = 0;
        int tex_h = 0;
        int vis_w = 0;
        int vis_h = 0;
        bool has_frame = false;
    };
    std::unordered_map<uint64_t, VideoSlot> slots;

    // Double-buffered BGRA fallback exchange
    std::mutex frame_mutex;
    FrameBuffer write_buf;
    FrameBuffer read_buf;
    bool bgra_dirty = false;

    std::string initial_title = "AirpWin";
    int client_w = 960;
    int client_h = 540;

    // Direct2D + DirectWrite for Standby UI & Floating HUD
    ID2D1Factory1* d2d_factory = nullptr;
    ID2D1Device* d2d_device = nullptr;
    ID2D1DeviceContext* d2d_ctx = nullptr;
    ID2D1Bitmap1* d2d_target = nullptr;
    IDWriteFactory* dwrite_factory = nullptr;
    IDWriteTextFormat* fmt_title = nullptr;
    IDWriteTextFormat* fmt_sub = nullptr;
    IDWriteTextFormat* fmt_badge = nullptr;
    IDWriteTextFormat* fmt_hud = nullptr;

    // System Tray & UI State
    static constexpr UINT WM_TRAYICON = WM_APP + 1;
    static constexpr UINT ID_TRAY_SHOW = 1001;
    static constexpr UINT ID_TRAY_TOPMOST = 1002;
    static constexpr UINT ID_TRAY_MUTE = 1003;
    static constexpr UINT ID_TRAY_FULLSCREEN = 1004;
    static constexpr UINT ID_TRAY_CONSOLE = 1005;
    static constexpr UINT ID_TRAY_EXIT = 1006;
    static constexpr UINT ID_TRAY_UPDATE = 1007;
    static constexpr UINT ID_TRAY_NEW_INSTANCE = 1008;

    NOTIFYICONDATAW nid{};
    bool tray_added = false;
    HICON app_icon = nullptr;
    std::atomic<bool> always_on_top{false};
    std::atomic<bool> muted{false};
    std::atomic<bool> has_video_frame{false};
    std::atomic<bool> standby_dirty{true};
    std::mutex ui_mutex;
    std::string airplay_name = "AirpWin";
    std::string lan_ip = "0.0.0.0";
    std::string connected_device;
    std::string np_title;
    std::string np_artist;
    int np_pos_sec = 0;
    int np_dur_sec = 0;
    std::chrono::steady_clock::time_point np_sync_time{};
    std::function<void(bool)> mute_cb;
    std::chrono::steady_clock::time_point hud_until{};

    // First-run onboarding state
    bool onboarding_active = false;
    int onboarding_step = 0; // 0, 1, 2
    std::chrono::steady_clock::time_point onboarding_anim_start{};
    D2D1_RECT_F onboarding_btn_rc{0, 0, 0, 0};
    D2D1_RECT_F update_btn_rc{0, 0, 0, 0};
    D2D1_RECT_F console_btn_rc{0, 0, 0, 0};
    std::atomic<bool> updating_in_progress{false};

    static void toggle_console_window() {
        HWND con = GetConsoleWindow();
        if (!con) {
            if (AllocConsole()) {
                FILE* f1 = nullptr;
                FILE* f2 = nullptr;
                freopen_s(&f1, "CONOUT$", "w", stdout);
                freopen_s(&f2, "CONOUT$", "w", stderr);
                SetConsoleOutputCP(CP_UTF8);
            }
        } else {
            ShowWindow(con, IsWindowVisible(con) ? SW_HIDE : SW_SHOW);
        }
    }

    static std::wstring get_config_path() {
        PWSTR appdata = nullptr;
        std::wstring path = L"airpwin.ini";
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)) && appdata) {
            std::wstring dir = std::wstring(appdata) + L"\\AirpWin";
            CreateDirectoryW(dir.c_str(), nullptr);
            path = dir + L"\\config.ini";
            CoTaskMemFree(appdata);
        }
        return path;
    }

    void load_onboarding_state() {
        const std::wstring ini = get_config_path();
        const UINT done = GetPrivateProfileIntW(L"UI", L"OnboardingDone", 0, ini.c_str());
        onboarding_active = (done == 0);
        onboarding_step = 0;
        onboarding_anim_start = std::chrono::steady_clock::now();
    }

    void save_onboarding_done() {
        const std::wstring ini = get_config_path();
        WritePrivateProfileStringW(L"UI", L"OnboardingDone", L"1", ini.c_str());
    }

    void advance_onboarding() {
        if (!onboarding_active) return;
        if (onboarding_step < 2) {
            onboarding_step++;
            onboarding_anim_start = std::chrono::steady_clock::now();
        } else {
            onboarding_active = false;
            save_onboarding_done();
        }
        standby_dirty.store(true);
        if (frame_event) SetEvent(frame_event);
    }

    void show_hud(int ms = 2200) {
        hud_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        if (frame_event) SetEvent(frame_event);
    }

    static HICON create_app_icon() {
        constexpr int S = 32;
        BITMAPV5HEADER bi{};
        bi.bV5Size = sizeof(bi);
        bi.bV5Width = S;
        bi.bV5Height = -S;
        bi.bV5Planes = 1;
        bi.bV5BitCount = 32;
        bi.bV5Compression = BI_BITFIELDS;
        bi.bV5RedMask   = 0x00FF0000;
        bi.bV5GreenMask = 0x0000FF00;
        bi.bV5BlueMask  = 0x000000FF;
        bi.bV5AlphaMask = 0xFF000000;
        void* bits = nullptr;
        HDC hdc = GetDC(nullptr);
        HBITMAP hbm = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, hdc);
        if (!hbm || !bits) return nullptr;

        auto* px = static_cast<uint32_t*>(bits);
        for (int y = 0; y < S; ++y) {
            for (int x = 0; x < S; ++x) {
                const float fx = (x + 0.5f) / S - 0.5f;
                const float fy = (y + 0.5f) / S - 0.5f;
                const float ax = std::abs(fx), ay = std::abs(fy);
                // Rounded square SDF
                const float dx = (std::max)(ax - 0.34f, 0.0f);
                const float dy = (std::max)(ay - 0.34f, 0.0f);
                const float dist = std::sqrt(dx * dx + dy * dy) - 0.14f;
                if (dist > 0.02f) {
                    px[y * S + x] = 0x00000000;
                    continue;
                }
                const float t = (static_cast<float>(x) + static_cast<float>(y)) / (2.0f * S);
                const uint8_t r = static_cast<uint8_t>(56 + t * 20);
                const uint8_t g = static_cast<uint8_t>(110 + t * 90);
                const uint8_t b = static_cast<uint8_t>(245 - t * 25);
                uint32_t col = (0xFFu << 24) | (r << 16) | (g << 8) | b;

                // White AirPlay screen + triangle glyph
                const bool in_box = (x >= 7 && x <= 24 && y >= 7 && y <= 18) &&
                                    !(x >= 9 && x <= 22 && y >= 9 && y <= 16);
                const bool in_tri = (y >= 19 && y <= 25) &&
                                    (std::abs(x - 16) <= (y - 19));
                if (in_box || in_tri) col = 0xFFFFFFFF;
                px[y * S + x] = col;
            }
        }
        HBITMAP hmask = CreateBitmap(S, S, 1, 1, nullptr);
        ICONINFO ii{};
        ii.fIcon = TRUE;
        ii.hbmMask = hmask;
        ii.hbmColor = hbm;
        HICON ico = CreateIconIndirect(&ii);
        DeleteObject(hmask);
        DeleteObject(hbm);
        return ico;
    }

    void add_tray_icon() {
        if (!hwnd || tray_added) return;
        app_icon = create_app_icon();
        if (app_icon) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(app_icon));
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(app_icon));
        }
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon = app_icon ? app_icon : LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(nid.szTip, L"AirpWin — Listo");
        tray_added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    }

    void remove_tray_icon() {
        if (tray_added) {
            Shell_NotifyIconW(NIM_DELETE, &nid);
            tray_added = false;
        }
        if (app_icon) {
            DestroyIcon(app_icon);
            app_icon = nullptr;
        }
    }

    void update_tray_tip(const std::wstring& tip) {
        if (!tray_added) return;
        nid.uFlags = NIF_TIP;
        wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void show_tray_notification(const std::wstring& title, const std::wstring& body, const std::wstring& tip = L"") {
        if (!tray_added) return;
        nid.uFlags = NIF_INFO | (tip.empty() ? 0 : NIF_TIP);
        if (!tip.empty()) wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
        nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
        wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
        wcsncpy_s(nid.szInfo, body.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void show_tray_menu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        std::wstring status_txt;
        {
            std::lock_guard<std::mutex> lk(ui_mutex);
            if (connected_device.empty()) {
                status_txt = net::utf8_to_wide(std::format("AirpWin — Listo ({})", lan_ip));
            } else {
                status_txt = net::utf8_to_wide(std::format("Conectado: {}", connected_device));
            }
        }
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, status_txt.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW,
            IsWindowVisible(hwnd) ? L"Ocultar ventana" : L"Mostrar ventana");
        AppendMenuW(menu, MF_STRING | (always_on_top.load() ? MF_CHECKED : 0),
            ID_TRAY_TOPMOST, L"Siempre visible (Ctrl+T)");
        AppendMenuW(menu, MF_STRING | (muted.load() ? MF_CHECKED : 0),
            ID_TRAY_MUTE, L"Silenciar audio (M)");
        AppendMenuW(menu, MF_STRING | (fullscreen.load() ? MF_CHECKED : 0),
            ID_TRAY_FULLSCREEN, L"Pantalla completa (F11)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        HWND con = GetConsoleWindow();
        AppendMenuW(menu, MF_STRING | ((con && IsWindowVisible(con)) ? MF_CHECKED : 0),
            ID_TRAY_CONSOLE, L"Consola de logs");
        AppendMenuW(menu, MF_STRING, ID_TRAY_NEW_INSTANCE, L"Abrir otra instancia (AirpWin 2)");
        AppendMenuW(menu, MF_STRING, ID_TRAY_UPDATE, L"Buscar actualizaciones");
        AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Salir");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
    }

    void toggle_topmost() {
        const bool next = !always_on_top.load();
        always_on_top.store(next);
        if (hwnd) {
            SetWindowPos(hwnd, next ? HWND_TOPMOST : HWND_NOTOPMOST,
                0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        show_hud(1800);
    }

    void toggle_mute_state() {
        const bool next = !muted.load();
        muted.store(next);
        std::function<void(bool)> cb;
        {
            std::lock_guard<std::mutex> lk(ui_mutex);
            cb = mute_cb;
        }
        if (cb) cb(next);
        show_hud(1800);
    }

    static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(h, msg, wp, lp);
        }
        case WM_SIZE:
            if (self && wp != SIZE_MINIMIZED) {
                self->resize_swapchain(LOWORD(lp), HIWORD(lp));
                self->standby_dirty.store(true);
                if (self->frame_event) SetEvent(self->frame_event);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (self && self->has_video_frame.load()) {
                self->show_hud(1800);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (self && !self->has_video_frame.load()) {
                const float mx = static_cast<float>(LOWORD(lp));
                const float my = static_cast<float>(HIWORD(lp));
                if (self->onboarding_active) {
                    const auto& r = self->onboarding_btn_rc;
                    if (mx >= r.left && mx <= r.right && my >= r.top && my <= r.bottom) {
                        self->advance_onboarding();
                        return 0;
                    }
                }
                const auto& ur = self->update_btn_rc;
                if (mx >= ur.left && mx <= ur.right && my >= ur.top && my <= ur.bottom) {
                    PostMessageW(h, WM_COMMAND, ID_TRAY_UPDATE, 0);
                    return 0;
                }
                const auto& cr = self->console_btn_rc;
                if (mx >= cr.left && mx <= cr.right && my >= cr.top && my <= cr.bottom) {
                    PostMessageW(h, WM_COMMAND, ID_TRAY_CONSOLE, 0);
                    return 0;
                }
            }
            break;
        case WM_LBUTTONDBLCLK:
            if (self) self->toggle_fullscreen();
            return 0;
        case WM_KEYDOWN:
            if (self) {
                if (wp == VK_F11) {
                    self->toggle_fullscreen();
                    return 0;
                }
                if (wp == VK_ESCAPE && self->fullscreen.load()) {
                    self->toggle_fullscreen();
                    return 0;
                }
                if (wp == 'T' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                    self->toggle_topmost();
                    return 0;
                }
                if (wp == 'M') {
                    self->toggle_mute_state();
                    return 0;
                }
                if ((wp == VK_RETURN || wp == VK_SPACE) && !self->has_video_frame.load() && self->onboarding_active) {
                    self->advance_onboarding();
                    return 0;
                }
            }
            break;
        case WM_TRAYICON:
            if (self) {
                if (lp == WM_LBUTTONDBLCLK) {
                    if (IsWindowVisible(h)) {
                        ShowWindow(h, SW_HIDE);
                    } else {
                        ShowWindow(h, SW_SHOW);
                        SetForegroundWindow(h);
                    }
                } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                    self->show_tray_menu();
                }
            }
            return 0;
        case WM_COMMAND:
            if (self) {
                switch (LOWORD(wp)) {
                case ID_TRAY_SHOW:
                    if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
                    else { ShowWindow(h, SW_SHOW); SetForegroundWindow(h); }
                    return 0;
                case ID_TRAY_TOPMOST:
                    self->toggle_topmost();
                    return 0;
                case ID_TRAY_MUTE:
                    self->toggle_mute_state();
                    return 0;
                case ID_TRAY_FULLSCREEN:
                    self->toggle_fullscreen();
                    return 0;
                case ID_TRAY_CONSOLE:
                    Impl::toggle_console_window();
                    return 0;
                case ID_TRAY_NEW_INSTANCE: {
                    wchar_t exe_path[MAX_PATH]{};
                    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
                        ShellExecuteW(nullptr, L"open", exe_path, L"-n \"AirpWin 2\"", nullptr, SW_SHOWNORMAL);
                    }
                    return 0;
                }
                case ID_TRAY_UPDATE:
                    if (self->updating_in_progress.exchange(true)) return 0;
                    self->standby_dirty.store(true);
                    if (self->frame_event) SetEvent(self->frame_event);
                    std::thread([self, hwnd_copy = h]() {
                        const auto info = core::check_github_release("JoshuaMzV/AirpWin", "1.0.0");
                        auto reset_btn = [&]() {
                            self->updating_in_progress.store(false);
                            self->standby_dirty.store(true);
                            if (self->frame_event) SetEvent(self->frame_event);
                        };
                        if (!info.error.empty()) {
                            reset_btn();
                            MessageBoxW(hwnd_copy, net::utf8_to_wide(info.error).c_str(),
                                        L"AirpWin — Actualizaciones", MB_OK | MB_ICONINFORMATION);
                            return;
                        }
                        if (!info.available) {
                            reset_btn();
                            MessageBoxW(hwnd_copy, L"Ya tienes la última versión de AirpWin (v1.0.0).",
                                        L"AirpWin — Actualizaciones", MB_OK | MB_ICONINFORMATION);
                            return;
                        }
                        const std::wstring msg = net::utf8_to_wide(
                            std::format("Nueva versión disponible: {}\n¿Deseas descargar e instalar ahora?", info.latest_version));
                        if (MessageBoxW(hwnd_copy, msg.c_str(), L"AirpWin — Actualización disponible",
                                        MB_YESNO | MB_ICONQUESTION) == IDYES) {
                            if (info.download_url.empty()) {
                                reset_btn();
                                MessageBoxW(hwnd_copy, L"No se encontró AirpWin-Setup.exe en el release.",
                                            L"AirpWin — Error", MB_OK | MB_ICONWARNING);
                                return;
                            }
                            const std::wstring setup_path = core::download_file_to_temp(info.download_url, L"AirpWin-Setup.exe");
                            if (setup_path.empty()) {
                                reset_btn();
                                MessageBoxW(hwnd_copy, L"Error al descargar la actualización.",
                                            L"AirpWin — Error", MB_OK | MB_ICONERROR);
                                return;
                            }
                            const std::wstring cmd_args = std::format(L"/c timeout /t 2 /nobreak >nul & start \"\" \"{}\" /SILENT /CLOSEAPPLICATIONS /RESTARTAPPLICATIONS", setup_path);
                            ShellExecuteW(nullptr, L"open", L"cmd.exe", cmd_args.c_str(), nullptr, SW_HIDE);
                            self->stop_requested.store(true);
                            PostMessageW(hwnd_copy, WM_COMMAND, ID_TRAY_EXIT, 0);
                            ExitProcess(0);
                        } else {
                            reset_btn();
                        }
                    }).detach();
                    return 0;
                case ID_TRAY_EXIT:
                    self->stop_requested.store(true);
                    PostQuitMessage(0);
                    return 0;
                }
            }
            break;
        case WM_CLOSE:
            if (self) {
                ShowWindow(h, SW_HIDE);
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void fit_window_to_video(int vw, int vh) {
        if (!hwnd || fullscreen.load() || vw <= 0 || vh <= 0) return;

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;

        const int work_w = mi.rcWork.right - mi.rcWork.left;
        const int work_h = mi.rcWork.bottom - mi.rcWork.top;
        const int max_w = static_cast<int>(work_w * 0.82f);
        const int max_h = static_cast<int>(work_h * 0.82f);

        double scale = 1.0;
        if (vw > max_w || vh > max_h) {
            const double sx = static_cast<double>(max_w) / static_cast<double>(vw);
            const double sy = static_cast<double>(max_h) / static_cast<double>(vh);
            scale = (std::min)(sx, sy);
        }

        const int target_cw = (std::max)(240, static_cast<int>(vw * scale));
        const int target_ch = (std::max)(240, static_cast<int>(vh * scale));

        DWORD style = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
        RECT rc{0, 0, target_cw, target_ch};
        AdjustWindowRect(&rc, style, FALSE);
        const int win_w = rc.right - rc.left;
        const int win_h = rc.bottom - rc.top;

        const int pos_x = mi.rcWork.left + (work_w - win_w) / 2;
        const int pos_y = mi.rcWork.top + (work_h - win_h) / 2;

        SetWindowPos(hwnd, nullptr, pos_x, pos_y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
        log::write(log::Level::Info, "D3D11",
                   std::format("Window auto-fitted to {}x{} (device stream {}x{})",
                               target_cw, target_ch, vw, vh));
    }

    void toggle_fullscreen() {
        if (!hwnd) return;
        DWORD style = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
        if (!fullscreen.load()) {
            MONITORINFO mi{sizeof(mi)};
            if (GetWindowPlacement(hwnd, &saved_placement) &&
                GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
                SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
                SetWindowPos(hwnd, HWND_TOP,
                             mi.rcMonitor.left, mi.rcMonitor.top,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                fullscreen.store(true);
            }
        } else {
            SetWindowLongW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(hwnd, &saved_placement);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen.store(false);
        }
    }

    bool init_d3d() {
        D3D_FEATURE_LEVEL fl{};
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            nullptr, 0, D3D11_SDK_VERSION, &device, &fl, &context);
        if (FAILED(hr)) {
            // Fallback without video flag if a driver rejects it
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, &fl, &context);
            if (FAILED(hr)) {
                log::write(log::Level::Error, "D3D11", std::format("D3D11CreateDevice failed: 0x{:08X}", static_cast<uint32_t>(hr)));
                return false;
            }
        }

        // Enable multithread protection for shared FFmpeg D3D11VA device access.
        ID3D11Multithread* mt = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }

        IDXGIDevice* dxgi_dev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory2* factory = nullptr;
        device->QueryInterface(IID_PPV_ARGS(&dxgi_dev));
        dxgi_dev->GetAdapter(&adapter);
        adapter->GetParent(IID_PPV_ARGS(&factory));

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = static_cast<UINT>(client_w);
        scd.Height = static_cast<UINT>(client_h);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 3;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        hr = factory->CreateSwapChainForHwnd(device, hwnd, &scd, nullptr, nullptr, &swap_chain);
        safe_release(factory);
        safe_release(adapter);
        safe_release(dxgi_dev);
        if (FAILED(hr)) {
            log::write(log::Level::Error, "D3D11", std::format("CreateSwapChainForHwnd failed: 0x{:08X}", static_cast<uint32_t>(hr)));
            return false;
        }

        init_d2d();
        create_rtv();

        ID3DBlob* vs_blob = nullptr;
        ID3DBlob* ps_bgra_blob = nullptr;
        ID3DBlob* ps_nv12_blob = nullptr;
        ID3DBlob* err_blob = nullptr;

        if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr,
                              "VSMain", "vs_5_0", 0, 0, &vs_blob, &err_blob))) {
            safe_release(err_blob);
            return false;
        }
        if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr,
                              "PSMainBGRA", "ps_5_0", 0, 0, &ps_bgra_blob, &err_blob))) {
            safe_release(vs_blob);
            safe_release(err_blob);
            return false;
        }
        if (FAILED(D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr,
                              "PSMainNV12", "ps_5_0", 0, 0, &ps_nv12_blob, &err_blob))) {
            safe_release(vs_blob);
            safe_release(ps_bgra_blob);
            safe_release(err_blob);
            return false;
        }

        device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs);
        device->CreatePixelShader(ps_bgra_blob->GetBufferPointer(), ps_bgra_blob->GetBufferSize(), nullptr, &ps_bgra);
        device->CreatePixelShader(ps_nv12_blob->GetBufferPointer(), ps_nv12_blob->GetBufferSize(), nullptr, &ps_nv12);
        safe_release(vs_blob);
        safe_release(ps_bgra_blob);
        safe_release(ps_nv12_blob);
        safe_release(err_blob);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        device->CreateSamplerState(&sd, &sampler);

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = 16;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        device->CreateBuffer(&cbd, nullptr, &uv_cb);

        log::write(log::Level::Info, "D3D11",
                   "Direct3D 11 Zero-Copy NV12->RGB Flip Model ready (multithreaded shared device)");
        return true;
    }

    void init_d2d() {
        if (d2d_factory) return;
        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                                     reinterpret_cast<void**>(&d2d_factory)))) {
            return;
        }
        IDXGIDevice* dxgi_dev = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_dev)))) {
            if (SUCCEEDED(d2d_factory->CreateDevice(dxgi_dev, &d2d_device))) {
                d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_ctx);
            }
            dxgi_dev->Release();
        }
        if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(&dwrite_factory)))) {
            dwrite_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 34.0f, L"es-ES", &fmt_title);
            dwrite_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"es-ES", &fmt_sub);
            dwrite_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"es-ES", &fmt_badge);
            dwrite_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"es-ES", &fmt_hud);
            if (fmt_title) fmt_title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            if (fmt_sub)   fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            if (fmt_badge) fmt_badge->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    void create_rtv() {
        safe_release(d2d_target);
        safe_release(rtv);
        if (!swap_chain) return;
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            device->CreateRenderTargetView(back, nullptr, &rtv);
            if (d2d_ctx) {
                IDXGISurface* surf = nullptr;
                if (SUCCEEDED(back->QueryInterface(IID_PPV_ARGS(&surf)))) {
                    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    d2d_ctx->CreateBitmapFromDxgiSurface(surf, &bp, &d2d_target);
                    surf->Release();
                }
            }
            back->Release();
        }
    }

    void resize_swapchain(int w, int h) {
        if (!swap_chain || w <= 0 || h <= 0) return;
        std::lock_guard<std::mutex> lock(d3d_mutex);
        client_w = w;
        client_h = h;
        if (d2d_ctx) d2d_ctx->SetTarget(nullptr);
        safe_release(d2d_target);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        safe_release(rtv);
        swap_chain->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, 0);
        init_d2d();
        create_rtv();
    }

    void ensure_nv12_texture(int w, int h) {
        if (nv12_tex && nv12_tex_w == w && nv12_tex_h == h) return;
        safe_release(nv12_uv_srv);
        safe_release(nv12_y_srv);
        safe_release(nv12_tex);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &nv12_tex))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC y_desc{};
            y_desc.Format = DXGI_FORMAT_R8_UNORM;
            y_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            y_desc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(nv12_tex, &y_desc, &nv12_y_srv);

            D3D11_SHADER_RESOURCE_VIEW_DESC uv_desc{};
            uv_desc.Format = DXGI_FORMAT_R8G8_UNORM;
            uv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            uv_desc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(nv12_tex, &uv_desc, &nv12_uv_srv);

            nv12_tex_w = w;
            nv12_tex_h = h;
        }
    }

    void ensure_bgra_texture(int w, int h) {
        if (bgra_tex && bgra_tex_w == w && bgra_tex_h == h) return;
        safe_release(bgra_srv);
        safe_release(bgra_tex);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &bgra_tex))) {
            device->CreateShaderResourceView(bgra_tex, nullptr, &bgra_srv);
            bgra_tex_w = w;
            bgra_tex_h = h;
        }
    }

    void draw_viewport_in_rect(int vw, int vh, float rx, float ry, float rw, float rh) {
        const float cell_aspect = rw / (std::max)(1.0f, rh);
        const float vid_aspect = static_cast<float>(vw) / static_cast<float>((std::max)(1, vh));
        D3D11_VIEWPORT vp{};
        if (cell_aspect > vid_aspect) {
            vp.Height = rh;
            vp.Width = vp.Height * vid_aspect;
            vp.TopLeftX = rx + (rw - vp.Width) * 0.5f;
            vp.TopLeftY = ry;
        } else {
            vp.Width = rw;
            vp.Height = vp.Width / vid_aspect;
            vp.TopLeftX = rx;
            vp.TopLeftY = ry + (rh - vp.Height) * 0.5f;
        }
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);
    }

    void draw_viewport(int vw, int vh) {
        const float win_aspect = static_cast<float>(client_w) / static_cast<float>((std::max)(1, client_h));
        const float vid_aspect = static_cast<float>(vw) / static_cast<float>((std::max)(1, vh));
        D3D11_VIEWPORT vp{};
        if (win_aspect > vid_aspect) {
            vp.Height = static_cast<float>(client_h);
            vp.Width = vp.Height * vid_aspect;
            vp.TopLeftX = (static_cast<float>(client_w) - vp.Width) * 0.5f;
            vp.TopLeftY = 0.0f;
        } else {
            vp.Width = static_cast<float>(client_w);
            vp.Height = vp.Width / vid_aspect;
            vp.TopLeftX = 0.0f;
            vp.TopLeftY = (static_cast<float>(client_h) - vp.Height) * 0.5f;
        }
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);
    }

    void render_standby_ui() {
        if (!d2d_ctx || !d2d_target) return;
        const float w = static_cast<float>(client_w);
        const float h = static_cast<float>(client_h);
        if (w <= 0.0f || h <= 0.0f) return;

        std::string name, ip, dev_name, song_title, song_artist;
        int pos_s = 0, dur_s = 0;
        std::chrono::steady_clock::time_point sync_tp{};
        {
            std::lock_guard<std::mutex> lk(ui_mutex);
            name = airplay_name;
            ip = lan_ip;
            dev_name = connected_device;
            song_title = np_title;
            song_artist = np_artist;
            pos_s = np_pos_sec;
            dur_s = np_dur_sec;
            sync_tp = np_sync_time;
        }

        d2d_ctx->SetTarget(d2d_target);
        d2d_ctx->BeginDraw();

        // Deep dark gradient background
        ID2D1GradientStopCollection* stops = nullptr;
        D2D1_GRADIENT_STOP gs[2] = {
            {0.0f, D2D1::ColorF(0x0B0F1A, 1.0f)},
            {1.0f, D2D1::ColorF(0x131C31, 1.0f)}
        };
        ID2D1LinearGradientBrush* bg_brush = nullptr;
        if (SUCCEEDED(d2d_ctx->CreateGradientStopCollection(gs, 2, &stops))) {
            d2d_ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(w, h)),
                stops, &bg_brush);
            stops->Release();
        }
        if (bg_brush) {
            d2d_ctx->FillRectangle(D2D1::RectF(0, 0, w, h), bg_brush);
            bg_brush->Release();
        } else {
            d2d_ctx->Clear(D2D1::ColorF(0x0B0F1A, 1.0f));
        }

        if (!dev_name.empty() && !onboarding_active) {
            onboarding_btn_rc = D2D1::RectF(0, 0, 0, 0);
            update_btn_rc = D2D1::RectF(0, 0, 0, 0);
            console_btn_rc = D2D1::RectF(0, 0, 0, 0);

            ID2D1SolidColorBrush* accent = nullptr;
            ID2D1SolidColorBrush* text_main = nullptr;
            ID2D1SolidColorBrush* text_sub = nullptr;
            ID2D1SolidColorBrush* track_bg = nullptr;
            d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &accent);
            d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &text_main);
            d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x94A3B8, 1.0f), &text_sub);
            d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x2D3E63, 1.0f), &track_bg);

            const std::wstring wtitle = !song_title.empty()
                ? net::utf8_to_wide(song_artist.empty() ? song_title : std::format("{} — {}", song_title, song_artist))
                : net::utf8_to_wide(std::format("Audio activo · {}", dev_name));
            if (fmt_sub && text_main) {
                fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                d2d_ctx->DrawTextW(wtitle.c_str(), static_cast<UINT32>(wtitle.size()), fmt_sub,
                    D2D1::RectF(16.0f, 16.0f, w - 16.0f, 44.0f), text_main);
            }

            if (dur_s > 0 && sync_tp.time_since_epoch().count() > 0) {
                const int elapsed_s = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - sync_tp).count());
                const int cur_s = (std::min)(dur_s, (std::max)(0, pos_s + elapsed_s));
                const float bar_x = 24.0f;
                const float bar_w = w - 48.0f;
                const float bar_y = 54.0f;
                const float frac = static_cast<float>(cur_s) / static_cast<float>(dur_s);
                if (track_bg) d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar_x, bar_y, bar_x + bar_w, bar_y + 5.0f), 2.5f, 2.5f), track_bg);
                if (accent && frac > 0.0f) d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar_x, bar_y, bar_x + bar_w * frac, bar_y + 5.0f), 2.5f, 2.5f), accent);
                if (fmt_badge && text_sub) {
                    const std::wstring wtime = net::utf8_to_wide(std::format("{}:{:02d} / {}:{:02d}",
                        cur_s / 60, cur_s % 60, dur_s / 60, dur_s % 60));
                    d2d_ctx->DrawTextW(wtime.c_str(), static_cast<UINT32>(wtime.size()), fmt_badge,
                        D2D1::RectF(24.0f, 68.0f, w - 24.0f, 94.0f), text_sub);
                }
            }

            safe_release(track_bg);
            safe_release(text_sub);
            safe_release(text_main);
            safe_release(accent);
            d2d_ctx->EndDraw();
            d2d_ctx->SetTarget(nullptr);
            swap_chain->Present(1, 0);
            return;
        }

        // Center glass card
        const float cw = (std::min)(480.0f, w - 48.0f);
        const float ch = onboarding_active ? 320.0f : 270.0f;
        const float cx = (w - cw) * 0.5f;
        const float cy = (h - ch) * 0.5f - 8.0f;
        D2D1_ROUNDED_RECT card = D2D1::RoundedRect(D2D1::RectF(cx, cy, cx + cw, cy + ch), 18.0f, 18.0f);

        ID2D1SolidColorBrush* card_bg = nullptr;
        ID2D1SolidColorBrush* card_border = nullptr;
        ID2D1SolidColorBrush* accent = nullptr;
        ID2D1SolidColorBrush* green_dot = nullptr;
        ID2D1SolidColorBrush* text_main = nullptr;
        ID2D1SolidColorBrush* text_sub = nullptr;
        ID2D1SolidColorBrush* pill_bg = nullptr;
        ID2D1SolidColorBrush* btn_bg = nullptr;

        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x172036, 0.94f), &card_bg);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x2D3E63, 1.0f), &card_border);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &accent);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 1.0f), &green_dot);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &text_main);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x94A3B8, 1.0f), &text_sub);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.85f), &pill_bg);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x0284C7, 1.0f), &btn_bg);

        if (card_bg) d2d_ctx->FillRoundedRectangle(card, card_bg);
        if (card_border) d2d_ctx->DrawRoundedRectangle(card, card_border, 1.2f);

        // Vector Logo at top-center of card
        const float lx = w * 0.5f - 22.0f;
        const float ly = cy + 24.0f;
        if (btn_bg && text_main) {
            d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx, ly, lx + 44.0f, ly + 44.0f), 11.0f, 11.0f), btn_bg);
            d2d_ctx->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx + 10.0f, ly + 11.0f, lx + 34.0f, ly + 26.0f), 2.5f, 2.5f), text_main, 2.0f);
            d2d_ctx->DrawLine(D2D1::Point2F(lx + 15.0f, ly + 33.0f), D2D1::Point2F(lx + 22.0f, ly + 25.0f), text_main, 2.2f);
            d2d_ctx->DrawLine(D2D1::Point2F(lx + 29.0f, ly + 33.0f), D2D1::Point2F(lx + 22.0f, ly + 25.0f), text_main, 2.2f);
            d2d_ctx->DrawLine(D2D1::Point2F(lx + 15.0f, ly + 33.0f), D2D1::Point2F(lx + 29.0f, ly + 33.0f), text_main, 2.2f);
        }

        if (onboarding_active) {
            const auto elapsed = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - onboarding_anim_start).count();
            const float t = (std::min)(1.0f, elapsed / 260.0f);
            const float slide = (1.0f - t) * 14.0f;
            if (t < 1.0f) {
                standby_dirty.store(true);
            }

            const wchar_t* titles[3] = {
                L"Bienvenido a AirpWin",
                L"Conecta en segundos",
                L"Controles rápidos"
            };
            const std::wstring subs[3] = {
                L"Convierte tu PC en un receptor AirPlay 2 de baja latencia para iPhone, iPad y Mac.",
                net::utf8_to_wide(std::format("Abre Duplicar Pantalla en tu dispositivo Apple y selecciona «{}».", name)),
                L"F11 Pantalla completa  ·  Ctrl+T Fijar arriba  ·  M Silenciar\nClic derecho en el icono de la bandeja para más opciones."
            };

            if (fmt_title && text_main) {
                const std::wstring wt = titles[onboarding_step];
                d2d_ctx->DrawTextW(wt.c_str(), static_cast<UINT32>(wt.size()), fmt_title,
                    D2D1::RectF(cx + 24.0f, cy + 78.0f + slide, cx + cw - 24.0f, cy + 126.0f + slide), text_main);
            }
            if (fmt_sub && text_sub) {
                const auto& ws = subs[onboarding_step];
                d2d_ctx->DrawTextW(ws.c_str(), static_cast<UINT32>(ws.size()), fmt_sub,
                    D2D1::RectF(cx + 32.0f, cy + 132.0f + slide, cx + cw - 32.0f, cy + 205.0f + slide), text_sub);
            }

            // Progress dots
            for (int i = 0; i < 3; ++i) {
                const float dx = w * 0.5f + (i - 1) * 16.0f;
                const float dy = cy + 220.0f;
                d2d_ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 4.0f, 4.0f),
                    (i == onboarding_step) ? accent : card_border);
            }

            // Action button ("Siguiente ->" or "Empezar")
            const float bw = 160.0f;
            const float bh = 38.0f;
            const float bx = (w - bw) * 0.5f;
            const float by = cy + 246.0f;
            onboarding_btn_rc = D2D1::RectF(bx, by, bx + bw, by + bh);
            if (btn_bg) {
                d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(onboarding_btn_rc, 19.0f, 19.0f), btn_bg);
            }
            if (fmt_badge && text_main) {
                const wchar_t* btxt = (onboarding_step < 2) ? L"Siguiente  →" : L"Empezar";
                d2d_ctx->DrawTextW(btxt, static_cast<UINT32>(wcslen(btxt)), fmt_badge,
                    D2D1::RectF(bx, by + 9.0f, bx + bw, by + bh), text_main);
            }
        } else {
            onboarding_btn_rc = D2D1::RectF(0, 0, 0, 0);
            // Title
            if (fmt_title && text_main) {
                const std::wstring wt = net::utf8_to_wide(name);
                d2d_ctx->DrawTextW(wt.c_str(), static_cast<UINT32>(wt.size()), fmt_title,
                    D2D1::RectF(cx + 20.0f, cy + 78.0f, cx + cw - 20.0f, cy + 124.0f), text_main);
            }

            // Subtitle
            if (fmt_sub && text_sub) {
                const std::wstring ws = L"Receptor AirPlay 2 · Zero-Copy GPU";
                d2d_ctx->DrawTextW(ws.c_str(), static_cast<UINT32>(ws.size()), fmt_sub,
                    D2D1::RectF(cx + 20.0f, cy + 126.0f, cx + cw - 20.0f, cy + 152.0f), text_sub);
            }

            // Status pill with green dot
            std::string dev_name, song_title, song_artist;
            int pos_s = 0, dur_s = 0;
            {
                std::lock_guard<std::mutex> lk(ui_mutex);
                dev_name = connected_device;
                song_title = np_title;
                song_artist = np_artist;
                pos_s = np_pos_sec;
                dur_s = np_dur_sec;
            }
            const float pw = (std::min)(360.0f, cw - 40.0f);
            const float px = (w - pw) * 0.5f;
            const float py = cy + 162.0f;
            D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(D2D1::RectF(px, py, px + pw, py + 38.0f), 19.0f, 19.0f);
            if (pill_bg) d2d_ctx->FillRoundedRectangle(pill, pill_bg);
            if (card_border) d2d_ctx->DrawRoundedRectangle(pill, card_border, 1.0f);
            if (green_dot) {
                d2d_ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 22.0f, py + 19.0f), 5.0f, 5.0f), green_dot);
            }
            if (fmt_badge && text_main) {
                std::wstring wb;
                if (!song_title.empty()) {
                    wb = net::utf8_to_wide(song_artist.empty()
                        ? song_title
                        : std::format("{} — {}", song_title, song_artist));
                } else if (!dev_name.empty()) {
                    wb = net::utf8_to_wide(std::format("Audio activo: {}", dev_name));
                } else {
                    wb = net::utf8_to_wide(std::format("Esperando dispositivo  ·  {}", ip));
                }
                d2d_ctx->DrawTextW(wb.c_str(), static_cast<UINT32>(wb.size()), fmt_badge,
                    D2D1::RectF(px + 34.0f, py + 9.0f, px + pw - 12.0f, py + 32.0f), text_main);
            }

            // Progress bar when playing audio with duration
            if (dur_s > 0 && pill_bg && accent && fmt_badge && text_sub) {
                const float bar_w = pw - 24.0f;
                const float bar_x = px + 12.0f;
                const float bar_y = cy + 212.0f;
                const float frac = (std::min)(1.0f, (std::max)(0.0f, static_cast<float>(pos_s) / static_cast<float>(dur_s)));
                d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar_x, bar_y, bar_x + bar_w, bar_y + 5.0f), 2.5f, 2.5f), card_border);
                if (frac > 0.0f) {
                    d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar_x, bar_y, bar_x + bar_w * frac, bar_y + 5.0f), 2.5f, 2.5f), accent);
                }
                const std::wstring wtime = net::utf8_to_wide(std::format("{}:{:02d} / {}:{:02d}",
                    pos_s / 60, pos_s % 60, dur_s / 60, dur_s % 60));
                d2d_ctx->DrawTextW(wtime.c_str(), static_cast<UINT32>(wtime.size()), fmt_badge,
                    D2D1::RectF(cx + 20.0f, cy + 224.0f, cx + cw - 20.0f, cy + 250.0f), text_sub);
            } else if (fmt_badge && text_sub) {
                const std::wstring wh = dev_name.empty()
                    ? L"Abre Duplicar Pantalla o Audio AirPlay en tu iPhone, iPad o Mac"
                    : L"Reproduciendo solo audio · Puedes minimizar a la bandeja (X)";
                d2d_ctx->DrawTextW(wh.c_str(), static_cast<UINT32>(wh.size()), fmt_badge,
                    D2D1::RectF(cx + 20.0f, cy + 222.0f, cx + cw - 20.0f, cy + 250.0f), text_sub);
            }
        }

        // Bottom shortcuts bar + Console & Update buttons
        if (fmt_badge && text_sub) {
            const std::wstring wkeys = L"F11 Pantalla completa   ·   Ctrl+T Fijar arriba   ·   M Silenciar";
            d2d_ctx->DrawTextW(wkeys.c_str(), static_cast<UINT32>(wkeys.size()), fmt_badge,
                D2D1::RectF(20.0f, h - 38.0f, w - 300.0f, h - 12.0f), text_sub);

            console_btn_rc = D2D1::RectF(w - 285.0f, h - 42.0f, w - 178.0f, h - 12.0f);
            if (pill_bg) d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(console_btn_rc, 12.0f, 12.0f), pill_bg);
            if (card_border) d2d_ctx->DrawRoundedRectangle(D2D1::RoundedRect(console_btn_rc, 12.0f, 12.0f), card_border, 1.0f);
            d2d_ctx->DrawTextW(L"Consola", 7, fmt_badge,
                D2D1::RectF(console_btn_rc.left, console_btn_rc.top + 6.0f, console_btn_rc.right, console_btn_rc.bottom), text_sub);

            update_btn_rc = D2D1::RectF(w - 170.0f, h - 42.0f, w - 18.0f, h - 12.0f);
            if (pill_bg) d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(update_btn_rc, 12.0f, 12.0f), pill_bg);
            if (card_border) d2d_ctx->DrawRoundedRectangle(D2D1::RoundedRect(update_btn_rc, 12.0f, 12.0f), card_border, 1.0f);
            if (accent) {
                const wchar_t* utxt = updating_in_progress.load() ? L"Descargando..." : L"↻ Actualizar";
                d2d_ctx->DrawTextW(utxt, static_cast<UINT32>(wcslen(utxt)), fmt_badge,
                    D2D1::RectF(update_btn_rc.left, update_btn_rc.top + 6.0f, update_btn_rc.right, update_btn_rc.bottom), accent);
            }
        }

        safe_release(btn_bg);
        safe_release(pill_bg);
        safe_release(text_sub);
        safe_release(text_main);
        safe_release(green_dot);
        safe_release(accent);
        safe_release(card_border);
        safe_release(card_bg);

        d2d_ctx->EndDraw();
        d2d_ctx->SetTarget(nullptr);
        swap_chain->Present(1, 0);
    }

    void render_hud_overlay() {
        if (!d2d_ctx || !d2d_target) return;
        if (std::chrono::steady_clock::now() > hud_until) return;

        std::string dev;
        {
            std::lock_guard<std::mutex> lk(ui_mutex);
            dev = connected_device;
        }
        if (dev.empty()) dev = "AirPlay Conectado";
        if (muted.load()) dev += "  ·  SILENCIADO";
        if (always_on_top.load()) dev += "  ·  FIJADO";

        const std::wstring wdev = net::utf8_to_wide(dev);
        const float pw = (std::min)(static_cast<float>(client_w) - 32.0f,
                                    static_cast<float>(wdev.size()) * 8.2f + 36.0f);
        D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(D2D1::RectF(16.0f, 16.0f, 16.0f + pw, 48.0f), 16.0f, 16.0f);

        d2d_ctx->SetTarget(d2d_target);
        d2d_ctx->BeginDraw();
        ID2D1SolidColorBrush* bg = nullptr;
        ID2D1SolidColorBrush* fg = nullptr;
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0x0B0F1A, 0.78f), &bg);
        d2d_ctx->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 0.95f), &fg);
        if (bg) d2d_ctx->FillRoundedRectangle(pill, bg);
        if (fg && fmt_hud) {
            d2d_ctx->DrawTextW(wdev.c_str(), static_cast<UINT32>(wdev.size()), fmt_hud,
                D2D1::RectF(30.0f, 22.0f, 16.0f + pw - 14.0f, 44.0f), fg);
        }
        safe_release(fg);
        safe_release(bg);
        d2d_ctx->EndDraw();
        d2d_ctx->SetTarget(nullptr);
    }

    bool render_if_needed() {
        // Multi-session Multiview grid rendering when 2+ video slots are active.
        if (nv12_dirty.load()) {
            std::lock_guard<std::mutex> lock(d3d_mutex);
            if (slots.size() > 1 && rtv) {
                nv12_dirty.store(false);
                const float clear[4] = {0.04f, 0.06f, 0.10f, 1.0f};
                context->OMSetRenderTargets(1, &rtv, nullptr);
                context->ClearRenderTargetView(rtv, clear);

                const int total = static_cast<int>(slots.size());
                int cols = 1;
                int rows = 1;
                if (total == 2) {
                    if (client_w >= client_h) { cols = 2; rows = 1; }
                    else { cols = 1; rows = 2; }
                } else if (total == 3) {
                    if (static_cast<float>(client_w) >= static_cast<float>(client_h) * 1.45f) {
                        cols = 3; rows = 1;
                    } else {
                        cols = 2; rows = 2;
                    }
                } else if (total == 4) {
                    cols = 2; rows = 2;
                } else {
                    cols = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(total))));
                    rows = (total + cols - 1) / cols;
                }

                const float pad = 12.0f;
                const float gap = 12.0f;
                const float usable_w = (std::max)(1.0f, static_cast<float>(client_w) - 2.0f * pad - gap * static_cast<float>(cols - 1));
                const float usable_h = (std::max)(1.0f, static_cast<float>(client_h) - 2.0f * pad - gap * static_cast<float>(rows - 1));
                const float cw = usable_w / static_cast<float>(cols);
                const float ch = usable_h / static_cast<float>(rows);

                int idx = 0;
                for (auto& kv : slots) {
                    auto& s = kv.second;
                    if (s.has_frame && s.y_srv && s.uv_srv && s.vis_w > 0 && s.vis_h > 0) {
                        const int col = idx % cols;
                        const int row = idx / cols;
                        const int items_in_row = (row == rows - 1) ? (total - row * cols) : cols;
                        const float row_offset_x = (items_in_row < cols)
                            ? (static_cast<float>(cols - items_in_row) * (cw + gap) * 0.5f)
                            : 0.0f;
                        const float rx = pad + row_offset_x + static_cast<float>(col) * (cw + gap);
                        const float ry = pad + static_cast<float>(row) * (ch + gap);
                        draw_viewport_in_rect(s.vis_w, s.vis_h, rx, ry, cw, ch);

                        if (uv_cb) {
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            if (SUCCEEDED(context->Map(uv_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                                float* uv = static_cast<float*>(mapped.pData);
                                uv[0] = static_cast<float>(s.vis_w) / static_cast<float>((std::max)(1, s.tex_w));
                                uv[1] = static_cast<float>(s.vis_h) / static_cast<float>((std::max)(1, s.tex_h));
                                uv[2] = 0.0f;
                                uv[3] = 0.0f;
                                context->Unmap(uv_cb, 0);
                            }
                        }

                        ID3D11ShaderResourceView* srvs[2] = {s.y_srv, s.uv_srv};
                        context->IASetInputLayout(nullptr);
                        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        context->VSSetShader(vs, nullptr, 0);
                        context->PSSetShader(ps_nv12, nullptr, 0);
                        context->PSSetConstantBuffers(0, 1, &uv_cb);
                        context->PSSetShaderResources(1, 2, srvs);
                        context->PSSetSamplers(0, 1, &sampler);
                        context->Draw(3, 0);
                        ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
                        context->PSSetShaderResources(1, 2, null_srvs);
                    }
                    ++idx;
                }
                render_hud_overlay();
                swap_chain->Present(0, 0);
                return true;
            }
        }

        // Prefer zero-copy GPU NV12 path when dirty.
        if (nv12_dirty.exchange(false)) {
            int vw = 0, vh = 0;
            {
                std::lock_guard<std::mutex> lock(d3d_mutex);
                if (!rtv || !nv12_y_srv || !nv12_uv_srv) return false;
                vw = nv12_visible_w;
                vh = nv12_visible_h;
            }

            if (vw != last_video_w || vh != last_video_h) {
                last_video_w = vw;
                last_video_h = vh;
                fit_window_to_video(vw, vh);
            }
            if (!IsWindowVisible(hwnd)) {
                ShowWindow(hwnd, SW_SHOW);
            }

            {
                std::lock_guard<std::mutex> lock(d3d_mutex);
                if (!rtv || !nv12_y_srv || !nv12_uv_srv) return false;

                const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                context->OMSetRenderTargets(1, &rtv, nullptr);
                context->ClearRenderTargetView(rtv, clear);
                draw_viewport(vw, vh);

                if (uv_cb && nv12_tex_w > 0 && nv12_tex_h > 0) {
                    D3D11_MAPPED_SUBRESOURCE cb_map{};
                    if (SUCCEEDED(context->Map(uv_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &cb_map))) {
                        float vals[4] = {
                            static_cast<float>(vw) / static_cast<float>(nv12_tex_w),
                            static_cast<float>(vh) / static_cast<float>(nv12_tex_h),
                            0.0f,
                            0.0f
                        };
                        std::memcpy(cb_map.pData, vals, sizeof(vals));
                        context->Unmap(uv_cb, 0);
                    }
                }

                ID3D11ShaderResourceView* srvs[2] = {nv12_y_srv, nv12_uv_srv};
                context->IASetInputLayout(nullptr);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                context->VSSetShader(vs, nullptr, 0);
                context->PSSetShader(ps_nv12, nullptr, 0);
                context->PSSetConstantBuffers(0, 1, &uv_cb);
                context->PSSetShaderResources(1, 2, srvs);
                context->PSSetSamplers(0, 1, &sampler);
                context->Draw(3, 0);
                ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
                context->PSSetShaderResources(1, 2, null_srvs);
            }
            // Present outside d3d_mutex so the D3D11VA decoder never stalls!
            render_hud_overlay();
            swap_chain->Present(0, 0);
            return true;
        }

        if (!has_video_frame.load() && standby_dirty.exchange(false)) {
            std::lock_guard<std::mutex> lock(d3d_mutex);
            render_standby_ui();
            return false;
        }

        // Fallback CPU BGRA path.
        bool swapped = false;
        {
            std::lock_guard<std::mutex> lock(frame_mutex);
            if (bgra_dirty && read_buf.width >= 0 && write_buf.width > 0 && write_buf.height > 0) {
                std::swap(read_buf, write_buf);
                bgra_dirty = false;
                swapped = true;
            }
        }
        if (!swapped) return false;

        const int fw = read_buf.width;
        const int fh = read_buf.height;
        if (fw != last_video_w || fh != last_video_h) {
            last_video_w = fw;
            last_video_h = fh;
            fit_window_to_video(fw, fh);
        }
        if (!IsWindowVisible(hwnd)) {
            ShowWindow(hwnd, SW_SHOW);
        }

        std::lock_guard<std::mutex> lock(d3d_mutex);
        ensure_bgra_texture(fw, fh);
        if (!rtv || !bgra_tex || !bgra_srv) return true;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(bgra_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            const int src_stride = fw * 4;
            if (static_cast<int>(mapped.RowPitch) == src_stride) {
                std::memcpy(mapped.pData, read_buf.bgra.data(), static_cast<size_t>(src_stride) * static_cast<size_t>(fh));
            } else {
                for (int y = 0; y < fh; ++y) {
                    std::memcpy(
                        static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                        read_buf.bgra.data() + static_cast<size_t>(y) * src_stride,
                        static_cast<size_t>(src_stride)
                    );
                }
            }
            context->Unmap(bgra_tex, 0);
        }

        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->OMSetRenderTargets(1, &rtv, nullptr);
        context->ClearRenderTargetView(rtv, clear);
        draw_viewport(fw, fh);

        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs, nullptr, 0);
        context->PSSetShader(ps_bgra, nullptr, 0);
        context->PSSetShaderResources(0, 1, &bgra_srv);
        context->PSSetSamplers(0, 1, &sampler);
        context->Draw(3, 0);

        swap_chain->Present(0, 0);
        return true;
    }

    void cleanup() {
        remove_tray_icon();
        std::lock_guard<std::mutex> lock(d3d_mutex);
        safe_release(fmt_hud);
        safe_release(fmt_badge);
        safe_release(fmt_sub);
        safe_release(fmt_title);
        safe_release(dwrite_factory);
        safe_release(d2d_target);
        safe_release(d2d_ctx);
        safe_release(d2d_device);
        safe_release(d2d_factory);
        safe_release(nv12_uv_srv);
        safe_release(nv12_y_srv);
        safe_release(nv12_tex);
        safe_release(bgra_srv);
        safe_release(bgra_tex);
        safe_release(uv_cb);
        safe_release(sampler);
        safe_release(ps_nv12);
        safe_release(ps_bgra);
        safe_release(vs);
        safe_release(rtv);
        safe_release(swap_chain);
        safe_release(context);
        safe_release(device);
    }
};

D3D11Window::D3D11Window() : impl_(std::make_unique<Impl>()) {}

D3D11Window::~D3D11Window() {
    stop();
}

ID3D11Device* D3D11Window::d3d_device() const {
    return impl_->device;
}

bool D3D11Window::start(const std::string& title) {
    if (running_.load()) return true;
    impl_->initial_title = title;
    impl_->stop_requested.store(false);
    impl_->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl_->frame_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    impl_->ui_thread = std::thread([this]() {
        timeBeginPeriod(1);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        const HINSTANCE inst = GetModuleHandleW(nullptr);
        const wchar_t* cls_name = L"AirpWinD3D11WindowClass";
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = Impl::wnd_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = cls_name;
        RegisterClassExW(&wc);

        RECT rc{0, 0, impl_->client_w, impl_->client_h};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        const std::wstring wtitle = net::utf8_to_wide(impl_->initial_title);
        impl_->hwnd = CreateWindowExW(
            0, cls_name, wtitle.c_str(), WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT,
            rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, inst, impl_.get());

        const bool ok = impl_->hwnd && impl_->init_d3d();
        if (ok) {
            BOOL dark = TRUE;
            DwmSetWindowAttribute(impl_->hwnd, 20, &dark, sizeof(dark));
            impl_->load_onboarding_state();
            impl_->add_tray_icon();
            impl_->smtc.init(impl_->hwnd);
            ShowWindow(impl_->hwnd, SW_SHOW);
            impl_->standby_dirty.store(true);
        }
        impl_->init_ok.store(ok);
        running_.store(ok);
        SetEvent(impl_->ready_event);

        if (ok) {
            MSG msg{};
            while (!impl_->stop_requested.load()) {
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        impl_->stop_requested.store(true);
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                if (impl_->render_if_needed()) {
                    rendered_frames_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    const DWORD wait_ms = (!impl_->has_video_frame.load() && impl_->np_dur_sec > 0) ? 500 : 16;
                    const DWORD wr = MsgWaitForMultipleObjects(1, &impl_->frame_event, FALSE, wait_ms, QS_ALLINPUT);
                    if (wr == WAIT_TIMEOUT && !impl_->has_video_frame.load() && impl_->np_dur_sec > 0) {
                        impl_->standby_dirty.store(true);
                    }
                }
            }
        }

        impl_->cleanup();
        if (impl_->hwnd) {
            DestroyWindow(impl_->hwnd);
            impl_->hwnd = nullptr;
        }
        timeEndPeriod(1);
        running_.store(false);
    });

    WaitForSingleObject(impl_->ready_event, 5000);
    CloseHandle(impl_->ready_event);
    impl_->ready_event = nullptr;
    return impl_->init_ok.load();
}

void D3D11Window::stop() {
    impl_->stop_requested.store(true);
    if (impl_->frame_event) SetEvent(impl_->frame_event);
    if (impl_->ui_thread.joinable()) {
        impl_->ui_thread.join();
    }
    if (impl_->frame_event) {
        CloseHandle(impl_->frame_event);
        impl_->frame_event = nullptr;
    }
    running_.store(false);
}

void D3D11Window::submit_nv12_d3d11_texture(
    ID3D11Texture2D* src_tex,
    uint32_t src_subresource,
    int width,
    int height
) {
    if (!src_tex || width <= 0 || height <= 0 || !running_.load()) return;

    D3D11_TEXTURE2D_DESC src_desc{};
    src_tex->GetDesc(&src_desc);

    std::lock_guard<std::mutex> lock(impl_->d3d_mutex);
    if (!impl_->device || !impl_->context) return;

    // Create NV12 texture matching source surface dimensions (hardware decoders often pad height to 16).
    impl_->ensure_nv12_texture(static_cast<int>(src_desc.Width), static_cast<int>(src_desc.Height));
    if (!impl_->nv12_tex) return;

    impl_->context->CopySubresourceRegion(
        impl_->nv12_tex, 0, 0, 0, 0,
        src_tex, src_subresource, nullptr);
    impl_->nv12_visible_w = width;
    impl_->nv12_visible_h = height;
    impl_->active_is_nv12.store(true);
    impl_->has_video_frame.store(true);
    if (impl_->nv12_dirty.exchange(true)) {
        overwritten_frames_.fetch_add(1, std::memory_order_relaxed);
    }
    if (impl_->frame_event) SetEvent(impl_->frame_event);
}

void D3D11Window::submit_bgra_frame(const uint8_t* data, int stride, int width, int height) {
    if (!data || width <= 0 || height <= 0 || !running_.load()) return;
    std::lock_guard<std::mutex> lock(impl_->frame_mutex);
    const size_t dst_stride = static_cast<size_t>(width) * 4;
    const size_t needed = dst_stride * static_cast<size_t>(height);
    if (impl_->write_buf.bgra.size() != needed) {
        impl_->write_buf.bgra.resize(needed);
    }
    if (stride == static_cast<int>(dst_stride)) {
        std::memcpy(impl_->write_buf.bgra.data(), data, needed);
    } else {
        for (int y = 0; y < height; ++y) {
            std::memcpy(
                impl_->write_buf.bgra.data() + static_cast<size_t>(y) * dst_stride,
                data + static_cast<size_t>(y) * static_cast<size_t>(stride),
                dst_stride
            );
        }
    }
    impl_->write_buf.width = width;
    impl_->write_buf.height = height;
    impl_->active_is_nv12.store(false);
    impl_->has_video_frame.store(true);
    impl_->bgra_dirty = true;
    if (impl_->frame_event) SetEvent(impl_->frame_event);
}

void D3D11Window::register_slot(uint64_t session_id, const std::string& device_name) {
    std::lock_guard<std::mutex> lock(impl_->d3d_mutex);
    auto& s = impl_->slots[session_id];
    s.session_id = session_id;
    s.device_name = device_name;
}

void D3D11Window::unregister_slot(uint64_t session_id) {
    std::lock_guard<std::mutex> lock(impl_->d3d_mutex);
    auto it = impl_->slots.find(session_id);
    if (it != impl_->slots.end()) {
        if (it->second.uv_srv) it->second.uv_srv->Release();
        if (it->second.y_srv) it->second.y_srv->Release();
        if (it->second.nv12_tex) it->second.nv12_tex->Release();
        impl_->slots.erase(it);
    }
    if (impl_->slots.size() <= 1) {
        impl_->multiview_resized = false;
    }
    if (impl_->slots.empty()) {
        impl_->has_video_frame.store(false);
        impl_->standby_dirty.store(true);
    }
    if (impl_->frame_event) SetEvent(impl_->frame_event);
}

void D3D11Window::submit_slot_nv12(
    uint64_t session_id,
    ID3D11Texture2D* src_tex,
    uint32_t src_subresource,
    int width,
    int height
) {
    if (!src_tex || width <= 0 || height <= 0 || !running_.load()) return;

    // If only 1 slot is active, also keep the single-screen path updated.
    {
        std::lock_guard<std::mutex> lock(impl_->d3d_mutex);
        if (!impl_->device || !impl_->context) return;

        D3D11_TEXTURE2D_DESC src_desc{};
        src_tex->GetDesc(&src_desc);
        const int tw = static_cast<int>(src_desc.Width);
        const int th = static_cast<int>(src_desc.Height);

        auto& s = impl_->slots[session_id];
        s.session_id = session_id;
        if (!s.nv12_tex || s.tex_w != tw || s.tex_h != th) {
            if (s.uv_srv) { s.uv_srv->Release(); s.uv_srv = nullptr; }
            if (s.y_srv)  { s.y_srv->Release();  s.y_srv = nullptr; }
            if (s.nv12_tex) { s.nv12_tex->Release(); s.nv12_tex = nullptr; }

            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(tw);
            td.Height = static_cast<UINT>(th);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(impl_->device->CreateTexture2D(&td, nullptr, &s.nv12_tex)) && s.nv12_tex) {
                D3D11_SHADER_RESOURCE_VIEW_DESC yd{};
                yd.Format = DXGI_FORMAT_R8_UNORM;
                yd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                yd.Texture2D.MipLevels = 1;
                impl_->device->CreateShaderResourceView(s.nv12_tex, &yd, &s.y_srv);

                D3D11_SHADER_RESOURCE_VIEW_DESC uvd{};
                uvd.Format = DXGI_FORMAT_R8G8_UNORM;
                uvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                uvd.Texture2D.MipLevels = 1;
                impl_->device->CreateShaderResourceView(s.nv12_tex, &uvd, &s.uv_srv);
                s.tex_w = tw;
                s.tex_h = th;
            }
        }
        if (s.nv12_tex) {
            impl_->context->CopySubresourceRegion(s.nv12_tex, 0, 0, 0, 0, src_tex, src_subresource, nullptr);
            s.vis_w = width;
            s.vis_h = height;
            s.has_frame = true;
        }
    }

    if (impl_->slots.size() <= 1) {
        submit_nv12_d3d11_texture(src_tex, src_subresource, width, height);
    } else {
        impl_->active_is_nv12.store(true);
        impl_->has_video_frame.store(true);
        impl_->nv12_dirty.store(true);
        if (!impl_->multiview_resized && impl_->hwnd && !impl_->fullscreen.load()) {
            impl_->multiview_resized = true;
            MONITORINFO mi{sizeof(mi)};
            RECT rc{0, 0, 1280, 720};
            DWORD style = static_cast<DWORD>(GetWindowLongW(impl_->hwnd, GWL_STYLE));
            AdjustWindowRect(&rc, style, FALSE);
            const int ww = rc.right - rc.left;
            const int wh = rc.bottom - rc.top;
            if (GetMonitorInfoW(MonitorFromWindow(impl_->hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                const int cx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
                const int cy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
                SetWindowPos(impl_->hwnd, nullptr, cx, cy, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(impl_->hwnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        if (impl_->frame_event) SetEvent(impl_->frame_event);
    }
}

void D3D11Window::set_title(const std::string& title) {
    if (impl_->hwnd) {
        SetWindowTextW(impl_->hwnd, net::utf8_to_wide(title).c_str());
    }
}

void D3D11Window::set_device_info(const std::string& airplay_name, const std::string& lan_ip) {
    {
        std::lock_guard<std::mutex> lk(impl_->ui_mutex);
        impl_->airplay_name = airplay_name;
        impl_->lan_ip = lan_ip;
    }
    impl_->standby_dirty.store(true);
    if (impl_->frame_event) SetEvent(impl_->frame_event);
}

void D3D11Window::set_connected_device(const std::string& device_name) {
    {
        std::lock_guard<std::mutex> lk(impl_->ui_mutex);
        impl_->connected_device = device_name;
        if (device_name.empty()) {
            impl_->np_title.clear();
            impl_->np_artist.clear();
            impl_->np_pos_sec = 0;
            impl_->np_dur_sec = 0;
        }
    }
    if (device_name.empty()) {
        impl_->has_video_frame.store(false);
        impl_->standby_dirty.store(true);
        set_title("AirpWin");
        impl_->show_tray_notification(L"AirpWin", L"Dispositivo desconectado", L"AirpWin — Listo");
        impl_->smtc.clear();
        if (impl_->hwnd && !impl_->fullscreen.load()) {
            if (!IsWindowVisible(impl_->hwnd)) {
                ShowWindow(impl_->hwnd, SW_SHOW);
            }
            MONITORINFO mi{sizeof(mi)};
            RECT rc{0, 0, 960, 540};
            DWORD style = static_cast<DWORD>(GetWindowLongW(impl_->hwnd, GWL_STYLE));
            AdjustWindowRect(&rc, style, FALSE);
            const int ww = rc.right - rc.left;
            const int wh = rc.bottom - rc.top;
            if (GetMonitorInfoW(MonitorFromWindow(impl_->hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                const int cx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
                const int cy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
                SetWindowPos(impl_->hwnd, nullptr, cx, cy, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(impl_->hwnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    } else {
        impl_->standby_dirty.store(true);
        set_title(std::format("AirpWin — {}", device_name));
        impl_->show_tray_notification(L"Dispositivo conectado", net::utf8_to_wide(device_name),
                                      net::utf8_to_wide(std::format("AirpWin — {}", device_name)));
        impl_->show_hud(2800);
        if (impl_->hwnd && !impl_->has_video_frame.load() && !impl_->fullscreen.load()) {
            ShowWindow(impl_->hwnd, SW_HIDE);
        }
    }
    if (impl_->frame_event) SetEvent(impl_->frame_event);
}

void D3D11Window::set_now_playing(const std::string& title, const std::string& artist, int pos_sec, int dur_sec) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->ui_mutex);
        if (!title.empty() && title != impl_->np_title) { impl_->np_title = title; changed = true; }
        if (!artist.empty() && artist != impl_->np_artist) { impl_->np_artist = artist; changed = true; }
        if (dur_sec > 0 && (pos_sec != impl_->np_pos_sec || dur_sec != impl_->np_dur_sec)) {
            impl_->np_pos_sec = pos_sec;
            impl_->np_dur_sec = dur_sec;
            impl_->np_sync_time = std::chrono::steady_clock::now();
            changed = true;
        }
    }
    if (changed) {
        if (!title.empty()) {
            impl_->smtc.set_metadata(title, artist);
            impl_->smtc.set_playing(true);
        }
        impl_->standby_dirty.store(true);
        if (impl_->frame_event) SetEvent(impl_->frame_event);
        if (impl_->hwnd && !IsWindowVisible(impl_->hwnd) && !title.empty()) {
            const std::wstring body = net::utf8_to_wide(
                artist.empty() ? title : std::format("{} — {}", title, artist));
            impl_->show_tray_notification(L"Reproduciendo ahora", body);
        }
    }
}

void D3D11Window::set_mute_callback(std::function<void(bool)> cb) {
    std::lock_guard<std::mutex> lk(impl_->ui_mutex);
    impl_->mute_cb = std::move(cb);
}

void D3D11Window::set_console_visible(bool visible) {
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, visible ? SW_SHOW : SW_HIDE);
    }
}

void D3D11Window::toggle_always_on_top() {
    impl_->toggle_topmost();
}

void D3D11Window::toggle_mute() {
    impl_->toggle_mute_state();
}

} // namespace airp::video
