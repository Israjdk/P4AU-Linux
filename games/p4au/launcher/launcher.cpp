// P4AU launcher: a small graphical front-end (SDL3) so the game can be configured, installed and started without the
// terminal. It replaces games/p4au/tools/launcher.sh for players: pick how to play (offline, LAN host, LAN client, or
// online through the relay with the in-game lobby), pick the user, rebind the keyboard, pick the game's ROM and keys
// and install (import + recompile + shaders + build) with one button, or just recompile.
//
// It is a separate executable (p4au_launcher), not part of the game: it draws its own pixels with the 8x8 font in
// debug_font.h (the same immediate-mode style as the F1 debug menu and the netplay lobby), reuses the keymap module
// for the keyboard, reads users.txt for the user list, and then either runs the prepare/build scripts or replaces
// itself with the game (exec) so only one process is left running. Linux desktop only, like the debug menu.
//
// Build:  cmake … -DNX_GAME=p4au … && ninja p4au_launcher      (or games/p4au/tools/launcher_gui.sh)
// Run:    private/p4au/build/p4au_launcher
#include <SDL3/SDL.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "debug_font.h"
#include "keymap.h"

// The repository root, fixed at configure time (CMake). Everything the launcher needs hangs off it: the game data
// (private/p4au), the prepare/build scripts and the compiled binary.
#ifndef NX_SOURCE_DIR
#define NX_SOURCE_DIR "."
#endif

namespace {

using namespace nx;

constexpr int kW = 960, kH = 680;
constexpr uint32_t kBg = 0xFF121218;
constexpr uint32_t kPanel = 0xFF1C1C26;
constexpr uint32_t kPanelHi = 0xFF2A2A3A;
constexpr uint32_t kBorder = 0xFF3C3C52;
constexpr uint32_t kText = 0xFFE9E9F2;
constexpr uint32_t kDim = 0xFF9A9AB0;
constexpr uint32_t kAccent = 0xFFFFD24A;  // P4 yellow
constexpr uint32_t kGood = 0xFF7FE08A;
constexpr uint32_t kBad = 0xFFE86A6A;

// ---- tabs and hit ids --------------------------------------------------------------------------------------------
enum Tab { kTabPlay = 0, kTabKeys = 1, kTabBuild = 2, kTabInstall = 3 };

// Two ways to play: alone, or online through the private relay (which pairs a host and a client for a room). The old
// direct-LAN modes were dropped: the relay does the same job without needing two machines to reach each other.
enum Mode { kModeOffline = 0, kModeRelay = 1 };

enum HitId {
    kHitTabBase = 1,  // + tab index
    kHitModeBase = 10, kHitPlay = 20, kHitUserBase = 30,
    kHitRelay = 42, kHitRoom = 43,
    kHitRom = 44, kHitKeys = 45, kHitTKeys = 46,
    kHitBrowseRom = 47, kHitBrowseKeys = 48, kHitBrowseTKeys = 49,
    kHitSkipImport = 52, kHitKeysP1 = 53, kHitKeysP2 = 54, kHitDefaults = 55, kHitReload = 56,
    kHitRelayBind = 57, kHitRelayPort = 58, kHitRelayToggle = 59,
    kHitActionBase = 100, kHitActionBase2 = 300,
    kHitBuild = 200, kHitBuildClear = 201, kHitPrepare = 202,
    kHitFbCancel = 210, kHitFbEntryBase = 5000,
};

struct Hit {
    float x, y, w, h;
    int id;
};

struct State {
    int tab = kTabPlay;
    Mode mode = kModeOffline;
    int focus = -1;   // text field with the caret (a field HitId), -1 none
    int capture = -1;  // KeyAction being rebound, -1 none
    bool keys_p2 = false;  // the keyboard tab shows player 2 when true
    int sel_user = 0;
    std::string relay = "127.0.0.1:27016";  // the relay this client connects to (ip:puerto)
    std::string room = "p4au";
    // The local relay server this launcher can start: which interface it listens on and on which port. 127.0.0.1 for
    // play on this machine / the local network, or a Tailscale / LAN address for peers elsewhere.
    std::string relay_bind = "127.0.0.1";
    std::string relay_port = "27016";
    // Install: the player's own dump and keys.
    std::string rom, keys, tkeys;
    bool skip_import = false;
    std::string status;
    uint32_t status_color = kGood;
    uint64_t status_until = 0;
    bool blink = false;
    bool dirty = true;
    std::vector<Hit> hits;
} g;

// The prepare/build runs in its own thread so the window keeps responding; it appends here and the UI shows the tail.
std::mutex g_log_mtx;
std::vector<std::string> g_log;
bool g_building = false;
int g_build_exit = -1;

std::vector<uint32_t> g_px(size_t(kW) * kH);
SDL_Window* g_win = nullptr;
SDL_Renderer* g_ren = nullptr;
SDL_Texture* g_tex = nullptr;

uint64_t now_ms() { return SDL_GetTicks(); }

// ---- paths --------------------------------------------------------------------------------------------
std::string data_root() {
    if (const char* e = std::getenv("NX_DATA_ROOT"))
        if (e[0]) return e;
    return std::string(NX_SOURCE_DIR) + "/private/p4au";
}
std::string game_exe() { return data_root() + "/build/p4au"; }
std::string prepare_script() { return std::string(NX_SOURCE_DIR) + "/games/p4au/tools/prepare_pc.sh"; }
std::string build_script() { return std::string(NX_SOURCE_DIR) + "/games/p4au/tools/build_pc.sh"; }

// users.txt: one "<32 hex uid> <nickname>" per line (users.h). The nickname is everything after the first space.
std::vector<std::string> read_users() {
    std::vector<std::string> out;
    std::ifstream f(data_root() + "/users.txt");
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t sp = line.find(' ');
        if (sp == std::string::npos) continue;
        std::string nick = line.substr(sp + 1);
        if (!nick.empty()) out.push_back(nick);
    }
    return out;
}

// Single-quote a string for a POSIX shell command (paths with spaces are common).
std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

// ---- drawing: a CPU RGBA buffer shown through a streaming texture (as in debug_menu.cpp) -------------------------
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
    return n * dbg::kFontW * scale;
}
void text(int x, int y, const std::string& s, uint32_t c, int scale = 2) {
    int cx = x;
    for (size_t i = 0; i < s.size();) {
        unsigned char ch = (unsigned char)s[i];
        size_t len = utf8_len(ch);
        int code = (ch >= 32 && ch < 127 && len == 1) ? int(ch) : int('?');
        const uint8_t* glyph = dbg::kFont[code];
        for (int row = 0; row < dbg::kFontH; row++) {
            uint8_t bits = glyph[row];
            for (int col = 0; col < dbg::kFontW; col++)
                if (bits & (1u << col)) fill(cx + col * scale, y + row * scale, scale, scale, c);
        }
        cx += dbg::kFontW * scale;
        i += len;
    }
}
std::string fit(const std::string& s, int max_px, int scale) {
    int max_chars = max_px / (dbg::kFontW * scale);
    int n = 0, i = 0;
    for (; i < (int)s.size() && n < max_chars; i += utf8_len((unsigned char)s[i])) n++;
    return s.substr(0, i);
}
void button(int x, int y, int w, int h, const std::string& label, int id, bool accent = false, int scale = 2) {
    fill(x, y, w, h, accent ? kAccent : kPanelHi);
    frame_box(x, y, w, h, accent ? kAccent : kBorder);
    text(x + (w - text_width(label, scale)) / 2, y + (h - dbg::kFontH * scale) / 2, label,
         accent ? 0xFF101014 : kText, scale);
    g.hits.push_back({float(x), float(y), float(w), float(h), id});
}
void tab_button(int x, int y, int w, const std::string& label, bool active, int id) {
    fill(x, y, w, 34, active ? kAccent : kPanel);
    frame_box(x, y, w, 34, active ? kAccent : kBorder);
    std::string shown = fit(label, w - 10, 2);
    text(x + (w - text_width(shown, 2)) / 2, y + 9, shown, active ? 0xFF101014 : kDim, 2);
    g.hits.push_back({float(x), float(y), float(w), 34.0f, id});
}
// An editable text field; `value` is edited in place and `focused` draws the caret.
void field(int x, int y, int w, int h, std::string& value, int id, bool focused) {
    fill(x, y, w, h, kPanel);
    frame_box(x, y, w, h, focused ? kAccent : kBorder);
    std::string shown = fit(value, w - 16, 2);
    text(x + 8, y + (h - dbg::kFontH * 2) / 2, shown, kText, 2);
    if (focused && g.blink) fill(x + 8 + text_width(shown, 2), y + 6, 2, h - 12, kAccent);
    g.hits.push_back({float(x), float(y), float(w), float(h), id});
}
void set_status(const std::string& s, bool ok = true) {
    g.status = s;
    g.status_color = ok ? kGood : kBad;
    g.status_until = now_ms() + 6000;
    g.dirty = true;
}

// ---- the file browser (a modal directory picker; SDL3 has no native file dialog) ---------------------------------
struct FileBrowser {
    bool open = false;
    std::string path;      // current directory
    std::string allowed;   // space-separated extensions ("nsp xci"), empty = every file
    std::string title;
    int target = -1;       // the field HitId a chosen file fills
    std::vector<std::string> names;
    std::vector<char> kind;  // 2 = "..", 1 = directory, 0 = file
    std::vector<char> sel;   // 1 when a file may be chosen
    int scroll = 0;
} fb;

std::string* field_ptr(int id) {
    switch (id) {
        case kHitRelay: return &g.relay;
        case kHitRoom: return &g.room;
        case kHitRelayBind: return &g.relay_bind;
        case kHitRelayPort: return &g.relay_port;
        case kHitRom: return &g.rom;
        case kHitKeys: return &g.keys;
        case kHitTKeys: return &g.tkeys;
        default: return nullptr;
    }
}

bool ext_allowed(const std::string& name, const std::string& allowed) {
    if (allowed.empty()) return true;
    size_t dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    size_t pos = 0;
    while (pos < allowed.size()) {
        size_t sp = allowed.find(' ', pos);
        std::string tok = allowed.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
        if (tok == ext) return true;
        if (sp == std::string::npos) break;
        pos = sp + 1;
    }
    return false;
}

void fb_load() {
    fb.names.clear();
    fb.kind.clear();
    fb.sel.clear();
    fb.scroll = 0;
    if (DIR* d = ::opendir(fb.path.c_str())) {
        std::vector<std::pair<std::string, bool>> entries;  // name, is_dir
        struct dirent* e;
        while ((e = ::readdir(d))) {
            std::string name = e->d_name;
            if (name == "." || name == "..") continue;
            struct stat st;
            bool dir = ::stat((fb.path + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
            entries.push_back({name, dir});
        }
        ::closedir(d);
        // Directories first (so you can navigate), then files; alphabetical within each.
        std::sort(entries.begin(), entries.end(),
                  [](const auto& a, const auto& b) { return a.second != b.second ? a.second : a.first < b.first; });
        for (size_t i = 0; i < entries.size(); i++)
            if (entries[i].second) {
                fb.names.push_back(entries[i].first);
                fb.kind.push_back(1);
                fb.sel.push_back(0);
            }
        for (size_t i = 0; i < entries.size(); i++)
            if (!entries[i].second) {
                fb.names.push_back(entries[i].first);
                fb.kind.push_back(0);
                fb.sel.push_back(ext_allowed(entries[i].first, fb.allowed) ? 1 : 0);
            }
    }
    if (fb.path != "/" && !fb.path.empty()) {
        fb.names.insert(fb.names.begin(), "..");
        fb.kind.insert(fb.kind.begin(), 2);
        fb.sel.insert(fb.sel.begin(), 0);
    }
}

void fb_navigate(const std::string& path) {
    fb.path = path.empty() ? "/" : path;
    // collapse a trailing slash (except the root)
    if (fb.path.size() > 1 && fb.path.back() == '/') fb.path.pop_back();
    fb_load();
}

void fb_open(int target, const char* allowed, const char* title) {
    fb.open = true;
    fb.target = target;
    fb.allowed = allowed;
    fb.title = title;
    std::string start;
    if (std::string* v = field_ptr(target); v && !v->empty()) {
        size_t sp = v->rfind('/');
        start = sp == std::string::npos ? std::string(".") : v->substr(0, sp);
    } else if (const char* home = std::getenv("HOME")) {
        start = home;
    } else {
        start = "/";
    }
    fb_navigate(start);
}

constexpr int kFbW = 720, kFbH = 540, kFbRow = 22;
void fb_draw() {
    int bx = (kW - kFbW) / 2, by = (kH - kFbH) / 2;
    fill(bx, by, kFbW, kFbH, kPanel);
    frame_box(bx, by, kFbW, kFbH, kAccent);
    text(bx + 14, by + 12, fb.title, kAccent, 2);
    text(bx + 14, by + 34, fit(fb.path, kFbW - 28, 1), kDim, 1);
    int list_y = by + 54, list_h = kFbH - 54 - 46, visible = list_h / kFbRow;
    int max_scroll = std::max(0, (int)fb.names.size() - visible);
    fb.scroll = std::clamp(fb.scroll, 0, max_scroll);
    for (int i = 0; i < visible && i + fb.scroll < (int)fb.names.size(); i++) {
        int idx = i + fb.scroll, y = list_y + i * kFbRow;
        uint32_t c = kText;
        if (fb.kind[idx] == 2) c = kDim;
        else if (fb.kind[idx] == 1) c = kAccent;
        else if (!fb.sel[idx]) c = kBorder;
        std::string label = fb.names[idx] + (fb.kind[idx] == 1 ? "/" : "");
        text(bx + 22, y, fit(label, kFbW - 44, 1), c, 1);
        g.hits.push_back({float(bx + 14), float(y - 3), float(kFbW - 28), float(kFbRow), kHitFbEntryBase + idx});
    }
    if ((int)fb.names.size() > visible)
        text(bx + kFbW - 90, by + 34, std::to_string(fb.scroll + 1) + "-" +
                                          std::to_string(std::min((int)fb.names.size(), fb.scroll + visible)) + "/" +
                                          std::to_string(fb.names.size()),
             kDim, 1);
    button(bx + kFbW - 140, by + kFbH - 38, 126, 30, "CANCELAR", kHitFbCancel);
}

// The relay-server controls are defined further down (they need the path and status helpers); the JUGAR tab and the
// click handler use them, so they are declared here.
bool relay_running();
void toggle_relay();

// ---- the JUGAR tab -----------------------------------------------------------------------------------------------
const char* mode_name(Mode m) {
    switch (m) {
        case kModeRelay: return "ONLINE (relay)";
        default: return "SIN RED";
    }
}

void draw_play() {
    text(16, 56, "Modo de juego:", kDim, 1);
    struct { Mode m; const char* label; } modes[] = {{kModeOffline, "SIN RED"}, {kModeRelay, "ONLINE (relay)"}};
    for (int i = 0; i < 2; i++)
        button(16 + i * 232, 72, 220, 40, modes[i].label, kHitModeBase + i, g.mode == modes[i].m);

    if (g.mode == kModeRelay) {
        // The relay server can run right here: choose the interface it listens on (127.0.0.1 for this machine / the
        // local network, or a Tailscale / LAN address for players elsewhere) and the port, then start or stop it.
        text(16, 124, "Servidor relay en este equipo (127.0.0.1 local; IP de Tailscale/LAN para jugadores externos):",
             kDim, 1);
        field(16, 140, 170, 30, g.relay_bind, kHitRelayBind, g.focus == kHitRelayBind);
        field(196, 140, 80, 30, g.relay_port, kHitRelayPort, g.focus == kHitRelayPort);
        bool run = relay_running();
        button(286, 140, 180, 30, run ? "PARAR RELAY" : "INICIAR RELAY", kHitRelayToggle, !run, 1);
        text(16, 176, run ? ("Relay activo en " + g.relay_bind + ":" + g.relay_port) : "Relay detenido",
             run ? kGood : kDim, 1);
        text(16, 194, "Conectar al relay (los dos jugadores usan el mismo relay y la misma sala):", kDim, 1);
        field(16, 210, 250, 30, g.relay, kHitRelay, g.focus == kHitRelay);
        field(276, 210, 180, 30, g.room, kHitRoom, g.focus == kHitRoom);
        text(466, 216, "ip:puerto", kDim, 1);
        text(466, 228, "sala", kDim, 1);
    } else {
        text(16, 132, "Un solo jugador, sin red.", kDim, 1);
    }

    auto users = read_users();
    int uy = 250;
    text(16, uy, "Usuario (cada jugador en red debe usar uno distinto):", kDim, 1);
    uy += 18;
    if (users.empty()) {
        text(16, uy + 6, "users.txt no existe: se usara el usuario por defecto.", kBad, 1);
    } else {
        if (g.sel_user >= (int)users.size()) g.sel_user = 0;
        int cols = 4, cw = 220, ch = 34;
        for (int i = 0; i < (int)users.size() && i < 8; i++) {
            int cx = 16 + (i % cols) * (cw + 6), cy = uy + (i / cols) * (ch + 6);
            button(cx, cy, cw, ch, std::to_string(i + 1) + ". " + fit(users[i], cw - 40, 2), kHitUserBase + i,
                   g.sel_user == i, 1);
        }
    }

    button(16, kH - 96, 300, 52, "JUGAR", kHitPlay, true);
    std::string hint = std::string("Modo: ") + mode_name(g.mode);
    if (!users.empty()) hint += "  |  Usuario: " + users[g.sel_user];
    text(340, kH - 80, hint, kDim, 1);
    text(340, kH - 62, "Si el juego no esta instalado, usalo en la pestana INSTALAR.", kDim, 1);
}

// ---- the keyboard tab (P1 / P2, reuses the keymap module as the F1 menu does) ------------------------------------
void draw_keys() {
    bool p2 = g.keys_p2;
    button(16, 52, 150, 32, "JUGADOR 1", kHitKeysP1, !p2, 1);
    button(176, 52, 150, 32, "JUGADOR 2", kHitKeysP2, p2, 1);
    text(350, 60, p2 ? "Editando keymap2.txt" : "Editando keymap.txt", kDim, 1);

    const int rows = (int(kKeyActionCount) + 1) / 2;
    for (int i = 0; i < int(kKeyActionCount); i++) {
        KeyAction a = KeyAction(i);
        bool capture = g.capture == i;
        int x = (i / rows) ? 470 : 16;
        int y = 96 + (i % rows) * 38;
        fill(x, y, 444, 36, kPanel);
        frame_box(x, y, 444, 36, capture ? kAccent : kBorder);
        text(x + 10, y + 4, key_action_display(a), kText, 2);
        if (capture) {
            text(x + 10, y + 23, "Pulsa la tecla nueva... ESC cancela", kAccent, 1);
        } else {
            auto keys = p2 ? keymap2_keys(a) : keymap_keys(a);
            std::string s;
            for (uint32_t sc : keys) {
                if (!s.empty()) s += ", ";
                s += key_scancode_display(sc);
            }
            if (s.empty()) s = "(sin tecla)";
            text(x + 10, y + 23, fit(s, 300, 1), keys.empty() ? kBad : kDim, 1);
        }
        button(x + 444 - 116, y + 6, 108, 24, "CAMBIAR", (p2 ? kHitActionBase2 : kHitActionBase) + i, capture, 1);
    }

    button(16, kH - 60, 190, 36, p2 ? "P2 POR DEFECTO" : "POR DEFECTO", kHitDefaults);
    button(222, kH - 60, 150, 36, "RECARGAR", kHitReload);
    text(390, kH - 50, "Los cambios se guardan al instante.", kDim, 1);
}

// ---- shared log --------------------------------------------------------------------------------------------
void draw_log(int y, int h) {
    fill(16, y, kW - 32, h, 0xFF0C0C10);
    frame_box(16, y, kW - 32, h, kBorder);
    std::lock_guard lk(g_log_mtx);
    int lines = (h - 12) / 14;
    int start = std::max<size_t>(0, g_log.size() - lines);
    for (size_t i = start; i < g_log.size(); i++) {
        const std::string& s = g_log[i];
        uint32_t c = kDim;
        if (s.find("error") != std::string::npos || s.find("Error") != std::string::npos ||
            s.find("FAILED") != std::string::npos)
            c = kBad;
        else if (s.find("ninja:") == 0 || s.find("Linking") != std::string::npos || s.find("==") == 0)
            c = kGood;
        text(24, y + 6 + int(i - start) * 14, fit(s, kW - 48, 1), c, 1);
    }
    if (g_log.empty()) text(24, y + 6, "(sin registro)", kDim, 1);
}

// ---- the COMPILAR tab --------------------------------------------------------------------------------------------
void draw_build() {
    text(16, 56, "Recompilar el juego (build_pc.sh: cmake + ninja).", kDim, 1);
    text(16, 72, "Usa el codigo ya preparado en private/p4au. Para instalar desde tu copia del juego, usa INSTALAR.",
         kDim, 1);
    button(16, 92, 220, 40, g_building ? "TRABAJANDO..." : "COMPILAR", kHitBuild, !g_building);
    button(250, 92, 180, 40, "VACIAR REGISTRO", kHitBuildClear);
    draw_log(146, kH - 146 - 56);
    if (!g_building && g_build_exit >= 0)
        text(24, kH - 50, g_build_exit == 0 ? "Terminado OK." : "Fallo (codigo " + std::to_string(g_build_exit) + ").",
             g_build_exit == 0 ? kGood : kBad, 1);
}

// ---- the INSTALAR tab --------------------------------------------------------------------------------------------
void draw_install() {
    text(16, 52, "Instalar desde tu copia del juego: eliges la ROM y las keys, y se importa, recompila, traduce los",
         kDim, 1);
    text(16, 66, "shaders y compila. Tarda varios minutos la primera vez.", kDim, 1);

    struct { const char* label; int field_id; int browse_id; std::string* value; } rows[] = {
        {"ROM del juego (.nsp/.xci):", kHitRom, kHitBrowseRom, &g.rom},
        {"prod.keys:", kHitKeys, kHitBrowseKeys, &g.keys},
        {"title.keys (si lo tienes; si no, usa prod.keys):", kHitTKeys, kHitBrowseTKeys, &g.tkeys},
    };
    int y = 92;
    for (auto& r : rows) {
        text(16, y, r.label, kDim, 1);
        field(16, y + 14, kW - 200, 30, *r.value, r.field_id, g.focus == r.field_id);
        button(kW - 172, y + 14, 156, 30, "ELEGIR...", r.browse_id, false, 1);
        y += 50;
    }

    button(16, y, 330, 30, g.skip_import ? "[X] Omitir importacion (solo recompilar)" : "[ ] Omitir importacion",
           kHitSkipImport, false, 1);
    button(16, y + 40, 330, 46, g_building ? "INSTALANDO..." : "PREPARAR E INSTALAR", kHitPrepare, !g_building);
    text(366, y + 8, "Reimporta el juego (~15 GB, ~2.5 min) y recompila.", kDim, 1);
    text(366, y + 24, "Necesita el entorno preparado (venv, .NET, importer).", kDim, 1);
    draw_log(y + 96, kH - (y + 96) - 56);
    if (!g_building && g_build_exit >= 0)
        text(24, kH - 50, g_build_exit == 0 ? "Instalacion terminada OK. Ya puedes jugar." :
                                               "Fallo (codigo " + std::to_string(g_build_exit) + ").",
             g_build_exit == 0 ? kGood : kBad, 1);
}

void build_frame() {
    g.hits.clear();
    fill(0, 0, kW, kH, kBg);
    text(16, 14, "P4AU - LAUNCHER", kAccent, 2);
    text(16, 34, "Persona 4 Arena Ultimax", kDim, 1);

    if (fb.open) {
        fb_draw();
    } else {
        tab_button(400, 14, 120, "JUGAR", g.tab == kTabPlay, kHitTabBase + int(kTabPlay));
        tab_button(528, 14, 120, "TECLADO", g.tab == kTabKeys, kHitTabBase + int(kTabKeys));
        tab_button(656, 14, 130, "COMPILAR", g.tab == kTabBuild, kHitTabBase + int(kTabBuild));
        tab_button(794, 14, 130, "INSTALAR", g.tab == kTabInstall, kHitTabBase + int(kTabInstall));

        if (g.tab == kTabPlay) draw_play();
        else if (g.tab == kTabKeys) draw_keys();
        else if (g.tab == kTabBuild) draw_build();
        else draw_install();
    }

    fill(0, kH - 28, kW, 28, kPanel);
    if (!g.status.empty() && now_ms() < g.status_until)
        text(16, kH - 22, fit(g.status, kW - 32, 1), g.status_color, 1);
    else
        text(16, kH - 22, "JUGAR lanza - INSTALAR prepara desde tu copia - COMPILAR recompila - TECLADO reasigna.",
             kDim, 1);
}

// ---- launching ---------------------------------------------------------------------------------------------------
void launch() {
    if (g_building) {
        set_status("Espera a que termine lo que estas haciendo", false);
        return;
    }
    std::string exe = game_exe();
    if (::access(exe.c_str(), X_OK) != 0) {
        set_status("No encuentro el juego en " + exe + ". Instalalo en la pestana INSTALAR.", false);
        return;
    }
    std::string dr = data_root();
    ::setenv("NX_DATA_ROOT", dr.c_str(), 1);
    auto users = read_users();
    if (!users.empty() && g.sel_user >= 0 && g.sel_user < (int)users.size())
        ::setenv("NX_USER", std::to_string(g.sel_user + 1).c_str(), 1);
    ::setenv("NX_MEM_LIMIT_GB", "10", 1);
    ::setenv("NX_GPU", "discrete", 1);
    ::setenv("NX_FPS_CAP", "60", 1);
    ::setenv("NX_SHOW_FPS", "1", 1);
    ::setenv("NX_HANDHELD", "1", 1);
    ::setenv("NX_LOG", (dr + "/nx.log").c_str(), 1);

    // Clear any netplay vars a previous run may have left, then set only what the chosen mode needs. The direct-LAN
    // modes are gone (the relay covers multiplayer), so NX_NET_HOST / NX_NET_JOIN / NX_NET_PORT are never set here.
    ::unsetenv("NX_NET_HOST");
    ::unsetenv("NX_NET_JOIN");
    ::unsetenv("NX_NET_PORT");
    ::unsetenv("NX_NET_RELAY");
    ::unsetenv("NX_NET_ROOM");
    ::unsetenv("NX_NET_LOBBY");
    if (g.mode == kModeRelay) {
        ::setenv("NX_NET_LOBBY", "1", 1);
        ::setenv("NX_NET_RELAY", g.relay.c_str(), 1);
        ::setenv("NX_NET_ROOM", g.room.c_str(), 1);
    }

    set_status("Lanzando el juego...", true);
    char* argv[] = {const_cast<char*>(exe.c_str()), nullptr};
    ::execv(exe.c_str(), argv);
    set_status(std::string("No se pudo lanzar el juego: ") + std::strerror(errno), false);
}

// ---- the local relay server (netplay_relay) -----------------------------------------------------------------------
// The launcher can start and stop the relay itself, so no second terminal is needed. Its pid is kept in relay.pid so
// a relay left running by an earlier launcher instance can be adopted and stopped too; the relay outlives the launcher
// (it is reparented, not killed) so peers can stay connected while the launcher is closed.
pid_t g_relay_pid = -1;

std::string relay_exe() { return data_root() + "/build/netplay_relay"; }
std::string relay_pidfile() { return data_root() + "/relay.pid"; }

// True while the tracked relay is alive. Reaps it when it is our child and has exited, so it does not linger.
bool relay_running() {
    if (g_relay_pid <= 0) return false;
    int status;
    pid_t r = ::waitpid(g_relay_pid, &status, WNOHANG);
    if (r == g_relay_pid) {
        g_relay_pid = -1;
        return false;
    }
    if (r == 0) return true;  // our child, still running
    // Not our child (adopted from relay.pid): liveness via signal 0.
    if (::kill(g_relay_pid, 0) == 0) return true;
    g_relay_pid = -1;
    return false;
}

// Pick up a relay a previous launcher instance left running, so this one can show and stop it.
void relay_adopt() {
    std::ifstream f(relay_pidfile());
    long pid = 0;
    if (f >> pid && pid > 0) {
        g_relay_pid = (pid_t)pid;
        if (!relay_running()) g_relay_pid = -1;
    }
}

void start_relay() {
    if (relay_running()) {
        set_status("El relay ya esta en marcha (" + g.relay_bind + ":" + g.relay_port + ")", false);
        return;
    }
    std::string exe = relay_exe();
    if (::access(exe.c_str(), X_OK) != 0) {
        set_status("No encuentro el relay en " + exe + ". Compila el proyecto primero.", false);
        return;
    }
    int port = std::atoi(g.relay_port.c_str());
    if (port <= 0 || port > 65535) {
        set_status("Puerto de relay no valido: " + g.relay_port, false);
        return;
    }
    // Build everything the child needs BEFORE fork: between fork and execv the child may only make async-signal-safe
    // calls, and std::string can allocate (another thread could hold the malloc lock at fork time).
    std::string log_path = data_root() + "/relay.log";
    std::string bind_val = g.relay_bind, port_val = g.relay_port;
    char* argv[] = {const_cast<char*>(exe.c_str()),      const_cast<char*>("--bind"),
                    const_cast<char*>(bind_val.c_str()), const_cast<char*>("--port"),
                    const_cast<char*>(port_val.c_str()), const_cast<char*>("--quiet"), nullptr};
    pid_t pid = ::fork();
    if (pid < 0) {
        set_status(std::string("No se pudo iniciar el relay: ") + std::strerror(errno), false);
        return;
    }
    if (pid == 0) {
        // Child: send the relay's output to relay.log, then become it. Only async-signal-safe calls from here.
        int fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            ::dup2(fd, STDOUT_FILENO);
            ::dup2(fd, STDERR_FILENO);
            ::close(fd);
        }
        ::execv(exe.c_str(), argv);
        ::_exit(127);
    }
    g_relay_pid = pid;
    {
        std::ofstream pf(relay_pidfile());
        if (pf) pf << pid;
    }
    set_status("Relay iniciado en " + g.relay_bind + ":" + g.relay_port + " (log: relay.log)", true);
    g.dirty = true;
}

void stop_relay() {
    if (g_relay_pid <= 0 || !relay_running()) {
        set_status("El relay no esta en marcha", false);
        ::remove(relay_pidfile().c_str());
        g_relay_pid = -1;
        return;
    }
    ::kill(g_relay_pid, SIGTERM);  // the relay exits on SIGTERM
    g_relay_pid = -1;
    ::remove(relay_pidfile().c_str());
    set_status("Relay detenido", true);
    g.dirty = true;
}

void toggle_relay() {
    if (relay_running()) stop_relay();
    else start_relay();
}

// ---- running a shell command in the background, streaming it into the log ---------------------------------------
void run_command(const std::string& cmdline, const std::vector<std::string>& lines) {
    g_building = true;
    g_build_exit = -1;
    {
        std::lock_guard lk(g_log_mtx);
        g_log.clear();
        for (const std::string& s : lines) g_log.push_back(s);
    }
    std::thread([cmdline]() {
        FILE* pipe = ::popen(cmdline.c_str(), "r");
        if (!pipe) {
            std::lock_guard lk(g_log_mtx);
            g_log.push_back("popen fallo");
            g_building = false;
            g_build_exit = -1;
            return;
        }
        char buf[4096];
        std::string partial;
        auto flush_line = [&]() {
            if (partial.empty()) return;
            std::lock_guard lk(g_log_mtx);
            g_log.push_back(partial);
            if (g_log.size() > 10000) g_log.erase(g_log.begin(), g_log.begin() + 2000);
            partial.clear();
        };
        while (::fgets(buf, sizeof buf, pipe)) {
            partial += buf;
            if (!partial.empty() && partial.back() == '\n') {
                partial.pop_back();
                flush_line();
            }
            if (partial.size() > 4000) flush_line();
        }
        flush_line();
        int status = ::pclose(pipe);
        g_build_exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        g_building = false;
    }).detach();
}

void start_build() {
    if (g_building) return;
    std::string script = build_script();
    if (::access(script.c_str(), R_OK) != 0) {
        set_status("No encuentro " + script, false);
        return;
    }
    std::string gen_dir = data_root() + "/gen/main";
    if (::access(gen_dir.c_str(), F_OK) != 0) {
        set_status("El juego no esta preparado (falta " + gen_dir + "). Usa INSTALAR.", false);
        return;
    }
    set_status("Compilando... (puede tardar varios minutos)", true);
    run_command("bash " + shell_quote(script) + " 2>&1", {"$ bash build_pc.sh"});
}

void start_prepare() {
    if (g_building) return;
    if (g.rom.empty()) { set_status("Falta la ROM del juego", false); return; }
    if (g.keys.empty()) { set_status("Faltan las keys (prod.keys)", false); return; }
    std::string tkeys = g.tkeys.empty() ? g.keys : g.tkeys;  // title.keys often lives in prod.keys
    for (auto [p, what] : {std::pair(g.rom, "ROM"), std::pair(g.keys, "prod.keys"), std::pair(tkeys, "title.keys")})
        if (::access(p.c_str(), R_OK) != 0) {
            set_status(std::string("No encuentro ") + what + ": " + p, false);
            return;
        }
    std::string script = prepare_script();
    if (::access(script.c_str(), R_OK) != 0) {
        set_status("No encuentro " + script, false);
        return;
    }
    std::string cmd = "bash " + shell_quote(script) + " " + shell_quote(g.keys) + " " + shell_quote(tkeys) + " " +
                      shell_quote(g.rom) + (g.skip_import ? " --skip-import" : "") + " && bash " +
                      shell_quote(build_script());
    std::vector<std::string> lines = {
        std::string("$ bash prepare_pc.sh <keys> <title.keys> <rom>") + (g.skip_import ? " --skip-import" : "") +
        " && bash build_pc.sh"};
    // Warn (but carry on) when the one-time setup that prepare_pc.sh needs is missing.
    std::string venv = std::string(NX_SOURCE_DIR) + "/private/venv/bin/python";
    std::string dotnet = std::string(NX_SOURCE_DIR) + "/private/third_party/dotnet/dotnet";
    if (::access(venv.c_str(), X_OK) != 0)
        lines.push_back("Aviso: falta private/venv (ejecuta tools/setup_android_linux.sh).");
    if (::access(dotnet.c_str(), X_OK) != 0)
        lines.push_back("Aviso: falta private/third_party/dotnet (ejecuta tools/setup_android_linux.sh).");
    set_status("Preparando e instalando... (varios minutos la primera vez)", true);
    // Wrap the whole chain so prepare_pc.sh's stderr is captured too, not just build_pc.sh's.
    run_command("(" + cmd + ") 2>&1", lines);
}

// ---- keymap helpers -----------------------------------------------------------------------------------------------
void ensure_keymap() {
    std::string dr = data_root();
    if (keymap_entries().empty()) {
        keymap_reset_defaults();
        keymap_load(dr + "/keymap.txt");
    }
    if (keymap2_entries().empty()) {
        keymap2_reset_defaults();
        keymap2_load(dr + "/keymap2.txt");
    }
}
std::string keymap_path(bool p2) { return data_root() + (p2 ? "/keymap2.txt" : "/keymap.txt"); }
void save_keymap(bool p2) {
    bool ok = p2 ? keymap2_save(keymap_path(true)) : keymap_save(keymap_path(false));
    set_status(ok ? (p2 ? "keymap2.txt guardado" : "keymap.txt guardado") : "ERROR: no se pudo escribir el keymap", ok);
}

// ---- input -------------------------------------------------------------------------------------------------------
void text_input(const char* s) {
    if (!s || g.focus < 0) return;
    std::string* target = field_ptr(g.focus);
    if (!target) return;
    size_t cap = (g.focus == kHitRoom) ? 31 : 256;
    for (size_t i = 0; s[i];) {
        size_t len = utf8_len((unsigned char)s[i]);
        if ((unsigned char)s[i] >= 32 && (unsigned char)s[i] < 127 && target->size() + len <= cap)
            target->append(s + i, len);
        i += len;
    }
    g.dirty = true;
}

void key_down(uint32_t scancode, bool repeat) {
    if (fb.open) {
        if (scancode == SDL_SCANCODE_ESCAPE) fb.open = false;
        return;
    }
    if (g.capture >= 0) {
        if (scancode == SDL_SCANCODE_ESCAPE) {
            g.capture = -1;
            set_status("Asignacion cancelada", true);
            return;
        }
        if (repeat || scancode == SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) return;
        KeyAction a = KeyAction(g.capture);
        if (g.keys_p2) keymap2_assign(a, scancode);
        else keymap_assign(a, scancode);
        save_keymap(g.keys_p2);
        set_status(std::string(key_action_display(a)) + " -> " + key_scancode_display(scancode), true);
        g.capture = -1;
        return;
    }
    if (g.focus >= 0) {
        if (scancode == SDL_SCANCODE_BACKSPACE) {
            if (std::string* t = field_ptr(g.focus); t && !t->empty()) t->pop_back();
            g.dirty = true;
        } else if (scancode == SDL_SCANCODE_RETURN || scancode == SDL_SCANCODE_ESCAPE) {
            g.focus = -1;
        }
    }
}

void fb_activate(int idx) {
    if (idx < 0 || idx >= (int)fb.names.size()) return;
    if (fb.kind[idx] == 2) {  // ".."
        size_t sp = fb.path.rfind('/');
        fb_navigate(sp == std::string::npos || sp == 0 ? "/" : fb.path.substr(0, sp));
        g.dirty = true;
        return;
    }
    if (fb.kind[idx] == 1) {  // directory
        fb_navigate(fb.path == "/" ? "/" + fb.names[idx] : fb.path + "/" + fb.names[idx]);
        g.dirty = true;
        return;
    }
    if (!fb.sel[idx]) return;  // a file the filter does not want
    if (std::string* t = field_ptr(fb.target)) {
        *t = fb.path == "/" ? "/" + fb.names[idx] : fb.path + "/" + fb.names[idx];
        g.focus = -1;
    }
    fb.open = false;
    set_status("Archivo elegido", true);
}

void activate(int id) {
    if (id == kHitFbCancel) { fb.open = false; g.dirty = true; return; }
    if (id >= kHitFbEntryBase) { fb_activate(id - kHitFbEntryBase); return; }
    if (id >= kHitTabBase && id < kHitTabBase + 4) {
        g.tab = Tab(id - kHitTabBase);
        g.capture = -1;
        g.focus = -1;
        g.dirty = true;
        return;
    }
    if (id >= kHitModeBase && id < kHitModeBase + 2) {
        g.mode = Mode(id - kHitModeBase);
        g.focus = -1;
        g.dirty = true;
        return;
    }
    if (id == kHitPlay) { launch(); return; }
    if (id == kHitBuild) { start_build(); return; }
    if (id == kHitPrepare) { start_prepare(); return; }
    if (id == kHitBuildClear) {
        std::lock_guard lk(g_log_mtx);
        g_log.clear();
        g.dirty = true;
        return;
    }
    if (id == kHitSkipImport) { g.skip_import = !g.skip_import; g.dirty = true; return; }
    if (id == kHitBrowseRom) { fb_open(kHitRom, "nsp xci", "Elegir la ROM del juego"); g.dirty = true; return; }
    if (id == kHitBrowseKeys) { fb_open(kHitKeys, "", "Elegir prod.keys"); g.dirty = true; return; }
    if (id == kHitBrowseTKeys) { fb_open(kHitTKeys, "", "Elegir title.keys"); g.dirty = true; return; }
    if (id >= kHitUserBase && id < kHitUserBase + 8) {
        g.sel_user = id - kHitUserBase;
        g.dirty = true;
        return;
    }
    if (id == kHitKeysP1) { g.keys_p2 = false; g.capture = -1; g.dirty = true; return; }
    if (id == kHitKeysP2) { g.keys_p2 = true; g.capture = -1; g.dirty = true; return; }
    if (id == kHitRelayToggle) { toggle_relay(); return; }
    if (id == kHitRelay || id == kHitRoom || id == kHitRelayBind || id == kHitRelayPort || id == kHitRom ||
        id == kHitKeys || id == kHitTKeys) {
        g.focus = id;
        g.dirty = true;
        return;
    }
    if (id == kHitDefaults) {
        if (g.keys_p2) keymap2_reset_defaults();
        else keymap_reset_defaults();
        save_keymap(g.keys_p2);
        return;
    }
    if (id == kHitReload) {
        if (g.keys_p2) { keymap2_reset_defaults(); keymap2_load(keymap_path(true)); }
        else { keymap_reset_defaults(); keymap_load(keymap_path(false)); }
        set_status("Keymap recargado", true);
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

// ---- main loop ---------------------------------------------------------------------------------------------------
void present() {
    build_frame();
    if (g_ren && g_tex) {
        SDL_UpdateTexture(g_tex, nullptr, g_px.data(), kW * 4);
        SDL_RenderClear(g_ren);
        SDL_RenderTexture(g_ren, g_tex, nullptr, nullptr);
        SDL_RenderPresent(g_ren);
    }
}

}  // namespace

int main(int argc, char** argv) {
    ensure_keymap();
    relay_adopt();  // show/allow stopping a relay a previous launcher instance left running
    // Diagnostic (no window): start the relay, check the process comes up, stop it. Verifies the launcher can really
    // run netplay_relay. Exits 0 when it started and stopped cleanly.
    if (argc >= 2 && std::strcmp(argv[1], "--relay-selftest") == 0) {
        g.relay_bind = "127.0.0.1";
        g.relay_port = "27097";
        start_relay();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));  // let it exec and settle
        bool up = relay_running();
        std::printf("relay started: %s (pid %d)\n", up ? "si" : "NO", (int)g_relay_pid);
        stop_relay();
        bool still = relay_running();
        std::printf("relay stopped: %s\n", still ? "NO" : "si");
        return (up && !still) ? 0 : 1;
    }
    // Headless layout check (like the debug menu's NX_DEBUG_MENU_DUMP): NX_LAUNCHER_DUMP=<dir> renders every tab to
    // a PPM and exits, with no window and no SDL, so the layout can be checked without a screen.
    if (const char* dir = std::getenv("NX_LAUNCHER_DUMP")) {
        auto dump = [&](const std::string& name) {
            std::string path = std::string(dir) + "/" + name;
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
                for (uint32_t c : g_px) {
                    uint8_t rgb[3] = {uint8_t((c >> 16) & 0xFF), uint8_t((c >> 8) & 0xFF), uint8_t(c & 0xFF)};
                    std::fwrite(rgb, 1, 3, f);
                }
                std::fclose(f);
            }
        };
        for (int tab = 0; tab < 4; tab++) {
            g.tab = Tab(tab);
            build_frame();
            dump("launcher_tab" + std::to_string(tab) + ".ppm");
        }
        // The JUGAR tab in relay mode (the relay-server controls), as its own artifact.
        g.tab = kTabPlay;
        g.mode = kModeRelay;
        build_frame();
        dump("launcher_tab0_relay.ppm");
        g.mode = kModeOffline;
        // The file picker, opened over the repository root with the ROM filter, so its layout can be checked too.
        fb.open = true;
        fb.target = kHitRom;
        fb.allowed = "nsp xci";
        fb.title = "Elegir la ROM del juego";
        fb_navigate(NX_SOURCE_DIR);
        build_frame();
        dump("launcher_filebrowser.ppm");
        fb.open = false;
        return 0;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    g_win = SDL_CreateWindow("P4AU - Launcher", kW, kH, SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!g_win) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable))
        SDL_SetWindowPosition(g_win, usable.x + (usable.w - kW) / 2, usable.y + (usable.h - kH) / 2);
    g_ren = SDL_CreateRenderer(g_win, nullptr);
    g_tex = g_ren ? SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, kW, kH) : nullptr;
    if (g_tex) SDL_SetTextureScaleMode(g_tex, SDL_SCALEMODE_NEAREST);
    SDL_StartTextInput(g_win);

    uint64_t last = 0;
    bool running = true;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    running = false;
                    break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    if (e.button.button == SDL_BUTTON_LEFT) click(e.button.x, e.button.y);
                    break;
                case SDL_EVENT_MOUSE_WHEEL:
                    if (fb.open) {
                        fb.scroll -= (e.wheel.y > 0) ? 1 : -1;
                        g.dirty = true;
                    }
                    break;
                case SDL_EVENT_KEY_DOWN:
                    key_down(e.key.scancode, e.key.repeat);
                    break;
                case SDL_EVENT_TEXT_INPUT:
                    text_input(e.text.text);
                    break;
                default:
                    break;
            }
        }
        uint64_t t = now_ms();
        bool blink = ((t / 500) & 1) != 0;
        if (blink != g.blink) {
            g.blink = blink;
            g.dirty = true;
        }
        bool building_now;
        {
            std::lock_guard lk(g_log_mtx);
            building_now = g_building;
        }
        if (g.dirty || building_now || t - last >= 100) {
            present();
            last = t;
            g.dirty = false;
        }
        SDL_Delay(2);
    }

    SDL_StopTextInput(g_win);
    if (g_tex) SDL_DestroyTexture(g_tex);
    if (g_ren) SDL_DestroyRenderer(g_ren);
    if (g_win) SDL_DestroyWindow(g_win);
    SDL_Quit();
    return 0;
}