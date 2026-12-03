// The fixture module's NSView on macOS (plain C functions, no ARC: retain counts are explicit).
#import <AppKit/AppKit.h>

extern "C" {
void* dh_fixture_nsview_create(int w, int h) {
  NSView* v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];  // +1
  v.identifier = @"dh-fixture-editor-view";
  return (void*)v;
}
void dh_fixture_nsview_attach(void* parent, void* view) { [(NSView*)parent addSubview:(NSView*)view]; }
void dh_fixture_nsview_detach(void* view) {
  NSView* v = (NSView*)view;
  [v removeFromSuperview];
  [v release];
}
void dh_fixture_nsview_resize(void* view, int w, int h) { [(NSView*)view setFrameSize:NSMakeSize(w, h)]; }
}
