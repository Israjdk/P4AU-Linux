// In-game pre-boot netplay lobby. See lobby.h. Linux only: an SDL window (same immediate-mode style as the F1
// debug menu) run on the main thread before the game thread, so the player picks a room before the guest boots.
#include "lobby.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <SDL3/SDL.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include "debug_font.h"
#include "relay_proto.h"

namespace nx::netplay {

namespace {

using namespace nx::relay;

constexpr int kW = 760, kH = 560;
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
    kHitRelayField = 1,
    kHitRefresh = 2,
    kHitRoomField = 3,
    kHitCreate = 4,
    kHitJoin = 5,
    kHitQuit = 6,
    kHitRoomBase = 100,
};

struct Hit {
    float x, y, w, h;
    int id;
};

struct State {
    bool done = false;
    bool quit = false;
    bool blink = false;
    int focus = 0;  // 0 = relay field, 1 = room field
    std::string relay_addr;
    std::string room_name;
    std::vector<RoomInfo> rooms;
    bool rooms_valid = false;
    int selected = -1;
    std::string status;
    uint32_t status_color = kGood;
    std::vector<Hit> hits;
} g;

std::vector<uint32_t> g_px(size_t(kW) * kH);

// ---- drawing (same immediate-mode style as the F1 debug menu) ------------------------------------------------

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
    int n = 0;
    size_t i = 0;
    for (; i < s.size() && n < max_chars; i += utf8_len((unsigned char)s[i])) n++;
    return s.substr(0, i);
}

void button(int x, int y, int w, int h, const std::string& label, int id, bool accent = false, int scale = 2) {
    fill(x, y, w, h, accent ? kAccent : kPanelHi);
    frame_box(x, y, w, h, accent ? kAccent : kBorder);
    text(x + (w - text_width(label, scale)) / 2, y + (h - dbg::kFontH * scale) / 2, label,
         accent ? 0xFF101014 : kText, scale);
    g.hits.push_back({float(x), float(y), float(w), float(h), id});
}

// An editable text field. `value` is edited in place; `focus` draws the caret.
void field(int x, int y, int w, int h, std::string& value, int id, bool focus) {
    fill(x, y, w, h, kPanel);
    frame_box(x, y, w, h, focus ? kAccent : kBorder);
    std::string shown = fit(value, w - 16, 2);
    text(x + 8, y + (h - dbg::kFontH * 2) / 2, shown, kText, 2);
    if (focus && g.blink) {
        int cx = x + 8 + text_width(shown, 2);
        fill(cx, y + 6, 2, h - 12, kText);
    }
    g.hits.push_back({float(x), float(y), float(w), float(h), id});
}

std::string room_status(const RoomInfo& r) {
    if (r.paired) return "en partida";
    if (r.has_host && r.has_client) return "2/2";
    if (r.has_host) return r.active ? "1/2 - esperando" : "1/2 - inactiva";
    return "?";
}

void set_status(const std::string& s, bool ok = true) {
    g.status = s;
    g.status_color = ok ? kGood : kBad;
}

// ---- relay query (read-only: list rooms; never registers, so it cannot affect pairing) ------------------------

int g_sock = -1;
uint64_t g_last_list_ms = 0;
uint64_t g_list_started_ms = 0;
bool g_list_pending = false;
constexpr uint64_t kListTimeoutMs = 5000;  // give up on the room list after this long

bool parse_ip_port(const std::string& s, sockaddr_in& out) {
    char buf[64];
    if (s.size() + 1 > sizeof buf) return false;
    std::memcpy(buf, s.c_str(), s.size() + 1);
    char* colon = std::strrchr(buf, ':');
    if (!colon) return false;
    *colon = 0;
    int port = std::atoi(colon + 1);
    if (port <= 0 || port > 65535) return false;
    if (inet_pton(AF_INET, buf, &out.sin_addr) != 1) return false;
    out.sin_family = AF_INET;
    out.sin_port = htons((uint16_t)port);
    return true;
}

void relay_open() {
    if (g_sock >= 0) return;
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock < 0) g_sock = -1;
}

void relay_close() {
    if (g_sock >= 0) {
        close(g_sock);
        g_sock = -1;
    }
}

void relay_list() {
    sockaddr_in relay{};
    if (!parse_ip_port(g.relay_addr, relay)) {
        set_status("Direccion de relay no valida (ip:puerto)", false);
        return;
    }
    relay_open();
    if (g_sock < 0) {
        set_status("No se pudo crear el socket", false);
        return;
    }
    RegHostMsg req{};  // any control msg layout works; only the header's type matters for kListRooms
    req.hdr.magic = kRelayMagic;
    req.hdr.type = kListRooms;
    req.hdr.seq = 1;
    sendto(g_sock, &req, sizeof req.hdr, 0, (const sockaddr*)&relay, sizeof relay);
    g_list_pending = true;
    g.rooms_valid = false;
    g.selected = -1;
    g_last_list_ms = SDL_GetTicks();
    g_list_started_ms = g_last_list_ms;
    set_status("Consultando salas...");
}

void relay_poll() {
    if (g_sock < 0) return;
    // Give up (and say so) if the relay never answers, instead of resending forever.
    if (g_list_pending && SDL_GetTicks() - g_list_started_ms > kListTimeoutMs) {
        g_list_pending = false;
        set_status("El relay no responde. ¿Está activo en " + g.relay_addr + "?", false);
        return;
    }
    // Re-send the list request while waiting (a UDP datagram can be lost), up to a few times.
    if (g_list_pending && SDL_GetTicks() - g_last_list_ms > 700) {
        g_last_list_ms = SDL_GetTicks();
        sockaddr_in relay{};
        if (parse_ip_port(g.relay_addr, relay)) {
            RegHostMsg req{};
            req.hdr.magic = kRelayMagic;
            req.hdr.type = kListRooms;
            req.hdr.seq = 1;
            sendto(g_sock, &req, sizeof req.hdr, 0, (const sockaddr*)&relay, sizeof relay);
        }
    }
    pollfd pfd{g_sock, POLLIN, 0};
    if (poll(&pfd, 1, 0) <= 0) return;
    char buf[2048];
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(g_sock, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
    if (n <= 0) return;
    RelayHdr hdr;
    if (!relay_decode_hdr(buf, (size_t)n, hdr)) return;
    if (hdr.type != kRoomList) return;
    RoomListMsg list;
    if (!relay_decode(buf, (size_t)n, list)) return;
    g.rooms.assign(list.rooms, list.rooms + list.count);
    g.rooms_valid = true;
    g_list_pending = false;
    // Keep the selection if that room is still there.
    if (g.selected >= 0 && g.selected >= (int)g.rooms.size()) g.selected = -1;
    set_status(g.rooms.empty() ? "No hay salas. Crea una con CREAR SALA (HOST)."
                               : (std::to_string(g.rooms.size()) + " sala(s). Elige una o escribe un nombre."));
}

// ---- frame -----------------------------------------------------------------------------------------------------

void build_frame() {
    g.hits.clear();
    fill(0, 0, kW, kH, kBg);
    text(16, 14, "P4AU - SALAS DE NETPLAY", kAccent, 2);
    text(16, 36, "Elige una sala antes de arrancar. El juego se conecta al relay con esta sala.", kDim, 1);

    // Relay address.
    text(16, 60, "Relay (ip:puerto):", kDim, 1);
    field(16, 74, 380, 30, g.relay_addr, kHitRelayField, g.focus == 0);
    button(410, 74, 160, 30, "ACTUALIZAR", kHitRefresh);

    // Room list.
    text(16, 116, "Salas:", kDim, 1);
    int y = 132;
    if (!g.rooms.empty()) {
        for (int i = 0; i < (int)g.rooms.size() && y < 380; i++) {
            const RoomInfo& r = g.rooms[i];
            bool sel = (i == g.selected);
            fill(16, y, kW - 32, 28, sel ? kPanelHi : kPanel);
            frame_box(16, y, kW - 32, 28, sel ? kAccent : kBorder);
            std::string label = std::string(r.name) + "    " + room_status(r);
            text(26, y + 7, fit(label, kW - 60, 1), sel ? kAccent : kText, 1);
            g.hits.push_back({16, float(y), float(kW - 32), 28, kHitRoomBase + i});
            y += 32;
        }
    } else {
        text(26, 138, g.rooms_valid ? "No hay salas. Pulsa CREAR SALA (HOST) para abrir una."
                                    : "Pulsa ACTUALIZAR para listar salas, o ESCRIBE UN NOMBRE y crea/unete.",
             kDim, 1);
    }

    // Room name + actions.
    text(16, 400, "Nombre de sala:", kDim, 1);
    field(16, 414, 380, 30, g.room_name, kHitRoomField, g.focus == 1);
    button(16, 470, 235, 42, "CREAR SALA (HOST)", kHitCreate, true);
    button(265, 470, 235, 42, "UNIRSE (CLIENT)", kHitJoin);
    button(kW - 130, 470, 114, 34, "SALIR", kHitQuit);

    // Status.
    fill(0, kH - 34, kW, 34, kPanel);
    text(16, kH - 26, fit(g.status, kW - 32, 1), g.status_color, 1);
}

// ---- input -----------------------------------------------------------------------------------------------------

// Validate and commit the choice: set the NX_NET_* variables netplay::start() reads, and close the lobby.
void choose(bool host) {
    if (g.relay_addr.empty()) {
        set_status("Falta la direccion del relay", false);
        return;
    }
    if (g.room_name.empty()) {
        set_status("Falta el nombre de sala", false);
        return;
    }
    setenv("NX_NET_RELAY", g.relay_addr.c_str(), 1);
    setenv("NX_NET_ROOM", g.room_name.c_str(), 1);
    if (host) {
        setenv("NX_NET_HOST", "1", 1);
        unsetenv("NX_NET_JOIN");
    } else {
        setenv("NX_NET_JOIN", "1", 1);
        unsetenv("NX_NET_HOST");
    }
    unsetenv("NX_NET_PORT");  // the P2P port is irrelevant through the relay
    nx::log("lobby: chose %s room '%s' via relay %s — booting", host ? "HOST" : "CLIENT", g.room_name.c_str(),
            g.relay_addr.c_str());
    g.done = true;
}

void click(float mx, float my) {
    for (auto it = g.hits.rbegin(); it != g.hits.rend(); ++it) {
        if (mx < it->x || mx >= it->x + it->w || my < it->y || my >= it->y + it->h) continue;
        int id = it->id;
        if (id == kHitRelayField) {
            g.focus = 0;
        } else if (id == kHitRoomField) {
            g.focus = 1;
        } else if (id == kHitRefresh) {
            relay_list();
        } else if (id >= kHitRoomBase) {
            int i = id - kHitRoomBase;
            if (i >= 0 && i < (int)g.rooms.size()) {
                g.selected = i;
                g.room_name = g.rooms[i].name;
                g.focus = 1;
                set_status("Sala '" + g.room_name + "' seleccionada. UNIRSE para entrar o CREAR para anfitrion.");
            }
        } else if (id == kHitCreate) {
            choose(true);
        } else if (id == kHitJoin) {
            choose(false);
        } else if (id == kHitQuit) {
            g.quit = true;
        }
        return;
    }
}

void text_input(const char* s) {
    if (!s) return;
    std::string& target = (g.focus == 0) ? g.relay_addr : g.room_name;
    size_t cap = (g.focus == 0) ? 60 : 31;
    for (size_t i = 0; s[i];) {
        size_t len = utf8_len((unsigned char)s[i]);
        if ((unsigned char)s[i] >= 32 && (unsigned char)s[i] < 127 && target.size() + len <= cap)
            target.append(s + i, len);
        i += len;
    }
}

void key_down(uint32_t scancode, bool repeat) {
    if (repeat) return;
    std::string& target = (g.focus == 0) ? g.relay_addr : g.room_name;
    if (scancode == SDL_SCANCODE_ESCAPE) {
        g.quit = true;
    } else if (scancode == SDL_SCANCODE_TAB) {
        g.focus = 1 - g.focus;
    } else if (scancode == SDL_SCANCODE_BACKSPACE) {
        if (!target.empty()) target.pop_back();
    } else if (scancode == SDL_SCANCODE_RETURN) {
        choose(false);  // Enter joins the typed/selected room (the common case)
    }
}

}  // namespace

bool lobby_requested() {
    const char* e = std::getenv("NX_NET_LOBBY");
    return e && e[0] == '1';
}

bool run() {
    const char* relay_env = std::getenv("NX_NET_RELAY");
    g.relay_addr = (relay_env && relay_env[0]) ? relay_env : "127.0.0.1:27016";
    const char* room_env = std::getenv("NX_NET_ROOM");
    g.room_name = (room_env && room_env[0]) ? room_env : "p4au";
    set_status("Pulsa ACTUALIZAR para listar salas, o escribe un nombre y crea/unete.");
    nx::log("lobby: opening (relay default %s, room default %s)", g.relay_addr.c_str(), g.room_name.c_str());

    SDL_Window* win = SDL_CreateWindow("P4AU - Salas de netplay", kW, kH, 0);
    if (!win) {
        nx::log("lobby: SDL_CreateWindow failed (%s) — skipping the lobby, booting as configured", SDL_GetError());
        return true;  // no window: skip the lobby, boot as configured (or offline)
    }
    nx::log("lobby: window up");
    SDL_Renderer* ren = SDL_CreateRenderer(win, nullptr);
    SDL_Texture* tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, kW, kH)
                           : nullptr;
    if (tex) SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST);
    SDL_StartTextInput(win);
    relay_open();

    uint64_t last = 0;
    bool dirty = true;
    while (!g.done && !g.quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
                case SDL_EVENT_QUIT:
                    g.quit = true;
                    break;
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    g.quit = true;
                    break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    if (e.button.button == SDL_BUTTON_LEFT) click(e.button.x, e.button.y);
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
            if (g.done || g.quit) break;
        }
        relay_poll();
        uint64_t t = SDL_GetTicks();
        bool blink = ((t / 500) & 1) != 0;
        if (blink != g.blink) {
            g.blink = blink;
            dirty = true;
        }
        if (dirty || t - last >= 33) {
            build_frame();
            if (ren && tex) {
                SDL_UpdateTexture(tex, nullptr, g_px.data(), kW * 4);
                SDL_RenderClear(ren);
                SDL_RenderTexture(ren, tex, nullptr, nullptr);
                SDL_RenderPresent(ren);
            }
            last = t;
            dirty = false;
        }
        SDL_Delay(2);
    }

    relay_close();
    SDL_StopTextInput(win);
    if (tex) SDL_DestroyTexture(tex);
    if (ren) SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    nx::log("lobby: closed (%s)", g.quit ? "user quit" : "room chosen");
    return !g.quit;
}

}  // namespace nx::netplay

#else  // no lobby on the other hosts yet

namespace nx::netplay {
bool lobby_requested() { return false; }
bool run() { return true; }
}  // namespace nx::netplay

#endif