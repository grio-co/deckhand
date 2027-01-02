#include "deckhand/stems/queue.hpp"

#include <chrono>

#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace deckhand::stems {

const char* job_state_name(JobState s) {
  switch (s) {
    case JobState::Queued: return "queued";
    case JobState::Loading: return "loading";
    case JobState::Running: return "running";
    case JobState::Done: return "done";
    case JobState::AlreadyCached: return "cached";
    case JobState::Failed: return "failed";
    case JobState::Cancelled: return "cancelled";
  }
  return "?";
}

namespace {
void lower_thread_priority() {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);  // not BACKGROUND: that stalls entirely on a busy Mac
#elif defined(_WIN32)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
  setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 15);  // per-thread nice on Linux
#endif
}
}  // namespace

StemQueue::StemQueue(StemCache& cache, std::string model_id, ModelFactory factory, QueueOptions opt)
    : cache_(cache), model_id_(std::move(model_id)), factory_(std::move(factory)), opt_(std::move(opt)) {
  worker_ = std::thread([this] { run(); });
}

StemQueue::~StemQueue() {
  quit_ = true;
  paused_ = false;
  {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& j : todo_) j->cancel = true;
    if (running_) running_->cancel = running_->abort = true;
    apply_locked();
  }
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

std::uint64_t StemQueue::enqueue(JobSpec spec) {
  auto j = std::make_shared<Job>();
  std::uint64_t id;
  {
    std::lock_guard<std::mutex> g(mu_);
    id = next_id_++;
    j->info.id = id;
    j->info.label = spec.label;
    j->spec = std::move(spec);
    todo_.push_back(j);
    all_.push_back(j);
    apply_locked();
  }
  cv_.notify_all();
  return id;
}

bool StemQueue::cancel(std::uint64_t id) {
  std::lock_guard<std::mutex> g(mu_);
  for (auto& j : all_)
    if (j->info.id == id && !j->info.finished()) {
      j->cancel = j->abort = true;
      cv_.notify_all();
      return true;
    }
  return false;
}
void StemQueue::cancel_all() {
  std::lock_guard<std::mutex> g(mu_);
  for (auto& j : all_)
    if (!j->info.finished()) j->cancel = j->abort = true;
  cv_.notify_all();
}
void StemQueue::pause() {
  std::lock_guard<std::mutex> g(mu_);
  paused_ = true;
  apply_locked();
}
void StemQueue::resume() {
  std::lock_guard<std::mutex> g(mu_);
  paused_ = false;
  apply_locked();
}
void StemQueue::set_hold(bool hold) {
  std::lock_guard<std::mutex> g(mu_);
  held_ = hold;
  apply_locked();
}
void StemQueue::set_urgent(std::uint64_t id, bool urgent) {
  std::lock_guard<std::mutex> g(mu_);
  for (auto& j : all_)
    if (j->info.id == id) j->spec.urgent = urgent;
  apply_locked();
}

void StemQueue::apply_locked() {  // mu_ held
  if (running_ && !running_->info.finished()) {
    const bool held = held_ && !running_->spec.urgent;
    running_->blocked = !quit_ && (paused_ || held);
    if (held && !paused_)
      for (const auto& j : todo_)
        if (j->spec.urgent && !j->cancel) running_->abort = true;  // make room: it goes back into the queue
  }
  cv_.notify_all();
}

bool StemQueue::runnable_locked(const Job& j) const { return !paused_ && (j.cancel || !held_ || j.spec.urgent); }

// The job to run now: the first urgent one, else the first that may run; todo_.end() when there is none.
std::deque<std::shared_ptr<StemQueue::Job>>::iterator StemQueue::next_locked() {
  auto pick = todo_.end();
  for (auto it = todo_.begin(); it != todo_.end(); ++it) {
    if (!runnable_locked(**it)) continue;
    if ((*it)->spec.urgent) return it;
    if (pick == todo_.end()) pick = it;
  }
  return pick;
}

JobInfo StemQueue::job(std::uint64_t id) const {
  std::lock_guard<std::mutex> g(mu_);
  for (auto& j : all_) if (j->info.id == id) return j->info;
  return JobInfo{};
}
std::vector<JobInfo> StemQueue::jobs() const {
  std::lock_guard<std::mutex> g(mu_);
  std::vector<JobInfo> v;
  for (auto& j : all_) v.push_back(j->info);
  return v;
}
std::size_t StemQueue::pending() const {
  std::lock_guard<std::mutex> g(mu_);
  return todo_.size() + (running_ ? 1 : 0);
}
bool StemQueue::wait_idle(int timeout_ms) {
  std::unique_lock<std::mutex> lk(mu_);
  return idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return todo_.empty() && !running_; });
}
void StemQueue::set_on_change(std::function<void(const JobInfo&)> fn) {
  std::lock_guard<std::mutex> g(mu_);
  on_change_ = std::move(fn);
}

void StemQueue::update(Job& j, const std::function<void(JobInfo&)>& f) {
  JobInfo copy;
  std::function<void(const JobInfo&)> cb;
  {
    std::lock_guard<std::mutex> g(mu_);
    f(j.info);
    copy = j.info;
    cb = on_change_;
  }
  if (cb) cb(copy);
}

void StemQueue::run() {
  if (opt_.low_priority) lower_thread_priority();
  std::unique_ptr<StemModel> model;
  for (;;) {
    std::shared_ptr<Job> j;
    {
      std::unique_lock<std::mutex> lk(mu_);
      running_.reset();
      if (todo_.empty()) {
        model.reset();  // idle: give the memory back
        idle_cv_.notify_all();
      }
      cv_.wait(lk, [&] { return quit_ || next_locked() != todo_.end(); });
      if (quit_ && todo_.empty()) return;
      const auto it = next_locked();
      if (it == todo_.end()) continue;
      j = *it;
      todo_.erase(it);
      running_ = j;
      j->abort = j->cancel.load();
      apply_locked();
    }
    // Puts a job that made room for an urgent one back at the front, to start over later.
    auto requeue = [&] {
      update(*j, [](JobInfo& i) { i.state = JobState::Queued; i.progress = 0; });
      std::lock_guard<std::mutex> g(mu_);
      todo_.push_front(j);
      running_.reset();
    };
    auto finish = [&](JobState st, const std::string& err = {}) {
      update(*j, [&](JobInfo& i) { i.state = st; i.error = err; if (st == JobState::Done || st == JobState::AlreadyCached) i.progress = 1; });
    };
    if (j->cancel) { finish(JobState::Cancelled); continue; }
    auto t0 = std::chrono::steady_clock::now();
    update(*j, [](JobInfo& i) { i.state = JobState::Loading; });
    Audio audio;
    std::string err;
    if (!j->spec.load || !j->spec.load(audio, &err)) { finish(JobState::Failed, err.empty() ? "could not decode audio" : err); continue; }
    if (j->cancel) { finish(JobState::Cancelled); continue; }
    if (j->abort) { requeue(); continue; }
    std::string key = content_key(audio, model_id_);
    update(*j, [&](JobInfo& i) { i.key = key; });
    if (cache_.has_stems(key) && cache_.open(key)) { finish(JobState::AlreadyCached); continue; }  // a damaged file is made again
    if (!model) {
      model = factory_ ? factory_(&err) : nullptr;
      if (!model) { finish(JobState::Failed, err.empty() ? "no model available" : err); continue; }
    }
    update(*j, [](JobInfo& i) { i.state = JobState::Running; });
    SeparateOptions so = opt_.separate;
    so.cancel = &j->abort;
    so.pause = &j->blocked;
    so.progress = [&](float f) { update(*j, [&](JobInfo& i) { i.progress = f * 0.97f; }); };
    SeparateResult r = separate(audio, *model, so);
    audio = Audio();
    if (r.status == SeparateResult::Status::Cancelled) {
      if (j->cancel || quit_) finish(JobState::Cancelled);
      else requeue();
      continue;
    }
    if (r.status != SeparateResult::Status::Ok) { finish(JobState::Failed, r.error); continue; }
    if (!cache_.store(key, r.stems, &err)) { finish(JobState::Failed, err); continue; }
    update(*j, [&](JobInfo& i) { i.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); });
    finish(JobState::Done);
  }
}

}  // namespace deckhand::stems
