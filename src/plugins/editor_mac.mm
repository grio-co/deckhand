// Plug-in windows on macOS: one floating utility panel per open editor, in whichever process hosts the plug-in instance
// (the engine helper normally). Everything that touches AppKit or the plug-in's view runs on the process's main thread;
// other threads hand work over with dispatch_async and wait with a deadline (never forever). Audio never gets here.
#include <TargetConditionals.h>
#if TARGET_OS_OSX && !defined(DECKHAND_PLUGINS_DISABLED)

#import <AppKit/AppKit.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "deckhand/plugins/editor.hpp"

namespace dp = deckhand::plugins;

@class DhEditorDelegate;

namespace {

struct Entry {
  dp::PluginInstance* inst = nullptr;
  std::unique_ptr<dp::PluginEditor> ed;
  NSPanel* panel = nil;
  NSView* container = nil;
  DhEditorDelegate* delegate = nil;
  std::string title;
  bool resizable = false;
  bool applying = false;  // inside a resize we caused (do not echo it back to the plug-in)
};

std::mutex g_mx;  // g_open, g_sink, g_off
std::set<const dp::PluginInstance*> g_open;
std::function<void(const dp::PluginInstance*, dp::EditorEvent)> g_sink;
int g_off = -1;  // -1: from the environment

// Main thread only.
std::map<const dp::PluginInstance*, std::unique_ptr<Entry>> g_entries;
bool g_app_ready = false;

bool on_main() { return pthread_main_np() != 0; }

void emit(const dp::PluginInstance* inst, dp::EditorEvent ev) {
  std::function<void(const dp::PluginInstance*, dp::EditorEvent)> s;
  {
    std::lock_guard<std::mutex> lk(g_mx);
    s = g_sink;
  }
  if (s) s(inst, ev);
}

bool env_offscreen() {
  const char* e = std::getenv("DECKHAND_EDITOR_OFFSCREEN");
  return e && *e && std::string(e) != "0";
}

// Runs `fn` on the main thread and waits up to `ms`. `fn` must only touch state it owns through shared_ptr (a late job is
// cancelled, and the caller's stack is gone by then). Returns false on timeout.
struct Job {
  std::mutex mx;
  std::condition_variable cv;
  bool done = false, cancelled = false;
};
template <class F>
bool run_on_main(F fn, int ms) {
  if (on_main()) {
    fn();
    return true;
  }
  auto job = std::make_shared<Job>();
  dispatch_async(dispatch_get_main_queue(), ^{
    {
      std::lock_guard<std::mutex> lk(job->mx);
      if (job->cancelled) return;
    }
    fn();
    std::lock_guard<std::mutex> lk(job->mx);
    job->done = true;
    job->cv.notify_all();
  });
  std::unique_lock<std::mutex> lk(job->mx);
  if (!job->cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return job->done; })) {
    job->cancelled = true;
    return false;
  }
  return true;
}

void ensure_app(bool offscreen) {
  if (g_app_ready) return;
  [NSApplication sharedApplication];
  // Only now does the faceless helper become an application with windows: accessory = no Dock icon, no menu bar, never the
  // frontmost app by itself. Offscreen (tests): prohibited, so not even a Dock tile appears.
  [NSApp setActivationPolicy:offscreen ? NSApplicationActivationPolicyProhibited : NSApplicationActivationPolicyAccessory];
  [NSApp finishLaunching];
  g_app_ready = true;
}

dp::EditorSize content_size(NSWindow* w) {
  const NSRect r = [w contentRectForFrameRect:[w frame]];
  return {(int)std::lround(r.size.width), (int)std::lround(r.size.height)};
}

void set_content(Entry& e, dp::EditorSize s) {
  e.applying = true;
  [e.panel setContentSize:NSMakeSize(s.width, s.height)];
  e.applying = false;
}

void teardown(Entry& e) {
  e.inst->set_edit_listener({});
  e.ed->on_plugin_resize = nullptr;
  [e.panel setDelegate:nil];
  [e.panel orderOut:nil];
  e.ed->close();  // the plug-in's view goes first (VST3 removed(), AU view released)
  e.ed.reset();
  [e.panel close];
  e.panel = nil;
  e.container = nil;
  e.delegate = nil;
}

// Main thread. `notify`: tell the sink.
void close_entry(const dp::PluginInstance* inst, dp::EditorEvent why, bool notify) {
  auto it = g_entries.find(inst);
  if (it == g_entries.end()) return;
  std::unique_ptr<Entry> e = std::move(it->second);
  g_entries.erase(it);
  {
    std::lock_guard<std::mutex> lk(g_mx);
    g_open.erase(inst);
  }
  teardown(*e);
  e.reset();
  if (notify) emit(inst, why);
}

}  // namespace

@interface DhEditorDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) const dp::PluginInstance* inst;
@end

@implementation DhEditorDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
  // Never tear a window down from inside its own close: do it on the next turn and keep this one alive until then.
  const dp::PluginInstance* inst = self.inst;
  dispatch_async(dispatch_get_main_queue(), ^{
    close_entry(inst, dp::EditorEvent::ClosedByUser, true);
  });
  return NO;
}
- (NSSize)windowWillResize:(NSWindow*)sender toSize:(NSSize)frameSize {
  auto it = g_entries.find(self.inst);
  if (it == g_entries.end() || !it->second->ed) return frameSize;
  Entry& e = *it->second;
  if (e.applying) return frameSize;
  const NSRect cr = [sender contentRectForFrameRect:NSMakeRect(0, 0, frameSize.width, frameSize.height)];
  const dp::EditorSize c = e.ed->constrain({(int)std::lround(cr.size.width), (int)std::lround(cr.size.height)});
  return [sender frameRectForContentRect:NSMakeRect(0, 0, c.width, c.height)].size;
}
- (void)windowDidResize:(NSNotification*)n {
  auto it = g_entries.find(self.inst);
  if (it == g_entries.end() || !it->second->ed) return;
  Entry& e = *it->second;
  if (e.applying) return;
  e.applying = true;
  e.ed->host_resized(content_size(e.panel));
  e.applying = false;
}
@end

namespace deckhand::plugins {

bool editors_supported() { return true; }
std::string editors_unsupported_reason() { return {}; }

bool editor_offscreen() {
  std::lock_guard<std::mutex> lk(g_mx);
  return g_off < 0 ? env_offscreen() : g_off != 0;
}
void set_editor_offscreen(bool on) {
  std::lock_guard<std::mutex> lk(g_mx);
  g_off = on ? 1 : 0;
}

void set_editor_event_sink(std::function<void(const PluginInstance*, EditorEvent)> sink) {
  std::lock_guard<std::mutex> lk(g_mx);
  g_sink = std::move(sink);
}

bool editor_is_open(const PluginInstance* inst) {
  std::lock_guard<std::mutex> lk(g_mx);
  return g_open.count(inst) != 0;
}
int editor_open_count() {
  std::lock_guard<std::mutex> lk(g_mx);
  return (int)g_open.size();
}

bool editor_open(PluginInstance* inst, const std::string& title, std::string* err) {
  if (!inst) {
    if (err) *err = "no plug-in";
    return false;
  }
  struct R {
    bool ok = false;
    std::string err;
  };
  auto r = std::make_shared<R>();
  const bool off = editor_offscreen();
  const bool answered = run_on_main(
      [inst, title, off, r] {
        auto have = g_entries.find(inst);
        if (have != g_entries.end()) {  // already open: bring it forward
          if (!off) [have->second->panel orderFrontRegardless];
          r->ok = true;
          return;
        }
        @autoreleasepool {
          std::string e;
          std::unique_ptr<PluginEditor> ed = inst->create_editor(&e);
          if (!ed) {
            r->err = e.empty() ? "this plug-in has no window" : e;
            return;
          }
          EditorSize sz = ed->size();
          if (sz.width < 16 || sz.height < 16) sz = {480, 320};
          ensure_app(off);
          auto en = std::make_unique<Entry>();
          en->inst = inst;
          en->title = title;
          en->resizable = ed->resizable();
          NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskUtilityWindow | NSWindowStyleMaskNonactivatingPanel;
          if (en->resizable) mask |= NSWindowStyleMaskResizable;
          NSPanel* p = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, sz.width, sz.height) styleMask:mask backing:NSBackingStoreBuffered defer:YES];
          p.releasedWhenClosed = NO;
          p.floatingPanel = YES;
          p.hidesOnDeactivate = NO;
          p.becomesKeyOnlyIfNeeded = YES;
          p.title = [NSString stringWithUTF8String:title.c_str()];
          NSView* c = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, sz.width, sz.height)];
          c.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
          p.contentView = c;
          DhEditorDelegate* d = [[DhEditorDelegate alloc] init];
          d.inst = inst;
          p.delegate = d;
          en->panel = p;
          en->container = c;
          en->delegate = d;
          Entry* raw = en.get();
          ed->on_plugin_resize = [raw](EditorSize want) -> EditorSize {
            if (raw->applying || !raw->panel) return want;
            set_content(*raw, want);
            return content_size(raw->panel);
          };
          std::string aerr;
          if (!ed->attach((__bridge void*)c, &aerr)) {
            r->err = aerr.empty() ? "the plug-in refused to show its window" : aerr;
            ed->close();
            [p setDelegate:nil];
            [p close];
            return;
          }
          en->ed = std::move(ed);
          // The plug-in may have set its own size while attaching.
          const EditorSize after = en->ed->size();
          if (after.width >= 16 && after.height >= 16 && after != sz) set_content(*en, after);
          {
            std::lock_guard<std::mutex> lk(g_mx);
            g_open.insert(inst);
          }
          g_entries[inst] = std::move(en);
          inst->set_edit_listener([inst] { emit(inst, EditorEvent::Edited); });
          if (!off) {
            static int cascade = 0;
            [p center];
            NSPoint o = p.frame.origin;
            o.x += 28 * (cascade % 6);
            o.y -= 28 * (cascade % 6);
            ++cascade;
            [p setFrameOrigin:o];
            [p orderFrontRegardless];
          }
          r->ok = true;
        }
      },
      kEditorMainThreadWaitMs);
  if (!answered) {
    if (err) *err = "the plug-in window could not be opened: the process's main thread did not answer in time";
    return false;
  }
  if (!r->ok && err) *err = r->err;
  return r->ok;
}

bool editor_close(PluginInstance* inst) {
  if (!editor_is_open(inst)) return true;
  const bool answered = run_on_main([inst] { close_entry(inst, EditorEvent::ClosedByHost, true); }, kEditorMainThreadWaitMs);
  return answered && !editor_is_open(inst);
}

void editor_close_all() {
  std::vector<const PluginInstance*> all;
  {
    std::lock_guard<std::mutex> lk(g_mx);
    all.assign(g_open.begin(), g_open.end());
  }
  if (all.empty()) return;
  run_on_main(
      [all] {
        for (const PluginInstance* i : all) close_entry(i, EditorEvent::ClosedByHost, true);
      },
      kEditorMainThreadWaitMs);
}

bool editor_user_close(PluginInstance* inst) {
  auto ok = std::make_shared<bool>(false);
  run_on_main(
      [inst, ok] {
        auto it = g_entries.find(inst);
        if (it == g_entries.end()) return;
        [it->second->delegate windowShouldClose:it->second->panel];
        *ok = true;
      },
      kEditorMainThreadWaitMs);
  return *ok;
}

EditorWindowInfo editor_window_info(const PluginInstance* inst) {
  auto r = std::make_shared<EditorWindowInfo>();
  if (!editor_is_open(inst)) return *r;
  run_on_main(
      [inst, r] {
        auto it = g_entries.find(inst);
        if (it == g_entries.end()) return;
        Entry& e = *it->second;
        r->open = true;
        r->visible = [e.panel isVisible];
        r->content = content_size(e.panel);
        r->resizable = e.resizable;
        r->title = e.title;
        const NSSize mn = [e.panel contentMinSize], mx = [e.panel contentMaxSize];
        r->min = {(int)mn.width, (int)mn.height};
        r->max = {mx.width > 100000 ? 0 : (int)mx.width, mx.height > 100000 ? 0 : (int)mx.height};
      },
      kEditorMainThreadWaitMs);
  return *r;
}

EditorSize editor_resize(PluginInstance* inst, EditorSize want) {
  auto r = std::make_shared<EditorSize>();
  run_on_main(
      [inst, want, r] {
        auto it = g_entries.find(inst);
        if (it == g_entries.end() || !it->second->ed) return;
        Entry& e = *it->second;
        const EditorSize c = e.ed->constrain(want);
        set_content(e, c);
        e.applying = true;
        e.ed->host_resized(c);
        e.applying = false;
        *r = content_size(e.panel);
      },
      kEditorMainThreadWaitMs);
  return *r;
}

void editor_pump(double seconds) {
  if (seconds < 0) seconds = 0;
  @autoreleasepool {
    if (!g_app_ready) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
      return;
    }
    // One wait for an event up to the deadline; the same call services the main dispatch queue and run-loop sources.
    NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:seconds] inMode:NSDefaultRunLoopMode dequeue:YES];
    if (e) [NSApp sendEvent:e];
    [NSApp updateWindows];
  }
}

namespace detail {
void editor_release(const PluginInstance* inst) {
  if (!editor_is_open(inst)) return;
  run_on_main([inst] { close_entry(inst, EditorEvent::ClosedByHost, true); }, kEditorMainThreadWaitMs);
}
}  // namespace detail

}  // namespace deckhand::plugins

#endif
