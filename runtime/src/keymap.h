// The keyboard-to-pad map (keymap.txt) that platform_linux.cpp samples and the F1 debug menu edits. The bindings are
// plain data (USB HID scancode -> NpadButton bit and/or left-stick axis push), so the same table feeds the game and the
// menu, and it survives restarts without a rebuild.
// Two independent maps: keymap.txt for player 1, keymap2.txt for player 2 (local multiplayer on one keyboard).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nx {

// One key's effect on the pad: a button bit and/or a stick push. axis 1 is the left stick's X, 2 its Y; value is in
// [-kStickMax, kStickMax] (platform.h). A key showing a direction uses both, as the arrows did before this existed.
struct KeyBind {
    uint64_t bit = 0;
    int axis = 0;
    int32_t value = 0;
    bool operator==(const KeyBind& o) const { return bit == o.bit && axis == o.axis && value == o.value; }
    bool operator!=(const KeyBind& o) const { return !(*this == o); }
    bool empty() const { return !bit && !axis; }
};

// What the menu lists as one rebindable row: the pad's buttons, the d-pad directions and the stick alone.
enum class KeyAction : uint8_t {
    A, B, X, Y, L, R, ZL, ZR, Plus, Minus,
    Left, Up, Right, Down,
    StickLeft, StickUp, StickRight, StickDown,
    StickL, StickR,  // L3, R3: clicking the sticks
    Count
};
constexpr size_t kKeyActionCount = size_t(KeyAction::Count);

const char* key_action_name(KeyAction a);     // the settings file's spelling: "A", "PLUS", "STICK_LEFT"
const char* key_action_display(KeyAction a);  // the menu's label: "A", "+", "Left", "Stick Left"
KeyBind key_action_bind(KeyAction a);
bool key_action_from_bind(const KeyBind& bind, KeyAction* out);

struct KeyEntry {
    uint32_t scancode = 0;  // SDL3 scancode (USB HID usage, SDL_SCANCODE_*)
    KeyBind bind;
};

// The map in use. Main thread only: platform_linux samples it there and the debug menu edits it there.
// Player 1 (keymap.txt):
void keymap_reset_defaults();  // the historical WASD/arrows/Space/Shift/J/K/Q/E/Z/C/Enter/Esc layout
bool keymap_load(const std::string& path);  // false when the file is missing or has no usable line (defaults stay)
bool keymap_save(const std::string& path);
std::vector<KeyEntry> keymap_entries();
std::vector<uint32_t> keymap_keys(KeyAction a);
KeyBind keymap_bind_for(uint32_t scancode);  // empty for an unbound key
// Gives `scancode` to `a`, replacing the action's previous keys and taking the key from whatever action had it.
void keymap_assign(KeyAction a, uint32_t scancode);
void keymap_unbind(KeyAction a);  // removes every key of the action

// Player 2 (keymap2.txt): identical API with "2" suffix
void keymap2_reset_defaults();
bool keymap2_load(const std::string& path);
bool keymap2_save(const std::string& path);
std::vector<KeyEntry> keymap2_entries();
std::vector<uint32_t> keymap2_keys(KeyAction a);
KeyBind keymap2_bind_for(uint32_t scancode);
void keymap2_assign(KeyAction a, uint32_t scancode);
void keymap2_unbind(KeyAction a);

const char* key_scancode_name(uint32_t scancode);     // "SPACE", "LSHIFT" (the settings file)
const char* key_scancode_display(uint32_t scancode);  // "Space", "Left Shift" (the menu)
bool key_scancode_parse(const char* name, uint32_t* out);

}  // namespace nx
