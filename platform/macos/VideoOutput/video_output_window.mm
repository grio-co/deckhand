// Output window for the video mix: a resizable window on a chosen display, aspect-fit picture on black, full-screen toggle.
#include <TargetConditionals.h>
#if defined(__APPLE__) && !TARGET_OS_IPHONE
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#include "dh_video_output.h"

@interface DHVideoView : NSView
@end
@implementation DHVideoView
- (instancetype)initWithFrame:(NSRect)r {
  if ((self = [super initWithFrame:r])) {
    self.wantsLayer = YES;
    self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    self.layer.contentsGravity = kCAGravityResizeAspect;
    self.layer.magnificationFilter = kCAFilterLinear;
  }
  return self;
}
- (BOOL)acceptsFirstResponder { return YES; }
- (void)keyDown:(NSEvent*)e {
  if (e.keyCode == 53 && (self.window.styleMask & NSWindowStyleMaskFullScreen)) {  // Escape leaves full screen
    [self.window toggleFullScreen:nil];
  } else {
    [super keyDown:e];
  }
}
@end

static NSWindow* g_window = nil;
static DHVideoView* g_view = nil;
static std::atomic<int> g_open{0}, g_full{0};

@interface DHVideoWindowDelegate : NSObject <NSWindowDelegate>
@end
@implementation DHVideoWindowDelegate
- (void)windowWillClose:(NSNotification*)n { g_open = 0; g_full = 0; g_window = nil; g_view = nil; }
- (void)windowDidEnterFullScreen:(NSNotification*)n { g_full = 1; }
- (void)windowDidExitFullScreen:(NSNotification*)n { g_full = 0; }
@end
static DHVideoWindowDelegate* g_delegate = nil;

static void on_main(void (^block)(void)) {
  if ([NSThread isMainThread]) block();
  else dispatch_async(dispatch_get_main_queue(), block);
}
static void on_main_sync(void (^block)(void)) {
  if ([NSThread isMainThread]) block();
  else dispatch_sync(dispatch_get_main_queue(), block);
}

extern "C" {

int dh_video_output_display_count(void) {
  __block int n = 1;
  on_main_sync(^{ n = static_cast<int>(std::max<NSUInteger>(1, NSScreen.screens.count)); });
  return n;
}

int dh_video_output_open(int display_index) {
  __block int ok = 0;
  on_main_sync(^{
    NSArray<NSScreen*>* screens = NSScreen.screens;
    if (screens.count == 0) return;
    NSScreen* sc = (display_index >= 0 && display_index < (int)screens.count) ? screens[display_index] : screens[0];
    const NSRect vf = sc.visibleFrame;
    if (!g_window) {
      const NSRect r = NSMakeRect(vf.origin.x + vf.size.width * 0.15, vf.origin.y + vf.size.height * 0.15,
                                  vf.size.width * 0.7, vf.size.height * 0.7);
      NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskResizable | NSWindowStyleMaskClosable |
                               NSWindowStyleMaskMiniaturizable;
      g_window = [[NSWindow alloc] initWithContentRect:r styleMask:mask backing:NSBackingStoreBuffered defer:NO screen:sc];
      g_window.title = @"DeckHand Video";
      g_window.releasedWhenClosed = NO;
      g_window.backgroundColor = NSColor.blackColor;
      g_window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
      g_window.contentAspectRatio = NSMakeSize(16, 9);
      g_delegate = [DHVideoWindowDelegate new];
      g_window.delegate = g_delegate;
      g_view = [[DHVideoView alloc] initWithFrame:((NSView*)g_window.contentView).bounds];
      g_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      [g_window.contentView addSubview:g_view];
      [g_window makeKeyAndOrderFront:nil];
    } else {
      if (g_window.styleMask & NSWindowStyleMaskFullScreen) [g_window toggleFullScreen:nil];
      const NSRect r = NSMakeRect(vf.origin.x + vf.size.width * 0.15, vf.origin.y + vf.size.height * 0.15,
                                  vf.size.width * 0.7, vf.size.height * 0.7);
      [g_window setFrame:r display:YES];
      [g_window makeKeyAndOrderFront:nil];
    }
    g_open = 1;
    ok = 1;
  });
  return ok;
}

void dh_video_output_close(void) {
  on_main(^{
    if (g_window) [g_window close];
    g_open = 0;
  });
}

int dh_video_output_is_open(void) { return g_open.load(); }
int dh_video_output_is_fullscreen(void) { return g_full.load(); }

void dh_video_output_set_fullscreen(int on) {
  on_main(^{
    if (!g_window) return;
    const bool is = (g_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if ((on != 0) != is) [g_window toggleFullScreen:nil];
  });
}

void dh_video_output_present(const uint8_t* bgra, int width, int height, int stride) {
  if (!bgra || width <= 0 || height <= 0 || !g_open.load()) return;
  if (stride < width * 4) stride = width * 4;
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CFDataRef data = CFDataCreate(nullptr, bgra, (CFIndex)stride * height);  // copy now: the caller keeps its buffer
  CGDataProviderRef prov = data ? CGDataProviderCreateWithCFData(data) : nullptr;
  CGImageRef img = prov ? CGImageCreate(width, height, 8, 32, stride, cs,
                                        (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst, prov, nullptr, false,
                                        kCGRenderingIntentDefault)
                        : nullptr;
  if (prov) CGDataProviderRelease(prov);
  if (data) CFRelease(data);
  CGColorSpaceRelease(cs);
  if (!img) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (g_view) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      g_view.layer.contents = (__bridge id)img;
      [CATransaction commit];
    }
    CGImageRelease(img);
  });
}

}  // extern "C"
#endif
