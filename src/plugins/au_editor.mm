// Audio Unit windows: the unit's own view, as a view controller (AUv3, kAudioUnitProperty_RequestViewController) or a Cocoa
// view factory (AUv2, kAudioUnitProperty_CocoaUI). Main thread only. A unit with neither has no window ("this plug-in has no
// window"); the chain editor's generic parameter list remains the way to edit it.
#include <TargetConditionals.h>
#if TARGET_OS_OSX && !defined(DECKHAND_PLUGINS_DISABLED)

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AUCocoaUIView.h>

#include <chrono>
#include <cmath>
#include <vector>

#include "backend.hpp"

@interface DhAuFrameWatcher : NSObject
@property(nonatomic, copy) void (^onFrame)(void);
@end
@implementation DhAuFrameWatcher
- (void)frameChanged:(NSNotification*)n {
  if (self.onFrame) self.onFrame();
}
@end

namespace deckhand::plugins {
namespace {

class AuEditor final : public PluginEditor {
 public:
  AuEditor(NSView* view, NSViewController* vc) : view_(view), vc_(vc) {
    const NSSize s = view_.frame.size;
    size_ = {(int)std::lround(s.width), (int)std::lround(s.height)};
    if (size_.width < 1 || size_.height < 1) {
      const NSSize pref = vc_ ? vc_.preferredContentSize : NSZeroSize;
      size_ = {(int)std::lround(pref.width), (int)std::lround(pref.height)};
    }
    resizable_ = (view_.autoresizingMask & (NSViewWidthSizable | NSViewHeightSizable)) != 0;
  }
  ~AuEditor() override { close(); }

  bool attach(void* parent, std::string* err) override {
    NSView* p = (__bridge NSView*)parent;
    if (!p || !view_) {
      if (err) *err = "no window to put the plug-in view into";
      return false;
    }
    view_.frame = NSMakeRect(0, 0, size_.width > 0 ? size_.width : view_.frame.size.width, size_.height > 0 ? size_.height : view_.frame.size.height);
    if (resizable_) view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [p addSubview:view_];
    watcher_ = [[DhAuFrameWatcher alloc] init];
    __weak NSView* wv = view_;
    AuEditor* self = this;
    watcher_.onFrame = ^{
      NSView* v = wv;
      if (!v || self->in_host_) return;
      const NSSize s = v.frame.size;
      const EditorSize n{(int)std::lround(s.width), (int)std::lround(s.height)};
      if (n == self->size_ || n.width < 1 || n.height < 1) return;
      self->size_ = n;
      if (self->on_plugin_resize) self->on_plugin_resize(n);  // the window follows the view
    };
    view_.postsFrameChangedNotifications = YES;
    [[NSNotificationCenter defaultCenter] addObserver:watcher_ selector:@selector(frameChanged:) name:NSViewFrameDidChangeNotification object:view_];
    return true;
  }
  EditorSize size() const override { return size_; }
  bool resizable() const override { return resizable_; }
  void host_resized(EditorSize s) override {
    if (!view_) return;
    in_host_ = true;
    size_ = s;
    if (view_.superview) view_.frame = NSMakeRect(0, 0, s.width, s.height);
    in_host_ = false;
  }
  void close() override {
    if (watcher_) {
      watcher_.onFrame = nil;
      [[NSNotificationCenter defaultCenter] removeObserver:watcher_];
      watcher_ = nil;
    }
    if (view_) {
      [view_ removeFromSuperview];
      view_ = nil;
    }
    vc_ = nil;
  }

 private:
  NSView* view_ = nil;
  NSViewController* vc_ = nil;
  DhAuFrameWatcher* watcher_ = nil;
  EditorSize size_{};
  bool resizable_ = false, in_host_ = false;
};

bool has_prop(AudioUnit u, AudioUnitPropertyID id, UInt32* size = nullptr) {
  UInt32 sz = 0;
  Boolean w = false;
  if (AudioUnitGetPropertyInfo(u, id, kAudioUnitScope_Global, 0, &sz, &w) != noErr) return false;
  if (size) *size = sz;
  return true;
}

}  // namespace

EditorSupport au_editor_support(void* unit, std::string* reason) {
  AudioUnit u = (AudioUnit)unit;
  if (!u) {
    if (reason) *reason = "no plug-in";
    return EditorSupport::No;
  }
  UInt32 sz = 0;
  if (has_prop(u, kAudioUnitProperty_CocoaUI, &sz) && sz >= sizeof(AudioUnitCocoaViewInfo)) return EditorSupport::Yes;
  if (has_prop(u, kAudioUnitProperty_RequestViewController)) return EditorSupport::Maybe;  // answered only by asking (main thread)
  if (reason) *reason = "this plug-in has no window";
  return EditorSupport::No;
}

std::unique_ptr<PluginEditor> au_make_editor(void* unit, std::string* err) {
  AudioUnit u = (AudioUnit)unit;
  auto fail = [&](const char* m) -> std::unique_ptr<PluginEditor> {
    if (err) *err = m;
    return nullptr;
  };
  if (!u) return fail("no plug-in");
  @autoreleasepool {
    // 1. AUv2 Cocoa view factory
    UInt32 sz = 0;
    if (has_prop(u, kAudioUnitProperty_CocoaUI, &sz) && sz >= sizeof(AudioUnitCocoaViewInfo)) {
      std::vector<unsigned char> buf(sz);
      if (AudioUnitGetProperty(u, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, buf.data(), &sz) == noErr) {
        AudioUnitCocoaViewInfo* info = reinterpret_cast<AudioUnitCocoaViewInfo*>(buf.data());
        NSURL* url = (__bridge_transfer NSURL*)info->mCocoaAUViewBundleLocation;
        NSString* cls = (__bridge_transfer NSString*)info->mCocoaAUViewClass[0];
        NSBundle* b = url ? [NSBundle bundleWithURL:url] : nil;
        Class c = (b && cls && [b load]) ? [b classNamed:cls] : Nil;
        if (c) {
          id factory = [[c alloc] init];
          if ([factory respondsToSelector:@selector(uiViewForAudioUnit:withSize:)]) {
            NSView* v = [factory uiViewForAudioUnit:u withSize:NSMakeSize(0, 0)];
            if (v) return std::make_unique<AuEditor>(v, nil);
          }
        }
        return fail("this plug-in's window could not be created");
      }
    }
    // 2. AUv3 view controller; the answer may come later on the main thread, so run the loop for it
    if (has_prop(u, kAudioUnitProperty_RequestViewController)) {
      __block NSViewController* got = nil;
      __block bool done = false;
      void (^cb)(NSViewController*) = ^(NSViewController* vc) {
        got = vc;
        done = true;
      };
      const OSStatus st = AudioUnitSetProperty(u, kAudioUnitProperty_RequestViewController, kAudioUnitScope_Global, 0, &cb, sizeof cb);
      if (st == noErr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (!done && std::chrono::steady_clock::now() < deadline) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        if (!done) return fail("this plug-in's window did not appear in time");
        if (got && got.view) return std::make_unique<AuEditor>(got.view, got);
      }
    }
  }
  return fail("this plug-in has no window");
}

}  // namespace deckhand::plugins

#endif
