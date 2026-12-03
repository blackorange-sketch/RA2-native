// OpenGL ES / EGL presentation (Android). The game draws into software DirectDraw surfaces; each present posts the
// picture here, and the platform thread (android_main) shows it, letterboxed, with GL. On other builds: stubs.
#pragma once
#include <cstdint>
#include <vector>

namespace gfx
{
#ifdef __ANDROID__
void setWindow(void* aNativeWindow);        // platform thread: window created (non-null) or destroyed (null)
bool ready();                               // a window surface exists
void setFilter(int f);
void setLooper(void* aLooper);                // the platform thread's looper: woken when a new picture arrives
bool pending();                             // a picture is waiting to be shown                      // upscaling: 0 smooth (bilinear), 1 sharp, 2 HQ (bicubic), 3 FSR 1
int width();
int height();
void postOverlay(const uint32_t* rgba, int w, int h);
void postPicture565(const uint16_t* px, int w, int h, int pitch);   // the game's picture (RGB565, any thread)   // the game picture or the shell's console (any thread)
bool picture(int& w, int& h);               // size of the last posted picture
void setViewport(int x, int y, int w, int h);   // where the picture goes on the screen (0 size: whole screen)
struct Rect { int x, y, w, h; float r, g, b, a; };   // screen pixels, top-left origin
// zoomed view: parts of the picture (s*, fractions of the picture) drawn into parts of the viewport (d*, fractions);
// none: the whole picture fills the viewport
struct Piece { float dx, dy, dw, dh, sx, sy, sw, sh; };
void setPieces(const std::vector<Piece>& p);
// platform thread: shows the latest picture with the on-screen buttons on top; returns false when nothing new was posted
// and force is off
bool drawOverlayAndPresent(bool force = false, const std::vector<Rect>* hud = nullptr);
#else
inline void setWindow(void*) {}
inline bool ready() { return false; }
inline void setFilter(int) {}
inline void setLooper(void*) {}
inline bool pending() { return false; }
inline int width() { return 0; }
inline int height() { return 0; }
inline void postOverlay(const uint32_t*, int, int) {}
inline void postPicture565(const uint16_t*, int, int, int) {}
inline bool picture(int&, int&) { return false; }
inline void setViewport(int, int, int, int) {}
struct Rect { int x, y, w, h; float r, g, b, a; };
struct Piece { float dx, dy, dw, dh, sx, sy, sw, sh; };
inline void setPieces(const std::vector<Piece>&) {}
inline bool drawOverlayAndPresent(bool = false, const std::vector<Rect>* = nullptr) { return false; }
#endif
}
