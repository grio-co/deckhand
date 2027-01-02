// Settings, Library, "Cloud storage": the cloud drives set up on this computer, adding a music folder from one, and asking for
// a provider that does not work yet (docs/CLOUD.md). DeckHand uses the providers' own apps; it signs in nowhere.
#include <cstdlib>

#include "app_impl.hpp"
#include "open_external.hpp"

namespace deckhand {

void App::draw_cloud_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  ui_heading(x, y, T("settings.cloud"));
  y += 18;
  if (cloud_places_at_ == 0 || now_ - cloud_places_at_ > 10) {  // looks at a few folder names; also finds an app installed meanwhile
#if defined(_WIN32)
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    cloud_places_ = cloud_places(home ? home : "");
    cloud_places_at_ = now_ > 0 ? now_ : 1;
  }
  std::string names;
  for (const CloudPlace& p : cloud_places_)
    if (names.find(p.name) == std::string::npos) names += (names.empty() ? "" : ", ") + p.name;
  const std::string found = names.empty() ? T("settings.cloud_none") : T("settings.cloud_found", {{"names", names}});
  dl_.text(x, y, skin_->fit(found, 12, 0, rw), 12, names.empty() ? th.dim : th.text, Align::Left, rw);
  y += 18;
  dl_.text(x, y, skin_->fit(T("settings.cloud_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 18;
  const float bw = (rw - 4) / 2;
  if (platform_.choose_folder && ui_button({x, y, bw, 24}, T("settings.cloud_add"), false)) choose_music_folder();
  if (ui_button({x + bw + 4, y, bw, 24}, T("settings.cloud_request"), false)) {
    const std::string url = cloud_request_url();
    if (!(platform_.open_external ? platform_.open_external(platform_.user, url.c_str()) : open_external(url))) set_status(url);
  }
  y += 34;
}

}  // namespace deckhand
