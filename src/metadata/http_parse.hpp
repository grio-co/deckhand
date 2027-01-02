#pragma once
// Pure HTTP/1.1 pieces of the HTTPS client, testable without a socket.
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace deckhand::metadata::http {

struct Url {
  std::string host, target;  // target = path and query, starts with '/'
  int port = 443;
};
// https URLs only; no user info; host letters, digits, '.' and '-'.
bool parse_https_url(const std::string& url, Url* out);
std::string build_request(const Url& u, const std::string& user_agent);
// The same with a method, extra header lines and a body (Content-Length is added when the body is not empty or the method
// is not GET). Line breaks are taken out of names and values, so a value can never add a header of its own.
std::string build_request(const Url& u, const std::string& user_agent, const std::string& method,
                          const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body);

struct Head {
  int status = 0;
  std::map<std::string, std::string> headers;  // lower-case names
};
// `raw` is everything before the blank line.
bool parse_head(const std::string& raw, Head* out);
// Decodes a complete chunked body. False when malformed or longer than `cap`; *complete tells whether the last chunk was seen.
bool decode_chunked(const std::string& in, std::string* out, std::size_t cap, bool* complete);
// Absolute https URL that `location` points to, or "" (other scheme, malformed, or a host that is neither the same one nor
// one of `also` or a sub-domain of one).
std::string resolve_redirect(const Url& base, const std::string& location, const std::vector<std::string>& also = {});

}  // namespace deckhand::metadata::http
