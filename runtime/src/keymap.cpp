#include "keymap.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#include "platform.h"  // kA..kDown, kStickMax

namespace nx {

using namespace plat;  // kA..kDown, kStickMax

namespace {

struct ScName {
    uint32_t sc;
    const char* name;     // keymap.txt
    const char* display;  // the menu
};

// The keys worth showing in the menu (the rest can still be bound by hand: the file takes any scancode name below).
const ScName kScNames[] = {
    {4, "A", "A"}, {5, "B", "B"}, {6, "C", "C"}, {7, "D", "D"}, {8, "E", "E"}, {9, "F", "F"}, {10, "G", "G"},
    {11, "H", "H"}, {12, "I", "I"}, {13, "J", "J"}, {14, "K", "K"}, {15, "L", "L"}, {16, "M", "M"}, {17, "N", "N"},
    {18, "O", "O"}, {19, "P", "P"}, {20, "Q", "Q"}, {21, "R", "R"}, {22, "S", "S"}, {23, "T", "T"}, {24, "U", "U"},
    {25, "V", "V"}, {26, "W", "W"}, {27, "X", "X"}, {28, "Y", "Y"}, {29, "Z", "Z"},
    {30, "1", "1"}, {31, "2", "2"}, {32, "3", "3"}, {33, "4", "4"}, {34, "5", "5"}, {35, "6", "6"},
    {36, "7", "7"}, {37, "8", "8"}, {38, "9", "9"}, {39, "0", "0"},
    {40, "RETURN", "Enter"}, {41, "ESCAPE", "Esc"}, {42, "BACKSPACE", "Backspace"}, {43, "TAB", "Tab"},
    {44, "SPACE", "Space"}, {45, "MINUS", "-"}, {46, "EQUALS", "="}, {47, "LBRACKET", "["},
    {48, "RBRACKET", "]"}, {49, "BACKSLASH", "\\"}, {51, "SEMICOLON", ";"}, {52, "APOSTROPHE", "'"},
    {53, "GRAVE", "`"}, {54, "COMMA", ","}, {55, "PERIOD", "."}, {56, "SLASH", "/"}, {57, "CAPSLOCK", "Caps Lock"},
    {58, "F1", "F1"}, {59, "F2", "F2"}, {60, "F3", "F3"}, {61, "F4", "F4"}, {62, "F5", "F5"}, {63, "F6", "F6"},
    {64, "F7", "F7"}, {65, "F8", "F8"}, {66, "F9", "F9"}, {67, "F10", "F10"}, {68, "F11", "F11"}, {69, "F12", "F12"},
    {70, "PRINTSCREEN", "Print Screen"}, {71, "SCROLLLOCK", "Scroll Lock"}, {72, "PAUSE", "Pause"},
    {73, "INSERT", "Insert"}, {74, "HOME", "Home"}, {75, "PAGEUP", "Page Up"}, {76, "DELETE", "Delete"},
    {77, "END", "End"}, {78, "PAGEDOWN", "Page Down"},
    {79, "RIGHT", "Right"}, {80, "LEFT", "Left"}, {81, "DOWN", "Down"}, {82, "UP", "Up"},
    {83, "NUMLOCK", "Num Lock"}, {84, "KP_DIVIDE", "Keypad /"}, {85, "KP_MULTIPLY", "Keypad *"},
    {86, "KP_MINUS", "Keypad -"}, {87, "KP_PLUS", "Keypad +"}, {88, "KP_ENTER", "Keypad Enter"},
    {89, "KP_1", "Keypad 1"}, {90, "KP_2", "Keypad 2"}, {91, "KP_3", "Keypad 3"}, {92, "KP_4", "Keypad 4"},
    {93, "KP_5", "Keypad 5"}, {94, "KP_6", "Keypad 6"}, {95, "KP_7", "Keypad 7"}, {96, "KP_8", "Keypad 8"},
    {97, "KP_9", "Keypad 9"}, {98, "KP_0", "Keypad 0"}, {99, "KP_PERIOD", "Keypad ."}, {103, "KP_EQUALS", "Keypad ="},
    {100, "NONUSBACKSLASH", "\\ (non-US)"}, {118, "MENU", "Menu"},
    {224, "LCTRL", "Left Ctrl"}, {225, "LSHIFT", "Left Shift"}, {226, "LALT", "Left Alt"}, {227, "LGUI", "Left Super"},
    {228, "RCTRL", "Right Ctrl"}, {229, "RSHIFT", "Right Shift"}, {230, "RALT", "Right Alt"}, {231, "RGUI", "Right Super"},
};

const ScName* find_sc(uint32_t sc) {
    for (const ScName& n : kScNames)
        if (n.sc == sc) return &n;
    return nullptr;
}

struct ActionInfo {
    KeyAction a;
    const char* name;
    const char* display;
};

const ActionInfo kActions[] = {
    {KeyAction::A, "A", "A"}, {KeyAction::B, "B", "B"}, {KeyAction::X, "X", "X"}, {KeyAction::Y, "Y", "Y"},
    {KeyAction::L, "L", "L"}, {KeyAction::R, "R", "R"}, {KeyAction::ZL, "ZL", "ZL"}, {KeyAction::ZR, "ZR", "ZR"},
    {KeyAction::Plus, "PLUS", "+"}, {KeyAction::Minus, "MINUS", "-"},
    {KeyAction::Left, "LEFT", "Left"}, {KeyAction::Up, "UP", "Up"}, {KeyAction::Right, "RIGHT", "Right"},
    {KeyAction::Down, "DOWN", "Down"},
    {KeyAction::StickLeft, "STICK_LEFT", "Stick Left"}, {KeyAction::StickUp, "STICK_UP", "Stick Up"},
    {KeyAction::StickRight, "STICK_RIGHT", "Stick Right"}, {KeyAction::StickDown, "STICK_DOWN", "Stick Down"},
    {KeyAction::StickL, "L3", "L3"}, {KeyAction::StickR, "R3", "R3"},
};

const ActionInfo* find_action(KeyAction a) {
    for (const ActionInfo& i : kActions)
        if (i.a == a) return &i;
    return nullptr;
}

std::vector<KeyEntry> g_entries;
std::vector<KeyEntry> g_entries2;

void set_defaults() {
    // The layout platform_linux.cpp had hardcoded: WASD and the arrows move, Space A, Shift B (run), J X, K Y, Q/E L/R,
    // Z/C ZL/ZR, Enter +, Esc -.
    struct Default {
        uint32_t sc;
        KeyAction a;
    };
    static const Default kDefaults[] = {
        {80, KeyAction::Left},   {79, KeyAction::Right},  {82, KeyAction::Up},     {81, KeyAction::Down},
        {4, KeyAction::Left},    {7, KeyAction::Right},   {26, KeyAction::Up},     {22, KeyAction::Down},
        {44, KeyAction::A},      {225, KeyAction::B},     {229, KeyAction::B},     {13, KeyAction::X},
        {14, KeyAction::Y},      {20, KeyAction::L},      {8, KeyAction::R},       {29, KeyAction::ZL},
        {6, KeyAction::ZR},      {40, KeyAction::Plus},   {41, KeyAction::Minus},
    };
    g_entries.clear();
    for (const Default& d : kDefaults) g_entries.push_back({d.sc, key_action_bind(d.a)});
}

// Player 2 defaults: SAME as player 1 (WASD/arrows move, Space A, Shift B, J X, K Y, Q/E L/R,
// Z/C ZL/ZR, Enter +, Esc -). This way both players have identical keyboard layouts.
void set_defaults2() {
    // Exact same defaults as player 1
    struct Default {
        uint32_t sc;
        KeyAction a;
    };
    static const Default kDefaults2[] = {
        {80, KeyAction::Left},   {79, KeyAction::Right},  {82, KeyAction::Up},     {81, KeyAction::Down},
        {4, KeyAction::Left},    {7, KeyAction::Right},   {26, KeyAction::Up},     {22, KeyAction::Down},
        {44, KeyAction::A},      {225, KeyAction::B},     {229, KeyAction::B},     {13, KeyAction::X},
        {14, KeyAction::Y},      {20, KeyAction::L},      {8, KeyAction::R},       {29, KeyAction::ZL},
        {6, KeyAction::ZR},      {40, KeyAction::Plus},   {41, KeyAction::Minus},
    };
    g_entries2.clear();
    for (const Default& d : kDefaults2) g_entries2.push_back({d.sc, key_action_bind(d.a)});
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) b++;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) e--;
    return s.substr(b, e - b);
}

}  // namespace

const char* key_action_name(KeyAction a) {
    const ActionInfo* i = find_action(a);
    return i ? i->name : "";
}

const char* key_action_display(KeyAction a) {
    const ActionInfo* i = find_action(a);
    return i ? i->display : "";
}

KeyBind key_action_bind(KeyAction a) {
    switch (a) {
    case KeyAction::A: return {kA};
    case KeyAction::B: return {kB};
    case KeyAction::X: return {kX};
    case KeyAction::Y: return {kY};
    case KeyAction::L: return {kL};
    case KeyAction::R: return {kR};
    case KeyAction::ZL: return {kZL};
    case KeyAction::ZR: return {kZR};
    case KeyAction::Plus: return {kPlus};
    case KeyAction::Minus: return {kMinus};
    case KeyAction::Left: return {kLeft, 1, -kStickMax};
    case KeyAction::Up: return {kUp, 2, kStickMax};
    case KeyAction::Right: return {kRight, 1, kStickMax};
    case KeyAction::Down: return {kDown, 2, -kStickMax};
    case KeyAction::StickLeft: return {0, 1, -kStickMax};
    case KeyAction::StickUp: return {0, 2, kStickMax};
    case KeyAction::StickRight: return {0, 1, kStickMax};
    case KeyAction::StickDown: return {0, 2, -kStickMax};
    case KeyAction::StickL: return {kStickL};
    case KeyAction::StickR: return {kStickR};
    case KeyAction::Count: break;
    }
    return {};
}

bool key_action_from_bind(const KeyBind& bind, KeyAction* out) {
    for (const ActionInfo& i : kActions)
        if (key_action_bind(i.a) == bind) {
            if (out) *out = i.a;
            return true;
        }
    return false;
}

void keymap_reset_defaults() { set_defaults(); }

bool keymap_load(const std::string& path) {
    std::ifstream f(path);
    if (!f) return false;
    std::vector<KeyEntry> parsed;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq)), action = trim(line.substr(eq + 1));
        uint32_t sc = 0;
        KeyAction a;
        if (!key_scancode_parse(key.c_str(), &sc)) continue;
        bool known = false;
        for (const ActionInfo& i : kActions)
            if (action == i.name) {
                a = i.a;
                known = true;
                break;
            }
        if (!known) continue;
        parsed.erase(std::remove_if(parsed.begin(), parsed.end(),
                                    [sc](const KeyEntry& e) { return e.scancode == sc; }),
                     parsed.end());
        parsed.push_back({sc, key_action_bind(a)});
    }
    if (parsed.empty()) return false;  // all comments or garbage: keep the defaults
    g_entries = std::move(parsed);
    return true;
}

bool keymap_save(const std::string& path) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << "# P4AU Linux keymap: <key>=<action>. Edit it from the game: F1, tab TECLADO.\n";
    f << "# Actions: A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN STICK_LEFT STICK_UP STICK_RIGHT STICK_DOWN L3 R3\n";
    for (const KeyEntry& e : g_entries) {
        KeyAction a;
        if (!key_action_from_bind(e.bind, &a)) continue;
        f << key_scancode_name(e.scancode) << '=' << key_action_name(a) << '\n';
    }
    return f.good();
}

std::vector<KeyEntry> keymap_entries() { return g_entries; }

std::vector<uint32_t> keymap_keys(KeyAction a) {
    KeyBind b = key_action_bind(a);
    std::vector<uint32_t> out;
    for (const KeyEntry& e : g_entries)
        if (e.bind == b) out.push_back(e.scancode);
    return out;
}

KeyBind keymap_bind_for(uint32_t scancode) {
    for (const KeyEntry& e : g_entries)
        if (e.scancode == scancode) return e.bind;
    return {};
}

void keymap_assign(KeyAction a, uint32_t scancode) {
    KeyBind b = key_action_bind(a);
    if (b.empty()) return;
    // A rebind replaces what the action had (the menu shows one key per row afterwards) and takes the key away from
    // whatever action held it, so no scancode drives two pad buttons.
    g_entries.erase(std::remove_if(g_entries.begin(), g_entries.end(),
                                   [b, scancode](const KeyEntry& e) {
                                       return e.scancode == scancode || e.bind == b;
                                   }),
                    g_entries.end());
    g_entries.push_back({scancode, b});
}

void keymap_unbind(KeyAction a) {
    KeyBind b = key_action_bind(a);
    g_entries.erase(std::remove_if(g_entries.begin(), g_entries.end(),
                                   [b](const KeyEntry& e) { return e.bind == b; }),
                    g_entries.end());
}

// Player 2 keymap functions
void keymap2_reset_defaults() { set_defaults2(); }

bool keymap2_load(const std::string& path) {
    std::ifstream f(path);
    if (!f) return false;
    std::vector<KeyEntry> parsed;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq)), action = trim(line.substr(eq + 1));
        uint32_t sc = 0;
        KeyAction a;
        if (!key_scancode_parse(key.c_str(), &sc)) continue;
        bool known = false;
        for (const ActionInfo& i : kActions)
            if (action == i.name) {
                a = i.a;
                known = true;
                break;
            }
        if (!known) continue;
        parsed.erase(std::remove_if(parsed.begin(), parsed.end(),
                                    [sc](const KeyEntry& e) { return e.scancode == sc; }),
                     parsed.end());
        parsed.push_back({sc, key_action_bind(a)});
    }
    if (parsed.empty()) return false;
    g_entries2 = std::move(parsed);
    return true;
}

bool keymap2_save(const std::string& path) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << "# P4AU Linux keymap2 (Player 2): <key>=<action>. Edit it from the game: F1, tab TECLADO P2.\n";
    f << "# Actions: A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN STICK_LEFT STICK_UP STICK_RIGHT STICK_DOWN L3 R3\n";
    for (const KeyEntry& e : g_entries2) {
        KeyAction a;
        if (!key_action_from_bind(e.bind, &a)) continue;
        f << key_scancode_name(e.scancode) << '=' << key_action_name(a) << '\n';
    }
    return f.good();
}

std::vector<KeyEntry> keymap2_entries() { return g_entries2; }

std::vector<uint32_t> keymap2_keys(KeyAction a) {
    KeyBind b = key_action_bind(a);
    std::vector<uint32_t> out;
    for (const KeyEntry& e : g_entries2)
        if (e.bind == b) out.push_back(e.scancode);
    return out;
}

KeyBind keymap2_bind_for(uint32_t scancode) {
    for (const KeyEntry& e : g_entries2)
        if (e.scancode == scancode) return e.bind;
    return {};
}

void keymap2_assign(KeyAction a, uint32_t scancode) {
    KeyBind b = key_action_bind(a);
    if (b.empty()) return;
    g_entries2.erase(std::remove_if(g_entries2.begin(), g_entries2.end(),
                                    [b, scancode](const KeyEntry& e) {
                                        return e.scancode == scancode || e.bind == b;
                                    }),
                     g_entries2.end());
    g_entries2.push_back({scancode, b});
}

void keymap2_unbind(KeyAction a) {
    KeyBind b = key_action_bind(a);
    g_entries2.erase(std::remove_if(g_entries2.begin(), g_entries2.end(),
                                    [b](const KeyEntry& e) { return e.bind == b; }),
                     g_entries2.end());
}

const char* key_scancode_name(uint32_t scancode) {
    const ScName* n = find_sc(scancode);
    return n ? n->name : "UNKNOWN";
}

const char* key_scancode_display(uint32_t scancode) {
    const ScName* n = find_sc(scancode);
    return n ? n->display : "?";
}

bool key_scancode_parse(const char* name, uint32_t* out) {
    if (!name || !out) return false;
    for (const ScName& n : kScNames)
        if (std::strcmp(name, n.name) == 0) {
            *out = n.sc;
            return true;
        }
    return false;
}

}  // namespace nx
