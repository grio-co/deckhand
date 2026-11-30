// C interface to the video output window (macOS). Declared apart from capi.h; the integrator may fold it into the shell's
// module map (see docs/VIDEO.md). All functions are callable from any thread: the work is done on the main thread.
#ifndef DH_VIDEO_OUTPUT_H
#define DH_VIDEO_OUTPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Number of displays (always >= 1).
int dh_video_output_display_count(void);
// Opens the output window on display `display_index` (0 = main; out of range falls back to the main one), or brings it to
// that display when already open. 1 on success.
int dh_video_output_open(int display_index);
void dh_video_output_close(void);
int dh_video_output_is_open(void);
// Full screen on or off for the current window.
void dh_video_output_set_fullscreen(int on);
int dh_video_output_is_fullscreen(void);
// Shows one picture: tightly or loosely packed B,G,R,A bytes. The pixels are copied before the call returns. No-op when
// the window is closed.
void dh_video_output_present(const uint8_t* bgra, int width, int height, int stride_bytes);

#ifdef __cplusplus
}
#endif
#endif
