// The F1 debug menu (Linux desktop): a small window of its own over the running game where the player renames the
// user and rebinds the keyboard, without editing files by hand. The edits are saved right away (users.txt and
// keymap.txt), so the next boot keeps them.
//
// It is deliberately separate from the game's Vulkan picture: the menu draws its pixels on the CPU with the 8x8 font in
// debug_font.h and shows them in a second SDL window. Nothing here runs on Android or with the game's shaders.
#pragma once

#if defined(__linux__) && !defined(__ANDROID__)
#include <SDL3/SDL.h>
#endif

namespace nx::dbg {

bool menu_visible();  // the player pressed F1 and it is open
void menu_toggle();
void menu_poll();     // call once per main-loop iteration: redraws when needed, auto-opens for tests
#if defined(__linux__) && !defined(__ANDROID__)
bool menu_event(const SDL_Event& e);  // true when the menu consumed the event (the game must ignore it)
#else
bool menu_event(const void*);         // no menu on this host
#endif

}  // namespace nx::dbg
