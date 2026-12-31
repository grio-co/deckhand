// AI services: the request each service gets (where the key goes, and where it never goes), reading answers and errors,
// the client against a fake transport and a memory secret store, the settings (which never sync between machines), and the
// HTTP request builder for requests with headers and a body. No network: every request goes to the fake transport.
// The real Keychain is only touched when DECKHAND_TEST_KEYCHAIN=1 (a round trip under a test service name).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "../src/metadata/http_parse.hpp"
#include "check.hpp"
#include "deckhand/ai/ai.hpp"
#include "deckhand/api/json.hpp"
#include "deckhand/core/secret_store.hpp"
#include "deckhand/sync/sync.hpp"

using namespace deckhand;
using api::Json;

namespace {

const char* const kKey = "sk-test-0123456789abcdef";

std::string temp_db(const char* name) {
  const std::string p = (std::filesystem::temp_directory_path() / name).string();
  for (const char* suffix : {"", "-wal", "-shm"}) std::remove((p + suffix).c_str());
  return p;
}

std::string header(const metadata::HttpRequest& rq, const char* name) {
  for (const auto& [n, v] : rq.headers)
    if (n == name) return v;
  return {};
}

struct Fake final : metadata::Transport {
  std::vector<metadata::HttpRequest> seen;
  metadata::HttpResponse next;
  metadata::HttpResponse get(const metadata::HttpRequest& r) override {
    seen.push_back(r);
    return next;
  }
};

void test_providers() {
  CHECK(ai::providers().size() == 4);
  CHECK(ai::provider("claude") && ai::provider("openai") && ai::provider("gemini") && ai::provider("compatible"));
  CHECK(!ai::provider("") && !ai::provider("Claude"));
  CHECK(std::string(ai::provider("claude")->model) == "claude-opus-5-6" && ai::provider("claude")->key_required);
  CHECK(!ai::provider("compatible")->key_required && std::string(ai::provider("compatible")->base_url).empty());
  CHECK(ai::secret_name("claude") == "ai.claude.api_key");
}

void test_requests() {
  const ai::Question q{"Answer in JSON.", "What next? \"quoted\"\nline"};
  metadata::HttpRequest rq;
  std::string err;
  Json j;

  // Claude: the Messages API. The key travels in x-api-key, never in the address or the body.
  ai::Config c;
  c.provider = "claude";
  CHECK(ai::build_request(c, kKey, q, rq, err));
  CHECK(rq.method == "POST" && rq.url == "https://api.anthropic.com/v1/messages");
  CHECK(header(rq, "x-api-key") == kKey && header(rq, "anthropic-version") == "2026-10-21" && header(rq, "Content-Type") == "application/json");
  CHECK(rq.url.find(kKey) == std::string::npos && rq.body.find(kKey) == std::string::npos);
  CHECK(Json::try_parse(rq.body, &j));
  CHECK(j["model"].as_string() == "claude-opus-5-6" && j["max_tokens"].as_int() >= 1024);
  CHECK(j["system"].as_string() == q.system);
  CHECK(j["messages"].size() == 1 && j["messages"].at(0)["role"].as_string() == "user" && j["messages"].at(0)["content"].as_string() == q.user);
  // nothing the current models reject: no sampling parameters, no thinking budget, no prefilled answer
  for (const char* gone : {"temperature", "top_p", "top_k", "thinking", "budget_tokens"}) CHECK(!j.contains(gone));
  c.model = " claude-haiku-5-5 ";
  CHECK(ai::build_request(c, kKey, q, rq, err) && Json::try_parse(rq.body, &j) && j["model"].as_string() == "claude-haiku-5-5");

  // OpenAI: chat completions with a bearer token; the model has no default
  c = ai::Config{};
  c.provider = "openai";
  CHECK(!ai::build_request(c, kKey, q, rq, err) && err == "no model is set for this service");
  c.model = "some-model";
  CHECK(ai::build_request(c, kKey, q, rq, err));
  CHECK(rq.url == "https://api.openai.com/v1/chat/completions" && header(rq, "Authorization") == std::string("Bearer ") + kKey);
  CHECK(rq.url.find(kKey) == std::string::npos && rq.body.find(kKey) == std::string::npos);
  CHECK(Json::try_parse(rq.body, &j) && j["model"].as_string() == "some-model" && j["messages"].size() == 2);
  CHECK(j["messages"].at(0)["role"].as_string() == "system" && j["messages"].at(1)["content"].as_string() == q.user);

  // Gemini: the key in a header (not in the query string), the model in the path
  c = ai::Config{};
  c.provider = "gemini";
  c.model = "gem-model";
  CHECK(ai::build_request(c, kKey, q, rq, err));
  CHECK(rq.url == "https://generativelanguage.googleapis.com/v1beta/models/gem-model:generateContent");
  CHECK(header(rq, "x-goog-api-key") == kKey && rq.url.find("key=") == std::string::npos && rq.url.find(kKey) == std::string::npos);
  CHECK(Json::try_parse(rq.body, &j));
  CHECK(j["system_instruction"]["parts"].at(0)["text"].as_string() == q.system);
  CHECK(j["contents"].at(0)["role"].as_string() == "user" && j["contents"].at(0)["parts"].at(0)["text"].as_string() == q.user);

  // compatible: the user's own https address; a key is optional; plain http is refused (a key would travel in the clear)
  c = ai::Config{};
  c.provider = "compatible";
  c.model = "local:7b";
  CHECK(!ai::build_request(c, "", q, rq, err) && err == "no address is set for this service");
  c.base_url = "http://localhost:11434/v1";
  CHECK(!ai::build_request(c, "", q, rq, err) && err == "the address must start with https://");
  c.base_url = "https://llm.example.org/v1/";
  CHECK(ai::build_request(c, "", q, rq, err));
  CHECK(rq.url == "https://llm.example.org/v1/chat/completions" && header(rq, "Authorization").empty());
  CHECK(ai::build_request(c, kKey, q, rq, err) && header(rq, "Authorization") == std::string("Bearer ") + kKey);

  // what cannot work is refused before anything is sent
  c = ai::Config{};
  c.provider = "claude";
  CHECK(!ai::build_request(c, "", q, rq, err) && err == "no API key is stored for this service");
  c.model = "bad model\"}";
  CHECK(!ai::build_request(c, kKey, q, rq, err));
  c = ai::Config{};
  c.provider = "nobody";
  CHECK(!ai::build_request(c, kKey, q, rq, err) && err == "unknown AI service");
}

void test_replies() {
  std::string text, err;
  // Claude: text blocks are joined, thinking blocks are not part of the answer
  CHECK(ai::parse_reply(ai::Style::Anthropic, 200,
                        R"({"content":[{"type":"thinking","thinking":""},{"type":"text","text":"{\"track\": 3}"},{"type":"text","text":" done"}],"stop_reason":"end_turn"})",
                        text, err));
  CHECK(text == "{\"track\": 3} done");
  CHECK(!ai::parse_reply(ai::Style::Anthropic, 200, R"({"content":[],"stop_reason":"refusal","stop_details":{"type":"refusal"}})", text, err));
  CHECK(err == "the model declined to answer");
  CHECK(!ai::parse_reply(ai::Style::Anthropic, 200, R"({"content":[{"type":"thinking","thinking":""}],"stop_reason":"max_tokens"})", text, err));
  CHECK(err == "the answer was cut off before it began");
  CHECK(!ai::parse_reply(ai::Style::Anthropic, 401, R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})", text, err));
  CHECK(err == "the service answered 401: invalid x-api-key");
  CHECK(!ai::parse_reply(ai::Style::Anthropic, 529, "<html>overloaded</html>", text, err) && err == "the service answered 529");
  CHECK(!ai::parse_reply(ai::Style::Anthropic, 200, "not json", text, err) && err == "the answer is not JSON");
  // OpenAI and compatible services
  CHECK(ai::parse_reply(ai::Style::OpenAi, 200, R"({"choices":[{"message":{"role":"assistant","content":"hello"}}]})", text, err) && text == "hello");
  CHECK(!ai::parse_reply(ai::Style::OpenAi, 200, R"({"choices":[]})", text, err) && err == "the answer has no text");
  CHECK(!ai::parse_reply(ai::Style::OpenAi, 404, R"({"error":{"message":"The model does not exist"}})", text, err));
  CHECK(err == "the service answered 404: The model does not exist");
  CHECK(!ai::parse_reply(ai::Style::OpenAi, 500, R"({"error":"boom"})", text, err) && err == "the service answered 500: boom");
  // Gemini
  CHECK(ai::parse_reply(ai::Style::Gemini, 200, R"({"candidates":[{"content":{"parts":[{"text":"a"},{"text":"b"}]}}]})", text, err) && text == "ab");
  CHECK(!ai::parse_reply(ai::Style::Gemini, 200, R"({"candidates":[{"finishReason":"SAFETY"}]})", text, err));
  // a long error text from a service is cut
  const std::string longmsg = R"({"error":{"message":")" + std::string(1000, 'e') + "\"}}";
  CHECK(!ai::parse_reply(ai::Style::OpenAi, 400, longmsg, text, err) && err.size() < 340);

  CHECK(ai::scrub(std::string("bad key ") + kKey + " and again " + kKey, kKey) == "bad key *** and again ***");
  CHECK(ai::scrub("nothing here", kKey) == "nothing here");
  CHECK(ai::scrub("abc", "") == "abc" && ai::scrub("abc", "b") == "abc");  // too short to be a key: left alone
}

void test_client() {
  auto secrets = std::make_shared<MemorySecretStore>();
  auto net = std::make_shared<Fake>();
  ai::Config c;
  c.provider = "claude";
  ai::Client client(c, secrets, net);
  CHECK(client.display_name() == "Claude (claude-opus-5-6)");
  std::string text, err;
  // no key stored: nothing is sent
  CHECK(!client.ask({"s", "u"}, text, err) && err == "no API key is stored for this service" && net->seen.empty());
  CHECK(secrets->set(ai::secret_name("claude"), kKey));
  net->next.status = 200;
  net->next.body = R"({"content":[{"type":"text","text":"ok"}],"stop_reason":"end_turn"})";
  CHECK(client.ask({"s", "u"}, text, err, 4000) && text == "ok");
  CHECK(net->seen.size() == 1 && header(net->seen[0], "x-api-key") == kKey && net->seen[0].timeout_ms == 4000);
  // a service that echoes the key in its error, and a transport error that names it: the key never reaches the caller
  net->next.status = 401;
  net->next.body = std::string(R"({"error":{"message":"bad key )") + kKey + "\"}}";
  CHECK(!client.ask({"s", "u"}, text, err));
  CHECK(err.find(kKey) == std::string::npos && err.find("***") != std::string::npos);
  net->next = metadata::HttpResponse{};
  net->next.error = std::string("could not send ") + kKey;
  CHECK(!client.ask({"s", "u"}, text, err) && err == "could not send ***");
  net->next.error.clear();
  CHECK(!client.ask({"s", "u"}, text, err) && err == "no answer");
  // the key is read for every request: removing it stops the next one
  CHECK(secrets->erase(ai::secret_name("claude")) && !secrets->has(ai::secret_name("claude")));
  const std::size_t sent = net->seen.size();
  CHECK(!client.ask({"s", "u"}, text, err) && net->seen.size() == sent);
  c.model = "claude-sonnet-5-6";
  CHECK(ai::Client(c, secrets, net).display_name() == "Claude (claude-sonnet-5-6)");
  c = ai::Config{};
  c.provider = "openai";
  CHECK(ai::Client(c, secrets, net).display_name() == "OpenAI");
}

void test_settings() {
  Library lib(temp_db("deckhand_test_ai.db"));
  CHECK(!ai::enabled(lib));  // off until the user switches it on
  ai::set_enabled(lib, true);
  CHECK(ai::enabled(lib));
  ai::Config c;
  c.provider = "compatible";
  c.model = " my-model ";
  c.base_url = "https://llm.example.org/v1/";
  ai::save_config(lib, c);
  const ai::Config back = ai::load_config(lib, "compatible");
  CHECK(back.provider == "compatible" && back.model == "my-model" && back.base_url == "https://llm.example.org/v1");
  CHECK(ai::load_config(lib, "claude").model.empty());
  for (int d = 0; d < 4; ++d) CHECK(ai::deck_agent(lib, d).empty());  // the built-in rules
  ai::set_deck_agent(lib, 1, "claude");
  ai::set_deck_agent(lib, 2, "nobody");  // not a service: stays with the rules
  CHECK(ai::deck_agent(lib, 0).empty() && ai::deck_agent(lib, 1) == "claude" && ai::deck_agent(lib, 2).empty());
  CHECK(lib.setting("ai.deck2.agent") == "claude");
  ai::set_deck_agent(lib, 1, "");
  CHECK(ai::deck_agent(lib, 1).empty());

  // Nothing about AI or AutoDJ is in the list of settings that sync between machines, and no setting holds a key.
  for (const std::string& allowed : deckhand::sync::DefaultSettingsAllow())
    for (const char* key : {"ai.enabled", "ai.claude.model", "ai.compatible.base_url", "ai.deck1.agent", "ai.claude.api_key", "autodj.curve", "autodj.minutes"})
      CHECK(std::string(key).compare(0, allowed.size(), allowed) != 0);
  CHECK(lib.setting(ai::secret_name("claude"), "").empty());
}

void test_http() {
  using namespace deckhand::metadata;
  http::Url u;
  CHECK(http::parse_https_url("https://api.example.org/v1/messages", &u));
  const std::string rq = http::build_request(u, "DeckHand/1", "POST", {{"x-api-key", "abc"}, {"Content-Type", "application/json"}}, "{\"a\":1}");
  CHECK(rq.compare(0, 32, "POST /v1/messages HTTP/1.1\r\nHost") == 0);
  CHECK(rq.find("\r\nx-api-key: abc\r\n") != std::string::npos && rq.find("\r\nContent-Length: 7\r\n") != std::string::npos);
  CHECK(rq.size() > 11 && rq.compare(rq.size() - 11, 11, "\r\n\r\n{\"a\":1}") == 0);
  // a line break in a value cannot add a header, nor one in a name; a strange method becomes its letters
  const std::string evil = http::build_request(u, "UA\r\nX-Evil: 1", "po st", {{"x-key", "v\r\nInjected: yes"}, {"bad name:\r\n", "x"}}, "");
  CHECK(evil.find("\r\nX-Evil") == std::string::npos && evil.find("\r\nInjected") == std::string::npos);
  CHECK(evil.find("\r\nx-key: vInjected: yes\r\n") != std::string::npos && evil.find("\r\nbadname: x\r\n") != std::string::npos);
  CHECK(evil.compare(0, 4, "GET ") == 0);  // no capital letters left: the default
  CHECK(http::build_request(u, "UA", "POST", {}, "").find("Content-Length: 0\r\n") != std::string::npos);
  // the plain GET of the metadata lookups is unchanged
  CHECK(http::build_request(u, "UA").find("Content-Length") == std::string::npos);
  CHECK(http::build_request(u, "UA", "GET", {}, "") == http::build_request(u, "UA"));
}

void test_secret_store() {
  MemorySecretStore s;
  CHECK(s.available() && !s.has("a") && !s.get("a"));
  CHECK(s.set("a", "one") && s.has("a") && *s.get("a") == "one");
  CHECK(s.set("a", "two") && *s.get("a") == "two");
  CHECK(s.erase("a") && !s.has("a") && s.erase("a"));

  // The real store of this machine, only on request: a round trip under a name nothing else uses.
  const char* on = std::getenv("DECKHAND_TEST_KEYCHAIN");
  if (!on || std::string(on) != "1") return;
  const std::shared_ptr<SecretStore> sys = make_system_secret_store("org.deckhand.DeckHand.test");
  CHECK(sys != nullptr);
  if (!sys->available()) return;
  const std::string name = "test.round_trip";
  CHECK(sys->erase(name));
  CHECK(!sys->has(name) && !sys->get(name));
  std::string err;
  CHECK(sys->set(name, "first value", &err));
  CHECK(sys->has(name) && sys->get(name) && *sys->get(name) == "first value");
  CHECK(sys->set(name, "second", &err) && *sys->get(name) == "second");
  CHECK(sys->erase(name) && !sys->has(name) && sys->erase(name));
  std::printf("test_ai: system secret store round trip ok\n");
}

}  // namespace

int main() {
  test_providers();
  test_requests();
  test_replies();
  test_client();
  test_settings();
  test_http();
  test_secret_store();
  std::printf("test_ai: ok\n");
  return 0;
}
