#include "debug_menu.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include <nx/runtime.h>

#include "debug_font.h"
#include "keymap.h"
#include "netplay/netplay.h"
#include "nvn/nvn_vk.h"
#include "platform.h"
#include "users.h"

namespace nx::dbg {

namespace {

constexpr int kW = 800, kH = 600;
constexpr uint32_t kBg = 0xFF121218;
constexpr uint32_t kPanel = 0xFF1C1C26;
constexpr uint32_t kPanelHi = 0xFF2A2A3A;
constexpr uint32_t kBorder = 0xFF3C3C52;
constexpr uint32_t kText = 0xFFE9E9F2;
constexpr uint32_t kDim = 0xFF9A9AB0;
constexpr uint32_t kAccent = 0xFFFFD24A;
constexpr uint32_t kGood = 0xFF7FE08A;
constexpr uint32_t kBad = 0xFFE86A6A;

enum HitId {
    kHitTabUser = 1, kHitTabKeys = 2, kHitTabKeys2 = 3,
    kHitFpsToggle = 4, kHitNet = 5,
    kHitSaveName = 10, kHitRevertName = 11, kHitCloseUser = 12,
    kHitDefaults = 30, kHitReload = 31, kHitCloseKeys = 32,
    kHitDefaults2 = 40, kHitReload2 = 41, kHitCloseKeys2 = 42,
    kHitUserBase = 200, kHitActionBase = 100, kHitActionBase2 = 300,
};

struct Hit {
    float x, y, w, h;
    int id;
};

struct State {
    bool visible = false;
    bool dirty = true;
    bool blink = false;
    bool name_focus = true;
    int tab = 0;  // 0 users, 1 keys
    int sel_user = 0;
    int capture = -1;  // int(KeyAction) being rebound, -1 none
    std::string name;
    std::string status;
    uint32_t status_color = kGood;
    uint64_t status_until = 0;
    uint64_t last_frame = 0;
    bool dumped = false;
    std::vector<Hit> hits;
};

State g;
SDL_Window* g_win = nullptr;
SDL_WindowID g_win_id = 0;
SDL_Renderer* g_ren = nullptr;
SDL_Texture* g_tex = nullptr;
SDL_Window* g_prev_focus = nullptr;  // the game's window when the menu opened: focus goes back there on close
std::vector<uint32_t> g_px(size_t(kW) * kH);

uint64_t now_ms() { return SDL_GetTicks(); }

void show();
void hide();

// ---- drawing: a CPU RGBA buffer shown through a streaming texture ------------------------------------------------

void px(int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || x >= kW || y >= kH) return;
    g_px[size_t(y) * kW + x] = c;
}

void fill(int x, int y, int w, int h, uint32_t c) {
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(kW, x + w), y1 = std::min(kH, y + h);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) g_px[size_t(yy) * kW + xx] = c;
}

void frame_box(int x, int y, int w, int h, uint32_t c) {
    fill(x, y, w, 1, c);
    fill(x, y + h - 1, w, 1, c);
    fill(x, y, 1, h, c);
    fill(x + w - 1, y, 1, h, c);
}

size_t utf8_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

int text_width(const std::string& s, int scale) {
    int n = 0;
    for (size_t i = 0; i < s.size(); i += utf8_len((unsigned char)s[i])) n++;
    return n * kFontW * scale;
}

// One glyph per character: the font is ASCII, so anything else (an accented nickname, for now) shows '?'.
void text(int x, int y, const std::string& s, uint32_t c, int scale = 2) {
    int cx = x;
    for (size_t i = 0; i < s.size();) {
        unsigned char ch = (unsigned char)s[i];
        size_t len = utf8_len(ch);
        int code = (ch >= 32 && ch < 127 && len == 1) ? int(ch) : int('?');
        const uint8_t* glyph = kFont[code];
        for (int row = 0; row < kFontH; row++) {
            uint8_t bits = glyph[row];
            for (int col = 0; col < kFontW; col++)
                if (bits & (1u << col)) fill(cx + col * scale, y + row * scale, scale, scale, c);
        }
        cx += kFontW * scale;
        i += len;
    }
}

std::string fit(const std::string& s, int max_px, int scale) {
    int max_chars = max_px / (kFontW * scale);
    int n = 0;
    size_t i = 0;
    for (; i < s.size() && n < max_chars; i += utf8_len((unsigned char)s[i])) n++;
    return s.substr(0, i);
}

void button(int x, int y, int w, int h, const std::string& label, int id, bool accent = false, int scale = 2) {
    fill(x, y, w, h, accent ? kAccent : kPanelHi);
    frame_box(x, y, w, h, accent ? kAccent : kBorder);
    text(x + (w - text_width(label, scale)) / 2, y + (h - kFontH * scale) / 2, label, accent ? 0xFF101014 : kText,
         scale);
    g.hits.push_back({float(x), float(y), float(w), float(h), id});
}

void tab_button(int x, int y, int w, const std::string& label, bool active, int id) {
    fill(x, y, w, 34, active ? kAccent : kPanel);
    frame_box(x, y, w, 34, active ? kAccent : kBorder);
    text(x + (w - text_width(label, 2)) / 2, y + 9, label, active ? 0xFF101014 : kDim, 2);
    g.hits.push_back({float(x), float(y), float(w), 34.0f, id});
}

void set_status(const std::string& s, bool ok = true) {
    g.status = s;
    g.status_color = ok ? kGood : kBad;
    g.status_until = now_ms() + 5000;
    g.dirty = true;
}

std::string short_uid(const UserInfo& u) {
    char b[32];
    std::snprintf(b, sizeof b, "%016llx", (unsigned long long)u.hi);
    return std::string(b + 8);  // the low half is enough to tell users apart in the menu
}

// ---- the two tabs ------------------------------------------------------------------------------------------------

void draw_user_tab() {
    auto users = users_all();
    UserInfo boot = user_boot();
    if (users.empty()) {
        text(16, 96, "users.txt no tiene usuarios.", kBad, 2);
        return;
    }
    if (g.sel_user < 0 || size_t(g.sel_user) >= users.size()) g.sel_user = 0;

    text(16, 96, "Usuario activo: " + boot.nickname, kText, 2);
    text(16, 122, "Nombre del usuario elegido (max. 31):", kDim, 1);

    fill(16, 138, kW - 32, 44, kPanel);
    frame_box(16, 138, kW - 32, 44, g.name_focus ? kAccent : kBorder);
    text(26, 152, g.name, kText, 2);
    if (g.name_focus && g.blink) fill(27 + text_width(g.name, 2), 152, 3, 18, kAccent);
    std::string count = std::to_string(g.name.size()) + "/31";
    text(kW - 24 - text_width(count, 1), 158, count, kDim, 1);

    text(16, 192, "ENTER guarda - ESC deshace - Backspace borra", kDim, 1);
    text(16, 218, "Usuarios (clic para editar):", kDim, 1);

    for (size_t i = 0; i < users.size(); i++) {
        int y = 240 + int(i) * 32;
        bool sel = int(i) == g.sel_user;
        bool boot_user = users[i].lo == boot.lo && users[i].hi == boot.hi;
        fill(16, y, kW - 32, 30, sel ? kPanelHi : kPanel);
        if (sel) frame_box(16, y, kW - 32, 30, kAccent);
        text(24, y + 7, boot_user ? "*" : " ", kAccent, 2);
        text(48, y + 7, std::to_string(i + 1) + ".", kDim, 2);
        text(112, y + 7, users[i].nickname, kText, 2);
        std::string uid = short_uid(users[i]);
        text(kW - 24 - text_width(uid, 1), y + 11, uid, kDim, 1);
        g.hits.push_back({16, float(y), float(kW - 32), 30, kHitUserBase + int(i)});
    }

    button(16, 516, 150, 36, "GUARDAR", kHitSaveName, true);
    button(182, 516, 150, 36, "DESHACER", kHitRevertName);
    button(kW - 146, 516, 130, 34, "CERRAR", kHitCloseUser);
}

void draw_keys_tab() {
    const int rows = (int(kKeyActionCount) + 1) / 2;
    for (int i = 0; i < int(kKeyActionCount); i++) {
        KeyAction a = KeyAction(i);
        bool capture = g.capture == i;
        int x = (i / rows) ? 408 : 16;
        int y = 96 + (i % rows) * 38;
        fill(x, y, 376, 36, kPanel);
        frame_box(x, y, 376, 36, capture ? kAccent : kBorder);
        text(x + 10, y + 4, key_action_display(a), kText, 2);
        if (capture) {
            text(x + 10, y + 23, "Pulsa la tecla nueva... ESC cancela", kAccent, 1);
        } else {
            auto keys = keymap_keys(a);
            std::string s;
            for (uint32_t sc : keys) {
                if (!s.empty()) s += ", ";
                s += key_scancode_display(sc);
            }
            if (s.empty()) s = "(sin tecla)";
            text(x + 10, y + 23, fit(s, 240, 1), keys.empty() ? kBad : kDim, 1);
        }
        button(x + 376 - 116, y + 6, 108, 24, "CAMBIAR", kHitActionBase + i, capture, 1);
    }

    button(16, 516, 170, 36, "POR DEFECTO", kHitDefaults);
    button(202, 516, 150, 36, "RECARGAR", kHitReload);
    button(kW - 146, 516, 130, 34, "CERRAR", kHitCloseKeys);
    text(16, 560, "Los cambios se guardan en keymap.txt al instante.", kDim, 1);
}

void draw_keys2_tab() {
    const int rows = (int(kKeyActionCount) + 1) / 2;
    for (int i = 0; i < int(kKeyActionCount); i++) {
        KeyAction a = KeyAction(i);
        bool capture = g.capture == i;
        int x = (i / rows) ? 408 : 16;
        int y = 96 + (i % rows) * 38;
        fill(x, y, 376, 36, kPanel);
        frame_box(x, y, 376, 36, capture ? kAccent : kBorder);
        text(x + 10, y + 4, key_action_display(a), kText, 2);
        if (capture) {
            text(x + 10, y + 23, "Pulsa la tecla nueva... ESC cancela", kAccent, 1);
        } else {
            auto keys = keymap2_keys(a);
            std::string s;
            for (uint32_t sc : keys) {
                if (!s.empty()) s += ", ";
                s += key_scancode_display(sc);
            }
            if (s.empty()) s = "(sin tecla)";
            text(x + 10, y + 23, fit(s, 240, 1), keys.empty() ? kBad : kDim, 1);
        }
        button(x + 376 - 116, y + 6, 108, 24, "CAMBIAR", kHitActionBase2 + i, capture, 1);
    }

    button(16, 516, 170, 36, "POR DEFECTO", kHitDefaults2);
    button(202, 516, 150, 36, "RECARGAR", kHitReload2);
    button(kW - 146, 516, 130, 34, "CERRAR", kHitCloseKeys2);
    text(16, 560, "Los cambios se guardan en keymap2.txt al instante.", kDim, 1);
}

void build_frame() {
    g.hits.clear();
    fill(0, 0, kW, kH, kBg);
    text(16, 14, "P4AU - MENU DEBUG", kAccent, 2);
    std::string hint = "F1 cierra";
    text(kW - 16 - text_width(hint, 1), 20, hint, kDim, 1);
    bool fps = nx::nvn::fps_overlay_wanted();
    button(kW - 16 - text_width(hint, 1) - 12 - 190, 10, 190, 26, fps ? "FPS: ACTIVADO" : "FPS: DESACTIVADO",
           kHitFpsToggle, fps, 1);
    // NETPLAY: the session's state; clicking it aborts the session (the game carries on alone from its state).
    std::string net_txt = "NET: sin sesion";
    bool net_on = false;
    if (netplay::desynced()) {
        net_txt = "NET: DESYNC!";
        net_on = true;
    } else if (netplay::session_halted()) {
        net_txt = "NET: ESPERANDO";
        net_on = true;
    } else if (netplay::active()) {
        net_txt = "NET: " + std::to_string(netplay::net_rtt_ns() / 1'000'000) + "ms D" +
                  std::to_string(netplay::input_delay());
        net_on = true;
    }
    button(kW - 16 - text_width(hint, 1) - 12 - 190 - 12 - 160, 10, 160, 26, net_txt.c_str(), kHitNet, net_on, 1);
    tab_button(16, 50, 150, "USUARIO", g.tab == 0, kHitTabUser);
    tab_button(178, 50, 150, "TECLADO", g.tab == 1, kHitTabKeys);
    tab_button(340, 50, 150, "TECLADO P2", g.tab == 2, kHitTabKeys2);

    if (g.tab == 0) draw_user_tab(); else if (g.tab == 1) draw_keys_tab(); else draw_keys2_tab();

    fill(0, kH - 24, kW, 24, kPanel);
    if (!g.status.empty() && now_ms() < g.status_until) text(16, kH - 19, g.status, g.status_color, 1);
    else text(16, kH - 19, "Pestanas: clic arriba. F1 cierra el menu.", kDim, 1);
}

void dump_ppm(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
    for (uint32_t c : g_px) {
        uint8_t rgb[3] = {uint8_t((c >> 16) & 0xFF), uint8_t((c >> 8) & 0xFF), uint8_t(c & 0xFF)};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

void present() {
    build_frame();
    if (g_ren && g_tex) {
        SDL_UpdateTexture(g_tex, nullptr, g_px.data(), kW * 4);
        SDL_RenderClear(g_ren);
        SDL_RenderTexture(g_ren, g_tex, nullptr, nullptr);
        SDL_RenderPresent(g_ren);
    }
}

// ---- state changes -----------------------------------------------------------------------------------------------

void ensure_keymap() {
    if (keymap_entries().empty()) {
        keymap_reset_defaults();
        keymap_load(plat::data_root() + "/keymap.txt");
    }
    if (keymap2_entries().empty()) {
        keymap2_reset_defaults();
        keymap2_load(plat::data_root() + "/keymap2.txt");
    }
}

void load_name() {
    auto users = users_all();
    if (users.empty()) {
        g.name.clear();
        return;
    }
    if (g.sel_user < 0 || size_t(g.sel_user) >= users.size()) g.sel_user = 0;
    g.name = users[size_t(g.sel_user)].nickname;
    g.name_focus = true;
    g.dirty = true;
}

void save_name() {
    auto users = users_all();
    if (users.empty() || g.sel_user < 0 || size_t(g.sel_user) >= users.size()) return;
    UserInfo u = users[size_t(g.sel_user)];
    if (user_rename(u.lo, u.hi, g.name))
        set_status("Nombre guardado en users.txt", true);
    else
        set_status("No se pudo guardar el nombre", false);
    load_name();
}

void save_keymap() {
    bool ok = keymap_save(plat::data_root() + "/keymap.txt");
    set_status(ok ? "keymap.txt guardado" : "ERROR: no se pudo escribir keymap.txt", ok);
}

void save_keymap2() {
    bool ok = keymap2_save(plat::data_root() + "/keymap2.txt");
    set_status(ok ? "keymap2.txt guardado" : "ERROR: no se pudo escribir keymap2.txt", ok);
}

void assign_capture(uint32_t scancode) {
    if (g.capture < 0) return;
    KeyAction a = KeyAction(g.capture);
    keymap_assign(a, scancode);
    save_keymap();
    std::string msg = std::string(key_action_display(a)) + " -> " + key_scancode_display(scancode);
    set_status(msg, true);
    g.capture = -1;
}

void assign_capture2(uint32_t scancode) {
    if (g.capture < 0) return;
    KeyAction a = KeyAction(g.capture);
    keymap2_assign(a, scancode);
    save_keymap2();
    std::string msg = std::string(key_action_display(a)) + " -> " + key_scancode_display(scancode);
    set_status(msg, true);
    g.capture = -1;
}

void text_input(const char* s) {
    if (g.tab != 0 || !g.name_focus || !s) return;
    for (size_t i = 0; s[i];) {
        size_t len = utf8_len((unsigned char)s[i]);
        // Control characters are never part of a nickname; 31 bytes is users.txt's own limit.
        if ((unsigned char)s[i] >= 32 && g.name.size() + len <= 31) g.name.append(s + i, len);
        i += len;
    }
    g.dirty = true;
}

void key_down(uint32_t scancode, bool repeat) {
    if (scancode == SDL_SCANCODE_F1) {  // F1 always closes, from either window
        hide();
        return;
    }
    if (g.capture >= 0) {
        if (scancode == SDL_SCANCODE_ESCAPE) {
            g.capture = -1;
            set_status("Asignacion cancelada", true);
            return;
        }
        if (repeat || scancode == SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) return;
        if (g.tab == 1) assign_capture(scancode);
        else if (g.tab == 2) assign_capture2(scancode);
        return;
    }
    if (g.tab == 0 && g.name_focus) {
        if (scancode == SDL_SCANCODE_BACKSPACE) {
            if (!g.name.empty()) {
                size_t b = g.name.size() - 1;
                while (b > 0 && ((unsigned char)g.name[b] & 0xC0) == 0x80) b--;
                g.name.resize(b);
            }
            g.dirty = true;
        } else if (scancode == SDL_SCANCODE_RETURN) {
            save_name();
        } else if (scancode == SDL_SCANCODE_ESCAPE) {
            load_name();
            set_status("Nombre deshecho", true);
        }
    }
}

void activate(int id) {
    if (id == kHitNet) {
        const bool was = netplay::active() || netplay::session_halted();
        netplay::abort_session();
        set_status(was ? "Netplay abortada: el juego sigue solo" : "Sin sesion de netplay", true);
        g.dirty = true;
        return;
    }
    if (id == kHitFpsToggle) {
        bool on = !nx::nvn::fps_overlay_wanted();
        nx::nvn::set_fps_overlay(on);
        nx::nvn::present_pass_refresh();  // the overlay needs the present pass: remake the swapchain
        set_status(on ? "Contador de FPS activado" : "Contador de FPS desactivado", true);
        g.dirty = true;
        return;
    }
    if (id == kHitTabUser) { g.tab = 0; load_name(); g.dirty = true; return; }
    if (id == kHitTabKeys) { g.tab = 1; g.capture = -1; g.dirty = true; return; }
    if (id == kHitTabKeys2) { g.tab = 2; g.capture = -1; g.dirty = true; return; }
    if (id == kHitSaveName) { save_name(); return; }
    if (id == kHitRevertName) { load_name(); set_status("Nombre deshecho", true); return; }
    if (id == kHitCloseUser || id == kHitCloseKeys || id == kHitCloseKeys2) {
        hide();
        return;
    }
    if (id == kHitDefaults) { keymap_reset_defaults(); save_keymap(); set_status("Mapa por defecto restaurado", true); return; }
    if (id == kHitReload) {
        keymap_reset_defaults();
        keymap_load(plat::data_root() + "/keymap.txt");
        set_status("keymap.txt recargado", true);
        return;
    }
    if (id == kHitDefaults2) { keymap2_reset_defaults(); save_keymap2(); set_status("Mapa P2 por defecto restaurado", true); return; }
    if (id == kHitReload2) {
        keymap2_reset_defaults();
        keymap2_load(plat::data_root() + "/keymap2.txt");
        set_status("keymap2.txt recargado", true);
        return;
    }
    if (id >= kHitUserBase && id < kHitUserBase + int(kMaxUsers)) {
        g.sel_user = id - kHitUserBase;
        load_name();
        return;
    }
    if (id >= kHitActionBase && id < kHitActionBase + int(kKeyActionCount)) {
        g.capture = id - kHitActionBase;
        set_status(std::string("Rebind: ") + key_action_display(KeyAction(g.capture)) + " - pulsa la tecla", true);
        g.dirty = true;
        return;
    }
    if (id >= kHitActionBase2 && id < kHitActionBase2 + int(kKeyActionCount)) {
        g.capture = id - kHitActionBase2;
        set_status(std::string("Rebind P2: ") + key_action_display(KeyAction(g.capture)) + " - pulsa la tecla", true);
        g.dirty = true;
    }
}

void click(float mx, float my) {
    for (auto it = g.hits.rbegin(); it != g.hits.rend(); ++it) {
        if (mx >= it->x && mx < it->x + it->w && my >= it->y && my < it->y + it->h) {
            activate(it->id);
            return;
        }
    }
}

void show() {
    if (g.visible) return;
    ensure_keymap();
    g.visible = true;
    g.capture = -1;
    g.dirty = true;
    g.last_frame = 0;
    g.dumped = false;

    if (!plat::headless()) {
        if (!g_win) {
            g_win = SDL_CreateWindow("P4AU - Menu debug (F1)", kW, kH,
                                     SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
            if (!g_win) {
                nx::log("debug_menu: SDL_CreateWindow: %s", SDL_GetError());
                g.visible = false;
                return;
            }
            g_win_id = SDL_GetWindowID(g_win);
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable))
                SDL_SetWindowPosition(g_win, usable.x + (usable.w - kW) / 2, usable.y + (usable.h - kH) / 2);
            g_ren = SDL_CreateRenderer(g_win, nullptr);
            if (!g_ren) {
                nx::log("debug_menu: SDL_CreateRenderer: %s", SDL_GetError());
                SDL_DestroyWindow(g_win);
                g_win = nullptr;
                g.visible = false;
                return;
            }
            SDL_SetRenderVSync(g_ren, 0);
            g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, kW, kH);
            if (!g_tex) {
                nx::log("debug_menu: SDL_CreateTexture: %s", SDL_GetError());
                SDL_DestroyRenderer(g_ren);
                SDL_DestroyWindow(g_win);
                g_ren = nullptr;
                g_win = nullptr;
                g.visible = false;
                return;
            }
            SDL_SetTextureScaleMode(g_tex, SDL_SCALEMODE_NEAREST);
        }
        SDL_ShowWindow(g_win);
        g_prev_focus = SDL_GetKeyboardFocus();
        SDL_RaiseWindow(g_win);
        SDL_StartTextInput(g_win);
    }

    load_name();
    nx::log("debug_menu: open (%s)", plat::headless() ? "headless" : "window");
    set_status("Los cambios de teclas se guardan al instante. F1 cierra.", true);
}

void hide() {
    if (!g.visible) return;
    g.visible = false;
    g.capture = -1;
    if (g_prev_focus) {  // give the keyboard back to the game before hiding the menu
        SDL_RaiseWindow(g_prev_focus);
        g_prev_focus = nullptr;
    }
    if (g_win) {
        SDL_StopTextInput(g_win);
        SDL_HideWindow(g_win);
    }
    nx::log("debug_menu: close");
}

}  // namespace

bool menu_visible() { return g.visible; }

void menu_toggle() {
    if (g.visible) hide(); else show();
}

bool menu_event(const SDL_Event& e) {
    if (!g.visible) return false;
    switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (g_win && e.window.windowID == g_win_id) {
            hide();
            return true;
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        if (g_win && e.window.windowID == g_win_id) {
            SDL_StartTextInput(g_win);
            g.dirty = true;
        }
        return false;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (g_win && e.button.windowID == g_win_id) {
            if (e.button.button == SDL_BUTTON_LEFT) click(e.button.x, e.button.y);
            return true;
        }
        break;
    case SDL_EVENT_KEY_DOWN:
        if (g_win && e.key.windowID == g_win_id) {
            key_down(e.key.scancode, e.key.repeat);
            return true;
        }
        break;
    case SDL_EVENT_TEXT_INPUT:
        if (g_win && e.text.windowID == g_win_id) {
            text_input(e.text.text);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

void menu_poll() {
    static bool auto_tried = false;
    if (!auto_tried) {
        auto_tried = true;
        if (std::getenv("NX_DEBUG_MENU_AUTO")) show();
    }
    if (!g.visible) return;

    uint64_t t = now_ms();
    bool blink = ((t / 500) & 1) != 0;
    if (blink != g.blink) {
        g.blink = blink;
        g.dirty = true;
    }

    // Test hook: NX_DEBUG_MENU_DUMP=<dir> writes all tabs as PPM once, even headless, so the layout can be checked
    // without a screen (tools/frames.py turns them into PNG).
    if (const char* dir = std::getenv("NX_DEBUG_MENU_DUMP"); dir && !g.dumped) {
        g.dumped = true;
        int keep = g.tab;
        for (int tab = 0; tab < 3; tab++) {
            g.tab = tab;
            build_frame();
            const char* names[3] = {"/menu_user.ppm", "/menu_keys.ppm", "/menu_keys2.ppm"};
            dump_ppm(std::string(dir) + names[tab]);
        }
        g.tab = keep;
        g.dirty = true;
    }

    if (g.dirty || (g_ren && t - g.last_frame >= 33)) {
        present();
        g.last_frame = t;
        g.dirty = false;
    }
}

}  // namespace nx::dbg

#else  // no debug menu on the other hosts yet

namespace nx::dbg {

bool menu_visible() { return false; }
void menu_toggle() {}
void menu_poll() {}
bool menu_event(const void*) { return false; }

}  // namespace nx::dbg

#endif
