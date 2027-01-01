// A crash report kept on this computer: on a crash a small text file is written into the data folder (signal or
// exception, version, platform, stack addresses). Nothing is ever uploaded. The next start moves it into
// <data>/crash-reports and says where it is.
#pragma once

#include <string>
#include <vector>

namespace deckhand::crash_report {

// The version this build was made with.
const char* app_version();
// Operating system name and version, e.g. "macOS 15.2" or "Windows 10.0.26100".
std::string os_description();

// Installs the handlers. `process` names the program ("app", "engine"). The data folder must exist by the time of a crash.
// The handlers only use what is prepared here, so that they stay safe to run in a broken process.
void install(const std::string& data_dir, const std::string& process);
// Moves the reports left by earlier runs into <data>/crash-reports (the newest ten are kept) and returns their new paths.
std::vector<std::string> take(const std::string& data_dir);

}  // namespace deckhand::crash_report
