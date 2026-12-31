// The system secret store: not written for this platform yet. Nothing is saved, and the settings say so, instead of keeping
// API keys somewhere less safe.
#include "deckhand/core/secret_store.hpp"

namespace deckhand {

namespace {
class NoStore final : public SecretStore {
 public:
  bool available() const override { return false; }
  bool set(const std::string&, const std::string&, std::string* error) override {
    if (error) *error = "this platform has no secret store yet";
    return false;
  }
  std::optional<std::string> get(const std::string&) override { return std::nullopt; }
  bool erase(const std::string&) override { return true; }
};
}  // namespace

std::shared_ptr<SecretStore> make_system_secret_store(const std::string&) { return std::make_shared<NoStore>(); }

}  // namespace deckhand
