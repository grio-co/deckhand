#include "dialogs.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

namespace deckhand::shell {
namespace {

SDL_Window* g_parent = nullptr;
std::function<void()> g_while_waiting;

// The callback may arrive on another thread (portal replies come from SDL's D-Bus thread), so the answer is handed
// over under a mutex and the UI thread only polls `done`.
struct Answer {
  std::mutex m;
  std::string path;
  bool picked = false;
  std::atomic<bool> done{false};
};

void SDLCALL on_dialog(void* user, const char* const* list, int /*filter*/) {
  auto* a = static_cast<Answer*>(user);
  {
    std::lock_guard<std::mutex> lock(a->m);
    if (list && list[0]) {  // list == NULL is an error (no backend), an empty list is "cancelled"
      a->path = list[0];
      a->picked = true;
    }
  }
  a->done = true;
}

bool run_dialog(SDL_FileDialogType type, const char* title, char* out, std::uint32_t cap) {
  if (!out || cap < 2) return false;
  out[0] = 0;
  Answer answer;
  const SDL_PropertiesID props = SDL_CreateProperties();
  if (!props) return false;
  if (g_parent) SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, g_parent);
  if (title && *title) SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title);
  SDL_SetBooleanProperty(props, SDL_PROP_FILE_DIALOG_MANY_BOOLEAN, false);
  SDL_ShowFileDialogWithProperties(type, &on_dialog, &answer, props);
  SDL_DestroyProperties(props);
  while (!answer.done) {
    SDL_PumpEvents();  // events stay queued for the main loop; this keeps the window answering the window system
    if (g_while_waiting) g_while_waiting();
    SDL_Delay(10);
  }
  std::lock_guard<std::mutex> lock(answer.m);
  if (!answer.picked || answer.path.size() + 1 > cap) return false;
  std::memcpy(out, answer.path.c_str(), answer.path.size() + 1);
  return true;
}

}  // namespace

void dialogs_init(SDL_Window* parent, std::function<void()> while_waiting) {
  g_parent = parent;
  g_while_waiting = std::move(while_waiting);
}

bool choose_file(void*, const char* title, char* out, std::uint32_t cap) {
  return run_dialog(SDL_FILEDIALOG_OPENFILE, title, out, cap);
}
bool choose_folder(void*, const char* title, char* out, std::uint32_t cap) {
  return run_dialog(SDL_FILEDIALOG_OPENFOLDER, title, out, cap);
}

}  // namespace deckhand::shell
