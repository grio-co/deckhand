#pragma once
// Music in a cloud drive, reached through the provider's own app: iCloud Drive, Google Drive, Box and others show their
// files as a folder on this computer. DeckHand does not sign in anywhere and holds no keys; see docs/CLOUD.md.
#include <functional>
#include <string>
#include <vector>

namespace deckhand {

struct CloudPlace {
  std::string name;  // what the user calls it: "Google Drive"
  std::string path;  // the folder that holds its files, '/' separators
};

// The cloud drives set up on this computer, by name. On a Mac every app that uses the system's cloud folders is found,
// known to DeckHand or not; elsewhere, and for older apps, the usual folder names are looked for in `home`.
std::vector<CloudPlace> cloud_places(const std::string& home);

// The cloud drive a path belongs to ("" = none), judged by the path alone: nothing is opened, the file need not exist.
std::string cloud_provider_of(const std::string& path, const std::string& home);

// True when the file's contents are not on this computer: opening it would download it. Asking does not download it.
// Always false on Linux, whose cloud folders do not say.
bool cloud_only(const std::string& path);
// Tests only: decides cloud_only() instead of the system (empty = the system again).
void set_cloud_only_for_testing(std::function<bool(const std::string&)> probe);

// A prefilled page where the user can ask for another provider. Nothing is sent until they submit it there.
std::string cloud_request_url();

}  // namespace deckhand
