// Native file and folder pickers for the dh_platform choose_file / choose_folder callbacks, on SDL3's dialog API
// (XDG desktop portals when the desktop has them, else zenity or kdialog). The core expects a modal call on the UI
// thread, so these show the dialog and keep pumping SDL events until it is answered.
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>

namespace deckhand::shell {

// The window the dialog is modal for (may stay null), and a hook run on every turn of the wait so other work that
// needs the UI thread (the video output window) keeps going while a dialog is open.
void dialogs_init(SDL_Window* parent, std::function<void()> while_waiting);

// Same contract as dh_platform.choose_file / choose_folder: UTF-8 path, NUL-terminated, into out[cap]; false = cancelled
// or no dialog could be shown.
bool choose_file(void* user, const char* title, char* out, std::uint32_t cap);
bool choose_folder(void* user, const char* title, char* out, std::uint32_t cap);

}  // namespace deckhand::shell
