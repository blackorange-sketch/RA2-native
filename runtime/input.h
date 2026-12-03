// Input bridge: the Android layer pushes touch / key events here; the guest picks them up as Win32 window messages.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "gfx.h"

namespace input
{
uint32_t mapVirtualKey(uint32_t code, uint32_t type);
// Where the (letterboxed) back buffer sits on the screen; set on every present.
void setBackSize(int w, int h);   // the game's client area (D3D back buffer) changed
void backSize(int& w, int& h);
void setView(int vx, int vy, int vw, int vh, int backW, int backH);
std::vector<gfx::Piece> zoomPieces();
int takeHaptic();   // vibration asked for since the last call: 0 none, 1 tick, 2 click, 3 heavy   // the pinch zoom of battles, for the presenter (empty: not zoomed)

// Touch event from Android. action: AMOTION_EVENT_ACTION_* (masked), idx = index of the pointer that changed.
void onTouch(int action, int idx, int count, const float* xs, const float* ys);
// A typed UTF-16 code unit from the soft keyboard.
void onChar(unsigned codeUnit);
// Android key event (AKEYCODE_*), down/up; unicode may be 0.
void onKey(bool down, int androidKey, int metaState);
// Screen size, and the on-screen keyboard button rectangle (screen pixels, top-left origin).
void setScreen(int sw, int sh);
void setViewProj(const float* m);   // the battle camera (game thread)
void dragTick();                    // once per frame (game thread): "drag the map" follows the finger
void kbButtonRect(int& x, int& y, int& w, int& h);
void modButtonRect(int idx, int& x, int& y, int& w, int& h);   // 0 = Ctrl (force attack), 1 = Alt (waypoint)
bool modActive(int idx);
// Physical mouse (screen pixels; buttons: bit 0 left, 1 right, 2 middle; vscroll in wheel notches), AMOTION_EVENT_ACTION_*.
void onMouse(int action, float x, float y, int buttons, float vscroll);
// Gamepad: a button (AKEYCODE_BUTTON_*, d-pad) and the axes (sticks -1..1, triggers 0..1, hat -1..1).
void onPadKey(bool down, int androidKey);
void onPadAxes(float lx, float ly, float rx, float ry, float lt, float rt, float hx, float hy);
// launcher.cfg keys of the controls (touch_mode, cursor_speed, pad_*); false: not an input option.
bool setOption(const std::string& key, const std::string& value);
void logOptions();   // once the options are read
// The cursor of the mouse / gamepad / touchpad mode when it is shown (screen pixels; size: pixels per cursor pixel).
bool cursor(float& x, float& y, bool& pressed, float& size);
// True when the keyboard button was tapped (consumed by the call).
bool takeKeyboardToggle();
// Window messages (user32_wm.cpp): post one, take the next (false: queue empty).
void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool take(uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, int& x, int& y, bool remove);
bool takeIf(const std::function<bool(uint32_t& hwnd, uint32_t msg, uint32_t& lp)>& accept, uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, bool remove);
}
