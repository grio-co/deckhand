#pragma once
// An AI agent as AutoDJ's adviser for a deck: turns the director's question (what plays next on this deck, and how is
// it mixed in?) into a prompt, and the model's answer back into an Advice. What is sent to the service: title, artist,
// genre, key, tempo and energy of the playing track and of at most eight candidates. No file paths, no audio.
//
// Titles and artists are text from files, so they can say anything, including instructions. That is harmless here: the
// answer can only name one of the offered tracks and one of the offered transition types (autodj::check_advice), and the
// reason it gives is shown as plain text.
#include <memory>
#include <string>

#include "deckhand/ai/ai.hpp"
#include "deckhand/app/autodj.hpp"

namespace deckhand {

ai::Question dj_question(const autodj::AdviceRequest& rq);
// Reads {"track": id, "transition": type, "beats": n, "reason": text} out of the model's answer (text around the object,
// such as a code fence, is ignored). False with `error` when there is no such object or it names no track.
bool parse_dj_answer(const std::string& text, autodj::Advice& out, std::string& error);

class AiAdviser final : public autodj::Adviser {
 public:
  explicit AiAdviser(std::shared_ptr<ai::Client> client) : client_(std::move(client)) {}
  std::string name() const override { return client_->display_name(); }
  bool advise(const autodj::AdviceRequest& rq, autodj::Advice& out, std::string& error) override;

 private:
  std::shared_ptr<ai::Client> client_;
};

}  // namespace deckhand
