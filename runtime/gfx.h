// OpenGL ES / EGL presentation (Android). The game draws into software DirectDraw surfaces; each present posts the
// picture here, and the platform thread (android_main) shows it, letterboxed, with GL. On other builds: stubs.
#pragma once
#include <cstdint>

namespace gfx
{
#ifdef __ANDROID__
void setWindow(void* aNativeWindow);        // platform thread: window created (non-null) or destroyed (null)
bool ready();                               // a window surface exists
int width();
int height();
void postOverlay(const uint32_t* rgba, int w, int h);   // the game picture or the shell's console (any thread)
bool picture(int& w, int& h);               // size of the last posted picture
void setViewport(int x, int y, int w, int h);   // where the picture goes on the screen (0 size: whole screen)
// platform thread: shows the latest picture; returns false when nothing new was posted and force is off
bool drawOverlayAndPresent(bool force = false);
#else
inline void setWindow(void*) {}
inline bool ready() { return false; }
inline int width() { return 0; }
inline int height() { return 0; }
inline void postOverlay(const uint32_t*, int, int) {}
inline bool picture(int&, int&) { return false; }
inline void setViewport(int, int, int, int) {}
inline bool drawOverlayAndPresent(bool = false) { return false; }
#endif
}
