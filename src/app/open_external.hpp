// Hands a web page or a folder to the operating system (the model source pages and the models folder).
#pragma once
#include <string>

namespace deckhand {

// Only https pages and existing folders are opened; false when the target is refused or this platform cannot.
bool open_external(const std::string& target);

}  // namespace deckhand
