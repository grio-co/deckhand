#include "instance.hpp"

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <utility>

namespace deckhand::shell {

namespace {

constexpr wchar_t kClass[] = L"DeckHandInstanceWindow";
constexpr ULONG_PTR kMagic = 0x44483031;  // "DH01"
constexpr DWORD kMaxPayload = 1u << 20;

std::wstring widen_utf8(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// Stable 64-bit hash (FNV-1a) of the folder name, case-insensitive and with one kind of separator, as 16 hex digits.
std::wstring folder_key(const std::string& data_dir) {
  std::wstring w = widen_utf8(data_dir);
  for (wchar_t& c : w)
    if (c == L'/') c = L'\\';
  while (w.size() > 3 && w.back() == L'\\') w.pop_back();
  if (!w.empty()) CharLowerBuffW(w.data(), static_cast<DWORD>(w.size()));
  std::uint64_t h = 1469598103934665603ull;
  for (wchar_t c : w) {
    h ^= static_cast<std::uint64_t>(c);
    h *= 1099511628211ull;
  }
  wchar_t hex[20] = {};
  std::swprintf(hex, 20, L"%016llx", static_cast<unsigned long long>(h));
  return hex;
}

}  // namespace

SingleInstance::~SingleInstance() {
  if (window_) DestroyWindow(window_);
  if (mutex_) CloseHandle(mutex_);
}

SingleInstance::Result SingleInstance::acquire(const std::string& data_dir, const std::string& payload) {
  key_ = folder_key(data_dir);
  mutex_ = CreateMutexW(nullptr, FALSE, (L"Local\\DeckHand.Instance." + key_).c_str());
  if (!mutex_) return Result::First;  // cannot tell: the core's folder lock decides
  if (GetLastError() != ERROR_ALREADY_EXISTS) return Result::First;
  // Another instance owns the mutex. It may still be starting (its window comes a moment later): look for a few seconds.
  const std::wstring title = L"DeckHand." + key_;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (;;) {
    HWND target = FindWindowExW(HWND_MESSAGE, nullptr, kClass, title.c_str());
    if (target) {
      DWORD pid = 0;
      GetWindowThreadProcessId(target, &pid);
      if (pid) AllowSetForegroundWindow(pid);  // let it come to the front
      COPYDATASTRUCT cds{};
      cds.dwData = kMagic;
      cds.cbData = static_cast<DWORD>(payload.size());
      cds.lpData = const_cast<char*>(payload.data());
      DWORD_PTR result = 0;
      if (SendMessageTimeoutW(target, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds), SMTO_ABORTIFHUNG, 5000, &result) && result == 1)
        return Result::Forwarded;
      return Result::Unreachable;
    }
    if (std::chrono::steady_clock::now() >= deadline) return Result::Unreachable;
    Sleep(50);
  }
}

bool SingleInstance::listen(HINSTANCE instance, std::function<void(const std::string&)> on_payload) {
  if (window_) return true;
  on_payload_ = std::move(on_payload);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = &SingleInstance::proc;
  wc.hInstance = instance;
  wc.lpszClassName = kClass;
  RegisterClassExW(&wc);
  const std::wstring title = L"DeckHand." + key_;
  window_ = CreateWindowExW(0, kClass, title.c_str(), 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
  return window_ != nullptr;
}

LRESULT CALLBACK SingleInstance::proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  SingleInstance* self = reinterpret_cast<SingleInstance*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_COPYDATA && self && self->on_payload_) {
    const COPYDATASTRUCT* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
    if (!cds || cds->dwData != kMagic || cds->cbData > kMaxPayload) return FALSE;
    const std::string payload = cds->cbData && cds->lpData ? std::string(static_cast<const char*>(cds->lpData), cds->cbData) : std::string();
    if (payload.compare(0, 4, payload_magic()) != 0) return FALSE;
    self->on_payload_(payload.substr(4));
    return TRUE;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace deckhand::shell
