/* A tiny X11 compositing manager for the headless window check (platform/linux/tests/windows-check.sh): it claims
   _NET_WM_CM_S0 (so the shell sees "a compositor is running"), redirects the top-level windows with the Composite extension
   and blends them over a solid backdrop with XRender every 100 ms, so a screenshot of the root window shows what a real
   compositor would show: ARGB windows with their alpha. Test tool only: no damage tracking, no shapes, no stacking events.
   Build: cc mini-compositor.c -o mini-compositor -lX11 -l:libXrender.so.1 -l:libXcomposite.so.1
   Usage: mini-compositor [RRGGBB backdrop]  (runs until killed) */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrender.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* libXcomposite's headers are not installed in the build image; the three calls are declared here. */
extern void XCompositeRedirectSubwindows(Display*, Window, int update);
extern Pixmap XCompositeNameWindowPixmap(Display*, Window);
enum { kRedirectManual = 1 };

static int ignore_errors(Display* d, XErrorEvent* e) { (void)d; (void)e; return 0; } /* windows come and go under us */

int main(int argc, char** argv) {
  Display* d = XOpenDisplay(NULL);
  if (!d) {
    fprintf(stderr, "mini-compositor: no display\n");
    return 1;
  }
  XSetErrorHandler(ignore_errors);
  const int screen = DefaultScreen(d);
  Window root = RootWindow(d, screen);
  const unsigned long back = argc > 1 ? strtoul(argv[1], NULL, 16) : 0x2a6f97;
  XCompositeRedirectSubwindows(d, root, kRedirectManual);

  char name[32];
  snprintf(name, sizeof name, "_NET_WM_CM_S%d", screen);
  Window owner = XCreateSimpleWindow(d, root, -10, -10, 1, 1, 0, 0, 0);
  XSetSelectionOwner(d, XInternAtom(d, name, False), owner, CurrentTime);

  XRenderPictureAttributes pa;
  pa.subwindow_mode = IncludeInferiors;
  Picture target = XRenderCreatePicture(d, root, XRenderFindVisualFormat(d, DefaultVisual(d, screen)), CPSubwindowMode, &pa);
  XRenderColor bg = {(unsigned short)(((back >> 16) & 255) * 257), (unsigned short)(((back >> 8) & 255) * 257),
                     (unsigned short)((back & 255) * 257), 0xffff};
  const int sw = DisplayWidth(d, screen), sh = DisplayHeight(d, screen);
  for (;;) {
    XRenderFillRectangle(d, PictOpSrc, target, &bg, 0, 0, (unsigned)sw, (unsigned)sh);
    Window r, p, *kids = NULL;
    unsigned n = 0;
    if (XQueryTree(d, root, &r, &p, &kids, &n)) {
      for (unsigned i = 0; i < n; ++i) { /* bottom to top */
        XWindowAttributes a;
        if (kids[i] == owner || !XGetWindowAttributes(d, kids[i], &a) || a.map_state != IsViewable || a.class != InputOutput) continue;
        Pixmap pm = XCompositeNameWindowPixmap(d, kids[i]);
        if (!pm) continue;
        XRenderPictFormat* fmt = XRenderFindVisualFormat(d, a.visual);
        XRenderPictureAttributes none;
        Picture src = XRenderCreatePicture(d, pm, fmt, 0, &none);
        XRenderComposite(d, PictOpOver, src, None, target, 0, 0, 0, 0, a.x, a.y, (unsigned)(a.width + 2 * a.border_width),
                         (unsigned)(a.height + 2 * a.border_width));
        XRenderFreePicture(d, src);
        XFreePixmap(d, pm);
      }
      if (kids) XFree(kids);
    }
    XSync(d, False);
    usleep(100000);
  }
}
