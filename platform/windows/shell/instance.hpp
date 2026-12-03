// One DeckHand window per data folder at the user interface level (the core also holds a file lock on the folder, which
// stays as the last line of defence). A second launch finds the first through a named mutex and a message-only window
// whose names derive from the data folder, so a portable copy (its own DeckHandData folder) is a separate instance.
// It hands the files of its command line to the first one (WM_COPYDATA), which comes to the front, and then exits.
#pragma once
#include <windows.h>

#include <functional>
#include <string>

namespace deckhand::shell {

class SingleInstance {
 public:
  SingleInstance() = default;
  ~SingleInstance();
  SingleInstance(const SingleInstance&) = delete;
  SingleInstance& operator=(const SingleInstance&) = delete;

  enum class Result {
    First,       // this process is the first (or the mutex could not be used): start normally
    Forwarded,   // another instance has the payload and was told to come to the front: exit
    Unreachable  // another instance exists but did not answer (starting up, hung, elevated): start normally, the core's lock decides
  };
  // `data_dir` is the UTF-8 data folder (the identity of an instance), `payload` what to pass on (see make_payload).
  Result acquire(const std::string& data_dir, const std::string& payload);
  // First instance only: creates the window that receives payloads. `on_payload` runs on the UI thread.
  bool listen(HINSTANCE instance, std::function<void(const std::string&)> on_payload);

  static const char* payload_magic() { return "DH1\n"; }

 private:
  static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  std::wstring key_;
  HANDLE mutex_ = nullptr;
  HWND window_ = nullptr;
  std::function<void(const std::string&)> on_payload_;
};

}  // namespace deckhand::shell
