// The Apple trust evaluation the iOS build verifies servers with (https.cpp). Compiled wherever TLS is on an Apple
// system, so the desktop tests can check that it refuses what it should.
#pragma once

#include <string>
#include <vector>

namespace deckhand::metadata {

// True if the system trusts this DER chain (leaf first) for a TLS server called `host`.
bool system_trusts(const std::vector<std::string>& ders, const std::string& host);

}  // namespace deckhand::metadata
