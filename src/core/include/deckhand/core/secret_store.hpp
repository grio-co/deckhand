#pragma once
// Where secrets (API keys) are kept: the operating system's credential store, never the library database, the settings
// that sync between machines, a log or the REST API. The platform layer provides the real store
// (platform/apple/keychain_apple.cpp: the macOS / iOS Keychain); tests use the memory store.
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace deckhand {

class SecretStore {
 public:
  virtual ~SecretStore() = default;
  virtual bool available() const = 0;  // false: this platform has no store (nothing can be saved)
  // Stores `value` under `name`, replacing what was there. False with `error` when the store refuses.
  virtual bool set(const std::string& name, const std::string& value, std::string* error = nullptr) = 0;
  virtual std::optional<std::string> get(const std::string& name) = 0;
  virtual bool has(const std::string& name) { return get(name).has_value(); }
  virtual bool erase(const std::string& name) = 0;  // true also when there was nothing to remove
};

// Keeps secrets in memory only: for tests, and for platforms without a credential store when the user insists.
class MemorySecretStore final : public SecretStore {
 public:
  bool available() const override { return true; }
  bool set(const std::string& name, const std::string& value, std::string* = nullptr) override {
    std::lock_guard<std::mutex> lock(m_);
    items_[name] = value;
    return true;
  }
  std::optional<std::string> get(const std::string& name) override {
    std::lock_guard<std::mutex> lock(m_);
    const auto it = items_.find(name);
    if (it == items_.end()) return std::nullopt;
    return it->second;
  }
  bool erase(const std::string& name) override {
    std::lock_guard<std::mutex> lock(m_);
    items_.erase(name);
    return true;
  }

 private:
  std::mutex m_;
  std::map<std::string, std::string> items_;
};

// The operating system's store for this application (`service` names it there, e.g. the bundle id). Never null: on a
// platform without one, the store returned says available() == false and saves nothing.
std::shared_ptr<SecretStore> make_system_secret_store(const std::string& service);

}  // namespace deckhand
