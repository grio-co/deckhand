#pragma once
// AI services: one question in, one text answer out, over HTTPS. DeckHand asks an AI service only when the user has
// switched that on and given a key; the key lives in the system secret store (SecretStore) and is read just before a
// request is sent. Nothing here logs a key or puts one in a URL.
//
// Services: Claude (Anthropic's Messages API), OpenAI (chat completions), Gemini (generateContent) and "compatible": any
// service that speaks the OpenAI chat-completions format at an https address the user gives.
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "deckhand/core/secret_store.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/metadata/metadata.hpp"

namespace deckhand::ai {

enum class Style { Anthropic, OpenAi, Gemini };

struct ProviderInfo {
  const char* id;        // claude | openai | gemini | compatible
  const char* name;      // as shown: a product name, not translated
  Style style;
  const char* base_url;  // "" = the user must give one
  const char* model;     // default model; "" = the user must name one
  bool key_required;
};
const std::vector<ProviderInfo>& providers();
const ProviderInfo* provider(std::string_view id);

// A service as the user set it up (library settings ai.<id>.model and ai.<id>.base_url: this machine only, never synced).
struct Config {
  std::string provider;
  std::string model;     // empty = the provider's default
  std::string base_url;  // empty = the provider's default
};
Config load_config(Library& lib, const std::string& provider_id);
void save_config(Library& lib, const Config& c);
// The name of a provider's API key in the secret store ("ai.<id>.api_key").
std::string secret_name(const std::string& provider_id);
// The agent chosen for a deck (0-based): a provider id, or "" for the built-in rules (setting ai.deck<N>.agent).
std::string deck_agent(Library& lib, int deck);
void set_deck_agent(Library& lib, int deck, const std::string& provider_id);
// AI is used at all (setting ai.enabled; off until the user switches it on).
bool enabled(Library& lib);
void set_enabled(Library& lib, bool on);

struct Question {
  std::string system;  // how to answer
  std::string user;    // the question itself
};

// The HTTPS request for a question. False with `error` when the configuration cannot work (unknown provider, no model,
// an address that is not https, a missing key).
bool build_request(const Config& c, const std::string& key, const Question& q, metadata::HttpRequest& out, std::string& error);
// The text of an answer. False with `error` for an HTTP error, a refusal, or a body that is not what the service documents.
bool parse_reply(Style style, int status, const std::string& body, std::string& text, std::string& error);
// `text` with every occurrence of `secret` blanked: applied to anything that may be shown or logged.
std::string scrub(std::string text, const std::string& secret);

class Client {
 public:
  Client(Config config, std::shared_ptr<SecretStore> secrets, std::shared_ptr<metadata::Transport> transport);
  const Config& config() const { return config_; }
  std::string display_name() const;  // "Claude (claude-opus-5-6)"
  // Blocks for the request (at most `timeout_ms`). False with `error`; the error never contains the key.
  bool ask(const Question& q, std::string& text, std::string& error, int timeout_ms = 15000);

 private:
  Config config_;
  std::shared_ptr<SecretStore> secrets_;
  std::shared_ptr<metadata::Transport> transport_;
};

}  // namespace deckhand::ai
