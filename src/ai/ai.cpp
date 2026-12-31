// AI services: building the request each one documents and reading its answer (see ai.hpp).
#include "deckhand/ai/ai.hpp"

#include <algorithm>
#include <cctype>

#include "deckhand/api/json.hpp"

namespace deckhand::ai {

using api::Json;

namespace {

// Room for the answer. The Claude models think before they answer and that counts against this number.
constexpr int kMaxTokens = 8000;

std::string trimmed(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t' || s.back() == '/')) s.pop_back();
  std::size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
  return s.substr(i);
}

// The service's own words about what went wrong, cut short: {"error": {"message": ...}} in all three formats.
std::string error_text(const Json& j, int status) {
  std::string msg;
  if (const Json* e = j.find("error")) {
    if (e->is_string()) msg = e->as_string();
    else if (const Json* m = e->find("message")) msg = m->as_string();
  }
  if (msg.size() > 300) msg.resize(300);
  std::string out = "the service answered " + std::to_string(status);
  if (!msg.empty()) out += ": " + msg;
  return out;
}

}  // namespace

const std::vector<ProviderInfo>& providers() {
  static const std::vector<ProviderInfo> kList = {
      {"claude", "Claude", Style::Anthropic, "https://api.anthropic.com", "claude-opus-5-6", true},
      {"openai", "OpenAI", Style::OpenAi, "https://api.openai.com/v1", "", true},
      {"gemini", "Gemini", Style::Gemini, "https://generativelanguage.googleapis.com/v1beta", "", true},
      {"compatible", "OpenAI-compatible", Style::OpenAi, "", "", false},
  };
  return kList;
}

const ProviderInfo* provider(std::string_view id) {
  for (const ProviderInfo& p : providers())
    if (id == p.id) return &p;
  return nullptr;
}

Config load_config(Library& lib, const std::string& id) {
  Config c;
  c.provider = id;
  c.model = lib.setting("ai." + id + ".model", "");
  c.base_url = lib.setting("ai." + id + ".base_url", "");
  return c;
}

void save_config(Library& lib, const Config& c) {
  if (!provider(c.provider)) return;
  lib.set_setting("ai." + c.provider + ".model", trimmed(c.model));
  lib.set_setting("ai." + c.provider + ".base_url", trimmed(c.base_url));
}

std::string secret_name(const std::string& id) { return "ai." + id + ".api_key"; }

std::string deck_agent(Library& lib, int deck) {
  const std::string id = lib.setting("ai.deck" + std::to_string(deck + 1) + ".agent", "");
  return provider(id) ? id : std::string();
}

void set_deck_agent(Library& lib, int deck, const std::string& id) {
  lib.set_setting("ai.deck" + std::to_string(deck + 1) + ".agent", provider(id) ? id : std::string());
}

bool enabled(Library& lib) { return lib.setting("ai.enabled", "0") == "1"; }
void set_enabled(Library& lib, bool on) { lib.set_setting("ai.enabled", on ? "1" : "0"); }

bool build_request(const Config& c, const std::string& key, const Question& q, metadata::HttpRequest& out, std::string& error) {
  const ProviderInfo* p = provider(c.provider);
  if (!p) {
    error = "unknown AI service";
    return false;
  }
  const std::string model = trimmed(c.model).empty() ? std::string(p->model) : trimmed(c.model);
  const std::string base = trimmed(c.base_url).empty() ? std::string(p->base_url) : trimmed(c.base_url);
  if (model.empty()) {
    error = "no model is set for this service";
    return false;
  }
  if (base.compare(0, 8, "https://") != 0) {
    error = base.empty() ? "no address is set for this service" : "the address must start with https://";
    return false;
  }
  if (key.empty() && p->key_required) {
    error = "no API key is stored for this service";
    return false;
  }
  for (const char ch : model)  // the model goes into a URL (Gemini) and a JSON string: plain names only
    if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '.' || ch == ':' || ch == '/')) {
      error = "the model name has characters a model name cannot have";
      return false;
    }
  metadata::HttpRequest rq;
  rq.method = "POST";
  rq.user_agent = metadata::user_agent();
  rq.max_bytes = 1u << 20;
  rq.headers.push_back({"Content-Type", "application/json"});
  Json body = Json::object();
  if (p->style == Style::Anthropic) {
    rq.url = base + "/v1/messages";
    rq.headers.push_back({"x-api-key", key});
    rq.headers.push_back({"anthropic-version", "2026-10-21"});
    body.set("model", model);
    body.set("max_tokens", kMaxTokens);
    if (!q.system.empty()) body.set("system", q.system);
    Json msg = Json::object();
    msg.set("role", "user");
    msg.set("content", q.user);
    Json msgs = Json::array();
    msgs.push_back(std::move(msg));
    body.set("messages", std::move(msgs));
  } else if (p->style == Style::OpenAi) {
    rq.url = base + "/chat/completions";
    if (!key.empty()) rq.headers.push_back({"Authorization", "Bearer " + key});
    body.set("model", model);
    Json msgs = Json::array();
    if (!q.system.empty()) {
      Json sys = Json::object();
      sys.set("role", "system");
      sys.set("content", q.system);
      msgs.push_back(std::move(sys));
    }
    Json msg = Json::object();
    msg.set("role", "user");
    msg.set("content", q.user);
    msgs.push_back(std::move(msg));
    body.set("messages", std::move(msgs));
  } else {
    rq.url = base + "/models/" + model + ":generateContent";
    rq.headers.push_back({"x-goog-api-key", key});  // in a header, never in the address
    const auto parts = [](const std::string& text) {
      Json part = Json::object();
      part.set("text", text);
      Json list = Json::array();
      list.push_back(std::move(part));
      Json holder = Json::object();
      holder.set("parts", std::move(list));
      return holder;
    };
    if (!q.system.empty()) body.set("system_instruction", parts(q.system));
    Json turn = parts(q.user);
    turn.set("role", "user");
    Json contents = Json::array();
    contents.push_back(std::move(turn));
    body.set("contents", std::move(contents));
  }
  rq.body = body.dump();
  out = std::move(rq);
  return true;
}

bool parse_reply(Style style, int status, const std::string& body, std::string& text, std::string& error) {
  Json j;
  std::string perr;
  const bool parsed = Json::try_parse(body, &j, &perr) && j.is_object();
  if (status < 200 || status >= 300) {
    error = parsed ? error_text(j, status) : "the service answered " + std::to_string(status);
    return false;
  }
  if (!parsed) {
    error = "the answer is not JSON";
    return false;
  }
  text.clear();
  if (style == Style::Anthropic) {
    const std::string stop = j["stop_reason"].as_string();
    if (stop == "refusal") {
      error = "the model declined to answer";
      return false;
    }
    const Json& content = j["content"];
    for (std::size_t i = 0; content.is_array() && i < content.size(); ++i)
      if (content.at(i)["type"].as_string() == "text") text += content.at(i)["text"].as_string();
    if (text.empty()) {
      error = stop == "max_tokens" ? "the answer was cut off before it began" : "the answer has no text";
      return false;
    }
    return true;
  }
  if (style == Style::OpenAi) {
    const Json& choices = j["choices"];
    if (choices.is_array() && choices.size() > 0) text = choices.at(0)["message"]["content"].as_string();
  } else {
    const Json& cands = j["candidates"];
    if (cands.is_array() && cands.size() > 0) {
      const Json& parts = cands.at(0)["content"]["parts"];
      for (std::size_t i = 0; parts.is_array() && i < parts.size(); ++i) text += parts.at(i)["text"].as_string();
    }
  }
  if (text.empty()) {
    error = "the answer has no text";
    return false;
  }
  return true;
}

std::string scrub(std::string text, const std::string& secret) {
  if (secret.size() < 4) return text;
  for (std::size_t at = text.find(secret); at != std::string::npos; at = text.find(secret, at)) text.replace(at, secret.size(), "***");
  return text;
}

Client::Client(Config config, std::shared_ptr<SecretStore> secrets, std::shared_ptr<metadata::Transport> transport)
    : config_(std::move(config)), secrets_(std::move(secrets)), transport_(std::move(transport)) {}

std::string Client::display_name() const {
  const ProviderInfo* p = provider(config_.provider);
  if (!p) return config_.provider;
  const std::string model = config_.model.empty() ? std::string(p->model) : config_.model;
  return model.empty() ? std::string(p->name) : std::string(p->name) + " (" + model + ")";
}

bool Client::ask(const Question& q, std::string& text, std::string& error, int timeout_ms) {
  const ProviderInfo* p = provider(config_.provider);
  if (!p || !transport_) {
    error = "unknown AI service";
    return false;
  }
  std::string key;
  if (secrets_)
    if (const std::optional<std::string> k = secrets_->get(secret_name(config_.provider))) key = *k;
  metadata::HttpRequest rq;
  if (!build_request(config_, key, q, rq, error)) return false;
  rq.timeout_ms = timeout_ms;
  const metadata::HttpResponse rs = transport_->get(rq);
  if (rs.status == 0) {
    error = scrub(rs.error.empty() ? std::string("no answer") : rs.error, key);
    return false;
  }
  const bool ok = parse_reply(p->style, rs.status, rs.body, text, error);
  if (!ok) error = scrub(error, key);
  return ok;
}

}  // namespace deckhand::ai
