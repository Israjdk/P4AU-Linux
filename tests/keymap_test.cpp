// Unit test of the configurable keyboard map (runtime/src/keymap.cpp): the historical defaults, the keymap.txt round
// trip, and the rules for assigning/unbinding a key. Run by ctest (NX_TESTS=ON).
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

#include "keymap.h"
#include "platform.h"

using namespace nx;
using namespace nx::plat;  // kA..kDown, kStickMax

static int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                   \
        }                                                                 \
    } while (0)

int main() {
    // Defaults: exactly the layout platform_linux.cpp had hardcoded before keymap.txt existed.
    keymap_reset_defaults();
    CHECK(keymap_bind_for(44).bit == kA);   // Space
    CHECK(keymap_bind_for(225).bit == kB);  // Left Shift
    CHECK(keymap_bind_for(229).bit == kB);  // Right Shift
    KeyBind w = keymap_bind_for(26);        // W
    CHECK(w.bit == kUp && w.axis == 2 && w.value == kStickMax);
    KeyBind left = keymap_bind_for(80);     // Left arrow
    CHECK(left.bit == kLeft && left.axis == 1 && left.value == -kStickMax);
    KeyAction a;
    CHECK(key_action_from_bind(key_action_bind(KeyAction::StickLeft), &a) && a == KeyAction::StickLeft);
    CHECK(!key_action_from_bind(KeyBind{}, &a));
    // L3 / R3 (stick click) are rebindable actions too, with their own pad bits and stable file names.
    CHECK(key_action_bind(KeyAction::StickL).bit == kStickL);
    CHECK(key_action_bind(KeyAction::StickR).bit == kStickR);
    CHECK(key_action_from_bind(key_action_bind(KeyAction::StickL), &a) && a == KeyAction::StickL);
    CHECK(key_action_from_bind(key_action_bind(KeyAction::StickR), &a) && a == KeyAction::StickR);
    CHECK(std::string(key_action_name(KeyAction::StickL)) == "L3");
    CHECK(std::string(key_action_name(KeyAction::StickR)) == "R3");

    // Save and load: every entry survives the file round trip, in order.
    auto path = std::filesystem::temp_directory_path() / "p4au_keymap_test.txt";
    CHECK(keymap_save(path.string()));
    auto before = keymap_entries();
    CHECK(!before.empty());
    keymap_reset_defaults();
    keymap_assign(KeyAction::A, 27);
    CHECK(keymap_load(path.string()));
    auto after = keymap_entries();
    CHECK(after.size() == before.size());
    for (size_t i = 0; i < after.size() && i < before.size(); i++) {
        CHECK(after[i].scancode == before[i].scancode);
        CHECK(after[i].bind == before[i].bind);
    }

    // A key assigned to another action moves: no scancode does two things.
    keymap_reset_defaults();
    keymap_assign(KeyAction::B, 27);  // X
    CHECK(keymap_bind_for(27).bit == kB);
    keymap_assign(KeyAction::A, 27);
    CHECK(keymap_bind_for(27).bit == kA);
    int matches = 0;
    for (const KeyEntry& e : keymap_entries()) matches += e.scancode == 27;
    CHECK(matches == 1);
    // Rebinding replaces the action's own keys: Space no longer means A once A is X.
    CHECK(keymap_bind_for(44).empty());

    // Unbinding an action removes its keys only (both Shifts go, Space stays A).
    keymap_reset_defaults();
    keymap_unbind(KeyAction::B);
    CHECK(keymap_bind_for(225).empty());
    CHECK(keymap_bind_for(229).empty());
    CHECK(keymap_bind_for(44).bit == kA);

    // A missing file keeps the map that is in use.
    keymap_reset_defaults();
    auto missing = std::filesystem::temp_directory_path() / "p4au_keymap_missing.txt";
    std::error_code ec;
    std::filesystem::remove(missing, ec);
    CHECK(!keymap_load(missing.string()));

    // The settings file's names round trip; unknown names are refused.
    uint32_t sc = 0;
    CHECK(key_scancode_parse("LSHIFT", &sc) && sc == 225);
    CHECK(key_scancode_parse("SPACE", &sc) && sc == 44);
    CHECK(!key_scancode_parse("NOTAKEY", &sc));
    CHECK(std::string(key_scancode_name(44)) == "SPACE");
    CHECK(std::string(key_scancode_display(225)) == "Left Shift");

    std::filesystem::remove(path, ec);
    if (failures) {
        std::fprintf(stderr, "keymap: %d check(s) failed\n", failures);
        return 1;
    }
    std::printf("keymap: all checks passed\n");
    return 0;
}
