// Android touch / keys -> Win32 window messages for the guest message pump (PeekMessageA / DispatchMessageA).
#include "input.h"
#include "hud.h"
#include "gfx.h"
#include "shellwide.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <unistd.h>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "rt.h"

using namespace rt;

namespace
{
constexpr uint32_t kHwnd = 0x30001;
enum { WM_ACTIVATE = 0x6, WM_SETFOCUS = 0x7, WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202,
       WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205, WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MOUSEWHEEL = 0x20a, WM_ACTIVATEAPP = 0x1c };

struct Msg { uint32_t hwnd, msg, wp, lp; int64_t readyAt; int32_t x, y; };

std::mutex mu;
std::atomic<int> hapticReq{0};   // strongest feedback asked for since the platform thread last looked
void haptic(int k) { int c = hapticReq.load(); while (k > c && !hapticReq.compare_exchange_weak(c, k)) {} }
std::deque<Msg> q;
int64_t lastReady = 0;
bool keys[256];
int curX = 0, curY = 0;
bool lDown = false, rDown = false, mDown = false;
bool lGot = false, rGot = false, mGot = false;   // button state as of the messages the game has already received
bool started = false;
bool kbToggle = false;

int scrW = 1280, scrH = 720;
bool swallow = false;
int vx = 0, vy = 0, vw = 1, vh = 1, bw = 1280, bh = 720;

int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// set-1 scan code (bits 0-7) and extended-key flag (bit 8) of a virtual key, as Windows puts them into lParam
uint32_t scanOf(uint32_t vk)
{
	static const uint8_t letters[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
	if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
	if (vk >= '1' && vk <= '9') return 0x02 + (vk - '1');
	if (vk == '0') return 0x0b;
	if (vk >= 0x70 && vk <= 0x79) return 0x3b + (vk - 0x70);   // F1..F10
	switch (vk)
	{
	case 0x7a: return 0x57; case 0x7b: return 0x58;          // F11, F12
	case 0x1b: return 0x01; case 0x08: return 0x0e; case 0x09: return 0x0f; case 0x0d: return 0x1c;
	case 0x10: return 0x2a; case 0x11: return 0x1d; case 0x12: return 0x38; case 0x20: return 0x39; case 0x14: return 0x3a;
	case 0xbd: return 0x0c; case 0xbb: return 0x0d; case 0xdb: return 0x1a; case 0xdd: return 0x1b; case 0xba: return 0x27;
	case 0xde: return 0x28; case 0xc0: return 0x29; case 0xdc: return 0x2b; case 0xbc: return 0x33; case 0xbe: return 0x34; case 0xbf: return 0x35;
	case 0x13: return 0x45;
	case 0x60: return 0x52; case 0x61: return 0x4f; case 0x62: return 0x50; case 0x63: return 0x51; case 0x64: return 0x4b;   // number pad 0-4
	case 0x65: return 0x4c; case 0x66: return 0x4d; case 0x67: return 0x47; case 0x68: return 0x48; case 0x69: return 0x49;   // 5-9
	case 0x6a: return 0x37; case 0x6b: return 0x4e; case 0x6d: return 0x4a; case 0x6e: return 0x53; case 0x6f: return 0x135;  // * + - . /
	case 0x24: return 0x147; case 0x26: return 0x148; case 0x21: return 0x149; case 0x25: return 0x14b;   // Home, Up, PgUp, Left
	case 0x27: return 0x14d; case 0x23: return 0x14f; case 0x28: return 0x150; case 0x22: return 0x151;   // Right, End, Down, PgDn
	case 0x2d: return 0x152; case 0x2e: return 0x153;                                                     // Insert, Delete
	}
	return 0;
}

void push(uint32_t msg, uint32_t wp, uint32_t lp, int gapMs)
{
	// keyboard messages carry the scan code like on Windows: the game maps hotkeys by scan code
	if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && !(lp & 0x01ff0000u)) lp |= (scanOf(wp) & 0x1ff) << 16;
	if (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR)
	{
		static int nk = 0;
		if (nk++ < 40) log("input: %s vk/char 0x%x lParam 0x%08x", msg == WM_KEYDOWN ? "KEYDOWN" : msg == WM_KEYUP ? "KEYUP" : "CHAR", wp, lp);
	}
	int64_t t = std::max(nowMs(), lastReady + gapMs);
	lastReady = t;
	q.push_back({kHwnd, msg, wp, lp, t, curX, curY});
}
uint32_t mouseFlags() { return (lDown ? 1u : 0u) | (rDown ? 2u : 0u) | (mDown ? 0x10u : 0u) | (keys[0x10] ? 4u : 0u) | (keys[0x11] ? 8u : 0u); }
uint32_t xy() { return (uint32_t)(curX & 0xffff) | ((uint32_t)(curY & 0xffff) << 16); }

// pinch zoom of battles (display only, up to 2x): the battlefield part of the picture is magnified, the button bar under
// it and the sidebar on the right stay as they are. zox, zoy: the shown part's corner within the battlefield
constexpr int kSideW = 168, kBarH = 32;
float zoom = 1.f, zox = 0, zoy = 0;
bool zoomDrag = false;   // the last point was on the magnified battlefield (a drag from there stays there)
bool zoomed() { return zoom > 1.001f && !rt::shellActive() && bw > kSideW * 2 && bh > kBarH * 4; }
void zoomClamp()
{
	float tw = (float)(bw - kSideW), th = (float)(bh - kBarH);
	zox = std::max(0.f, std::min(tw - tw / zoom, zox));
	zoy = std::max(0.f, std::min(th - th / zoom, zoy));
}
// screen -> picture through the zoom (false: outside the battlefield, map linearly); held: a drag is going on
bool zoomMap(float sx, float sy, float& px, float& py, bool held)
{
	if (!zoomed()) return zoomDrag = false;
	float fx = (sx - vx) * bw / std::max(1, vw), fy = (sy - vy) * bh / std::max(1, vh);
	const float fw = (float)(bw - kSideW), fh = (float)(bh - kBarH);
	if (held && zoomDrag) { fx = std::min(fx, fw - 1); fy = std::min(fy, fh - 1); }   // (a selection box over the bar)
	if (fx >= fw || fy >= fh) return zoomDrag = false;
	px = zox + fx / zoom; py = zoy + fy / zoom;
	return zoomDrag = true;
}
// the pinch: scale by f around the screen point (sx, sy), which keeps showing the same spot
void zoomBy(float f, float sx, float sy)
{
	if (rt::shellActive()) return;
	float fx = (sx - vx) * bw / std::max(1, vw), fy = (sy - vy) * bh / std::max(1, vh);
	float px = zox + fx / zoom, py = zoy + fy / zoom;
	zoom = std::max(1.f, std::min(2.f, zoom * f));
	zox = px - fx / zoom; zoy = py - fy / zoom;
	zoomClamp();
}
void mapTo(float sx, float sy)
{
	float zx, zy;
	int x = (int)((sx - vx) * bw / std::max(1, vw)), y = (int)((sy - vy) * bh / std::max(1, vh));
	if (zoomMap(sx, sy, zx, zy, lDown)) { x = (int)zx; y = (int)zy; }
	curX = std::max(0, std::min(bw - 1, x));
	curY = std::max(0, std::min(bh - 1, y));
	shellwide::toGame(curX, curY);   // wide menus: the panel, the page and message boxes back to where the game has them
	rt::uiUnmap(curX, curY);   // enlarged HUD panels: back to where the game has them
}

// the minimap in the top right corner of the in-game HUD (the HUD scales with the back buffer height)
// (RA3: its minimap; RA2 takes ordinary left clicks on its radar, so no special handling)
bool inRadar(int, int) { return false; }

// the on-screen buttons (keyboard, mouse modes, custom keys) work in battles; in the menus every touch goes to the game
inline bool onScreenButtons() { return !rt::shellActive(); }
// gesture state
int prevCount = 0;
int64_t downAt = 0, twoAt = 0;
float startX = 0, startY = 0, twoStartY = 0, twoStartX = 0, wheelAcc = 0, lastTwoY = 0;
bool twoPan = false;
float lastDist = 0;
bool ctrlSticky = false, altSticky = false;
bool moved = false, twoMoved = false, threeSeen = false, pending = false;
bool onRadar = false;   // the gesture started on the minimap
int dragMode = 0;   // 0 none, 1 left button (selection / UI drag), 2 right button (camera pan), 3 right button held on the minimap
int startCX = 0, startCY = 0;
}


namespace
{
void clickWithMods(bool right)
{
	haptic(1);
	// double tap = double click (all units of that type): the game wants both clicks on nearly the same pixel, a finger
	// lands a few pixels off - a second tap close by within half a second goes to the first tap's spot
	static int64_t lastAt = -100000;
	static int lastX = 0, lastY = 0;
	int64_t t = nowMs();
	if (!right && t - lastAt < 500 && abs(curX - lastX) + abs(curY - lastY) <= std::max(14, bh / 30)) { curX = lastX; curY = lastY; push(WM_MOUSEMOVE, mouseFlags(), xy(), 0); lastAt = -100000; }
	else if (!right) { lastAt = t; lastX = curX; lastY = curY; }
	bool c = ctrlSticky, a = altSticky;
	if (c) { keys[0x11] = true; push(WM_KEYDOWN, 0x11, 1, 0); }
	if (a) { keys[0x12] = true; push(WM_KEYDOWN, 0x12, 1, 0); }
	if (right) { rDown = true; push(WM_RBUTTONDOWN, mouseFlags(), xy(), 40); rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 40); }
	else { lDown = true; push(WM_LBUTTONDOWN, mouseFlags(), xy(), 40); lDown = false; push(WM_LBUTTONUP, mouseFlags(), xy(), 40); }
	if (c) { keys[0x11] = false; push(WM_KEYUP, 0x11, 1u | 0xc0000000u, 0); ctrlSticky = false; }
	if (a) { keys[0x12] = false; push(WM_KEYUP, 0x12, 1u | 0xc0000000u, 0); altSticky = false; }
}
}

namespace
{
constexpr float kPanGain = 0.35f;
float panPX = 0, panPY = 0;
int panVX = 0, panVY = 0;
// "Drag the map" (launcher option): the ground point under the finger at touch-down stays under the finger. The
// camera is moved with the right button like a mouse would (the game's own scrolling), and every frame the point is
// projected with the camera's view-projection to see where it is: the cursor moves by the remaining distance divided
// by the measured screen motion per cursor pixel (that ratio depends on the zoom and is learned while dragging).
float vp[16]; bool vpValid = false; int64_t vpAt = 0;
bool dragActive = false;
float anchorW[3];                  // the grabbed ground point (world)
float fingerBX = 0, fingerBY = 0;  // the finger in back buffer pixels
float fingerSX = 0, fingerSY = 0;  // the finger at touch-down (back buffer pixels)
float p0X = 0, p0Y = 0;            // the grabbed point on screen at touch-down
int64_t fingerMovedAt = 0;
struct CmdHist { int64_t t; float ox, oy; };
std::deque<CmdHist> cmdHist;       // cursor offsets over time (the camera reacts about a quarter second later)
float pressX = 0, pressY = 0;      // where the right button went down (the game scrolls by the cursor's offset from it)
float speed = 10.f;                // picture speed (pixels per second) per pixel of cursor offset; learned while dragging
float lastPX = 0, lastPY = 0; int64_t lastTickAt = 0;
float lastFX = 0, lastFY = 0, fvX = 0, fvY = 0;   // the finger's velocity (back buffer pixels per second, smoothed)
bool finishing = false; int64_t finishUntil = 0;   // finger lifted: the camera still catches up with where it let go
bool project(const float* w, float& px, float& py)
{
	float cx = w[0] * vp[0] + w[1] * vp[4] + w[2] * vp[8] + vp[12], cy = w[0] * vp[1] + w[1] * vp[5] + w[2] * vp[9] + vp[13];
	float cw = w[0] * vp[3] + w[1] * vp[7] + w[2] * vp[11] + vp[15];
	if (cw <= 1e-4f) return false;
	px = (cx / cw + 1.f) * 0.5f * bw; py = (1.f - cy / cw) * 0.5f * bh;
	return true;
}
// the ground (plane z = 0) under a back buffer pixel
bool unproject(float px, float py, float* w)
{
	float nx = px / bw * 2.f - 1.f, ny = 1.f - py / bh * 2.f, h = 0.f;
	float a = vp[0] - nx * vp[3], b = vp[4] - nx * vp[7], e = -((vp[8] - nx * vp[11]) * h + (vp[12] - nx * vp[15]));
	float c = vp[1] - ny * vp[3], d = vp[5] - ny * vp[7], f = -((vp[9] - ny * vp[11]) * h + (vp[13] - ny * vp[15]));
	float det = a * d - b * c;
	if (fabsf(det) < 1e-9f) return false;
	w[0] = (e * d - b * f) / det; w[1] = (a * f - e * c) / det; w[2] = h;
	float tx, ty;
	return project(w, tx, ty) && fabsf(tx - px) < 2.f && fabsf(ty - py) < 2.f;
}
void panBegin(float sx, float sy)
{
	panPX = sx; panPY = sy; panVX = curX; panVY = curY;
	dragActive = false;
	if (rt::config.panInvert && !(vpValid && nowMs() - vpAt < 500)) { static int nl = 0; if (nl++ < 6) log("input: drag the map: no camera known (%d, %lld ms old), plain pan", (int)vpValid, (long long)(nowMs() - vpAt)); }
	if (rt::config.panInvert && vpValid && nowMs() - vpAt < 500)
	{
		fingerBX = (sx - vx) * bw / std::max(1, vw); fingerBY = (sy - vy) * bh / std::max(1, vh);
		if (unproject(fingerBX, fingerBY, anchorW) && project(anchorW, p0X, p0Y))
		{
			dragActive = true; finishing = false; lastFX = fingerBX; lastFY = fingerBY; fvX = fvY = 0; fingerSX = fingerBX; fingerSY = fingerBY; cmdHist.clear(); lastPX = p0X; lastPY = p0Y; lastTickAt = nowMs(); fingerMovedAt = nowMs();
			pressX = (float)curX; pressY = (float)curY;   // the screen centre (see the right button press below)
		}
		static int nl = 0;
		if (nl++ < 6) log("input: drag the map from %.0f,%.0f -> ground %.1f,%.1f (%s)", fingerBX, fingerBY, anchorW[0], anchorW[1], dragActive ? "follows the finger" : "no ground, plain pan");
	}
}
void panRelative(float dx, float dy, bool mid);
// relative pan: the cursor moves kPanGain times faster than the finger; near an edge the right button is released and re-grabbed at the centre
void panMove(float sx, float sy, bool mid = false)
{
	if (!mid && dragActive) { fingerBX = (sx - vx) * bw / std::max(1, vw); fingerBY = (sy - vy) * bh / std::max(1, vh); panPX = sx; panPY = sy; fingerMovedAt = nowMs(); return; }   // dragTick moves the camera
	float dir = (!mid && rt::config.panInvert) ? -1.f : 1.f;   // no camera known (yet): plain inverted pan
	// two fingers (middle button): the camera turns; the launcher's CAMERA ROTATION speeds it up
	float gain = kPanGain * (mid ? rt::config.rotateSpeed / 100.f : 1.f);
	float zg = zoomed() ? 1.f / zoom : 1.f;   // magnified: the map moves as far as the finger on the screen
	panRelative(dir * (sx - panPX) * bw / std::max(1, vw) * gain * zg, dir * (sy - panPY) * bh / std::max(1, vh) * gain * zg, mid);
	panPX = sx; panPY = sy;
}
// the cursor moves by dx, dy back buffer pixels with the button held (re-grabbed at the centre near an edge)
void panRelative(float dx, float dy, bool mid)
{
	uint32_t dn = mid ? WM_MBUTTONDOWN : WM_RBUTTONDOWN, up = mid ? WM_MBUTTONUP : WM_RBUTTONUP, bit = mid ? 0x10u : 2u;
	panVX += (int)lroundf(dx); panVY += (int)lroundf(dy);
	int mx = bw / 8, my = bh / 8;
	if (panVX < mx || panVX > bw - mx || panVY < my || panVY > bh - my)
	{
		curX = std::max(0, std::min(bw - 1, panVX)); curY = std::max(0, std::min(bh - 1, panVY));
		push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
		push(up, mouseFlags() & ~bit, xy(), 0);
		panVX = bw / 2; panVY = bh / 2; curX = panVX; curY = panVY;
		push(WM_MOUSEMOVE, mouseFlags() & ~bit, xy(), 0);
		push(dn, mouseFlags(), xy(), 0);
		return;
	}
	curX = panVX; curY = panVY;
	push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
}
}


namespace
{
bool kbSeen = false;
// a key press / release as Windows sends it (Alt as WM_SYSKEY* with the context bit; auto-repeat flagged)
void keyEvent(int vk, bool down)
{
	if (vk <= 0 || vk > 255) return;
	bool alt = vk == 0x12;
	uint32_t ctx = alt ? 0x20000000u : 0;
	if (down) { bool rep = keys[vk]; keys[vk] = true; push(alt ? WM_SYSKEYDOWN : WM_KEYDOWN, vk, 1u | ctx | (rep ? 0x40000000u : 0u), 0); }
	else { keys[vk] = false; push(alt ? WM_SYSKEYUP : WM_KEYUP, vk, 1u | ctx | 0xc0000000u, 0); }
}
// key presses of the on-screen buttons
void applyKeyEvs(const std::vector<hud::KeyEv>& kev)
{
	for (auto& k : kev)
	{
		if (k.down) { if (k.ctrl) keyEvent(0x11, true); keyEvent(k.vk, true); }
		else { keyEvent(k.vk, false); if (k.ctrl) keyEvent(0x11, false); }
	}
}
// 0 left, 1 right, 2 middle button down / up at the cursor
void mouseButton(int b, bool down)
{
	bool& st = b == 0 ? lDown : b == 1 ? rDown : mDown;
	if (st == down) return;
	st = down;
	static const uint32_t dn[3] = {WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN}, up[3] = {WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP};
	push(down ? dn[b] : up[b], mouseFlags(), xy(), 0);
}
void wheel(int steps) { if (steps) push(WM_MOUSEWHEEL, ((uint32_t)(steps * 120) & 0xffff) << 16 | mouseFlags(), xy(), 0); }

// ---- one cursor on the screen for the physical mouse, the gamepad and the touchpad mode (drawn by the HUD)
float cSX = -1, cSY = -1;          // screen pixels
bool cursorShown = false;
int touchMode = 0;                 // launcher: 0 gestures, 1 touchpad (the finger moves a cursor, like on a laptop)
int cursorSpeed = 100;             // launcher: cursor speed of the stick and the touchpad, percent
int padPanSpeed = 100;             // launcher: how fast the stick scrolls the map, percent
int padStick[2] = {1, 2};          // launcher: left / right stick: 0 nothing, 1 map, 2 cursor, 3 camera turn + zoom
void cursorHome() { if (cSX < 0) { cSX = vx + vw / 2.f; cSY = vy + vh / 2.f; } }
void clampCursor() { cSX = std::max((float)vx, std::min((float)(vx + vw - 1), cSX)); cSY = std::max((float)vy, std::min((float)(vy + vh - 1), cSY)); }
void toCursor() { cursorHome(); mapTo(cSX, cSY); push(WM_MOUSEMOVE, mouseFlags(), xy(), 0); }

// gamepad buttons and what they do (launcher: pad_<name>=lmb | rmb | mmb | rotl | rotr | zin | zout | none | k<vk> | ck<vk> (with Ctrl))
enum { PB_A, PB_B, PB_X, PB_Y, PB_LB, PB_RB, PB_LT, PB_RT, PB_L3, PB_R3, PB_START, PB_BACK, PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT, PB_N };
const char* const kPadNames[PB_N] = {"a", "b", "x", "y", "lb", "rb", "lt", "rt", "l3", "r3", "start", "back", "up", "down", "left", "right"};
// A click, B right click, X stop (S), Y special ability (D), bumpers turn the camera, triggers click, stick presses hold Ctrl (force fire) /
// Alt (waypoints), START menu (Esc), BACK last event (Space), d-pad up / down zoom, left / right select on screen (Q) / of a kind (W)
const char* const kPadDefaults[PB_N] = {"lmb", "rmb", "k83", "k68", "rotl", "rotr", "lmb", "rmb", "k17", "k18", "k27", "k32", "zin", "zout", "k81", "k87"};
enum { BK_NONE, BK_LMB, BK_RMB, BK_MMB, BK_ROTL, BK_ROTR, BK_ZIN, BK_ZOUT, BK_KEY };
struct Bind { int kind = BK_NONE; int vk = 0; bool ctrl = false; };
Bind binds[PB_N];
bool bindsSet[PB_N];
Bind parseBind(const std::string& v)
{
	Bind b;
	if (v == "lmb") b.kind = BK_LMB; else if (v == "rmb") b.kind = BK_RMB; else if (v == "mmb") b.kind = BK_MMB;
	else if (v == "rotl") b.kind = BK_ROTL; else if (v == "rotr") b.kind = BK_ROTR; else if (v == "zin") b.kind = BK_ZIN; else if (v == "zout") b.kind = BK_ZOUT;
	else
	{
		size_t i = 0;
		if (v.size() > 1 && v[0] == 'c') { b.ctrl = true; i = 1; }
		if (i < v.size() && v[i] == 'k') { int vk = atoi(v.c_str() + i + 1); if (vk > 0 && vk < 256) { b.kind = BK_KEY; b.vk = vk; } }
	}
	return b;
}
bool padKeyDown[PB_N], padAxisDown[PB_N], padHeld[PB_N];
int mouseHolds[3];                 // gamepad buttons holding each mouse button (A and the trigger can both be "click")
float axLX = 0, axLY = 0, axRX = 0, axRY = 0;
bool padPan = false, padRot = false;
float zoomAcc = 0, rotAcc = 0;
int zoomHoldDir = 0; int64_t zoomNextAt = 0;
int64_t lastPadTick = 0;
bool padSeen = false, mouseSeen = false;

void endPadPan()
{
	if (!padPan) return;
	padPan = false;
	curX = bw / 2; curY = bh / 2;
	push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
	mouseButton(1, false);
	toCursor();
}
void endPadRot()
{
	if (!padRot) return;
	padRot = false;
	mouseButton(2, false);
	toCursor();
}
void padButton(int b, bool down)
{
	if (padHeld[b] == down) return;
	padHeld[b] = down;
	cursorShown = true;
	const Bind& k = binds[b];
	switch (k.kind)
	{
	case BK_LMB: case BK_RMB: case BK_MMB:
	{
		int m = k.kind - BK_LMB;
		mouseHolds[m] = std::max(0, mouseHolds[m] + (down ? 1 : -1));
		if (down && mouseHolds[m] == 1) { endPadPan(); endPadRot(); toCursor(); mouseButton(m, true); }
		else if (!down && mouseHolds[m] == 0) { if (!padPan && !padRot) mapTo(cSX, cSY); mouseButton(m, false); }
		break;
	}
	case BK_ZIN: case BK_ZOUT:
		if (down) { cursorHome(); wheel(k.kind == BK_ZIN ? 1 : -1); zoomHoldDir = k.kind == BK_ZIN ? 1 : -1; zoomNextAt = nowMs() + 350; }
		else zoomHoldDir = 0;
		break;
	case BK_KEY:
		if (down) { if (k.ctrl) keyEvent(0x11, true); keyEvent(k.vk, true); }
		else { keyEvent(k.vk, false); if (k.ctrl) keyEvent(0x11, false); }
		break;
	default: break;   // camera turns: padTick
	}
}
void padUpdate(int b) { padButton(b, padKeyDown[b] || padAxisDown[b]); }

bool tpDown = false, tpMoved = false, tpDrag = false, tpTwoMoved = false, tpPan = false, tpRot = false;

// the cursor (mouse, gamepad, touchpad) at an edge of the picture scrolls the map that way, as on the PC (the game does not
// do it by itself here): the arrow keys held while it stays there
bool edgeHeld[4];   // left, up, right, down
void edgeScroll(int64_t)
{
	static const int vks[4] = {0x25, 0x26, 0x27, 0x28};
	bool want[4] = {};
	if (cursorShown && cSX >= 0 && !padPan && !padRot && !tpPan && !tpRot && !mDown)
	{
		float m = std::max(3.f, scrH / 200.f);
		want[0] = cSX <= vx + m; want[2] = cSX >= vx + vw - 1 - m;
		want[1] = cSY <= vy + m; want[3] = cSY >= vy + vh - 1 - m;
	}
	for (int i = 0; i < 4; i++)
	{
		if (want[i] == edgeHeld[i]) continue;
		edgeHeld[i] = want[i];
		keyEvent(vks[i], want[i]);
		static int logged = 0;
		if (want[i] && logged++ < 5) log("input: edge scroll (%s)", i == 0 ? "left" : i == 1 ? "up" : i == 2 ? "right" : "down");
	}
}

// per frame (game thread): sticks and held buttons
void padTick(int64_t now)
{
	float dt = std::min(0.1f, std::max(0.f, (now - lastPadTick) / 1000.f));
	lastPadTick = now;
	if (!padSeen) { edgeScroll(now); return; }
	float panX = 0, panY = 0, rotX = 0, zoomY = 0, cvX = 0, cvY = 0;
	float st[2][2] = {{axLX, axLY}, {axRX, axRY}};
	for (int s = 0; s < 2; s++)
	{
		float x = st[s][0], y = st[s][1], m = sqrtf(x * x + y * y);
		const float dz = 0.18f;
		if (m < dz) continue;
		float k = std::min(1.f, (m - dz) / (1.f - dz)) / m;   // past the dead zone, from 0 to 1
		x *= k; y *= k;
		switch (padStick[s])
		{
		case 1: panX += x; panY += y; break;
		case 2: cvX += x; cvY += y; break;
		case 3: rotX += x; zoomY += y; break;
		}
	}
	for (int b = 0; b < PB_N; b++) if (padHeld[b]) { if (binds[b].kind == BK_ROTL) rotX -= 1.f; else if (binds[b].kind == BK_ROTR) rotX += 1.f; }
	// the cursor: speed grows with the square of the deflection (fine aiming near the centre)
	if (cvX != 0 || cvY != 0)
	{
		cursorHome();
		float m = sqrtf(cvX * cvX + cvY * cvY), sp = scrH * 1.25f * cursorSpeed / 100.f * m;
		cSX += cvX * sp * dt; cSY += cvY * sp * dt;
		clampCursor();
		cursorShown = true;
		if (!padPan && !padRot) { mapTo(cSX, cSY); push(WM_MOUSEMOVE, mouseFlags(), xy(), 0); }
	}
	// camera turn: the middle button held, the cursor moved sideways (like the mouse)
	if (fabsf(rotX) > 0.01f && !lDown)
	{
		endPadPan();
		if (!padRot && !mDown)
		{
			padRot = true;
			curX = panVX = bw / 2; curY = panVY = bh / 2;
			push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
			mouseButton(2, true);
		}
		if (padRot)
		{
			rotAcc += std::max(-1.f, std::min(1.f, rotX)) * bw * 0.25f * rt::config.rotateSpeed / 300.f * dt;
			if (fabsf(rotAcc) >= 1.f) { float d = truncf(rotAcc); rotAcc -= d; panRelative(d, 0, true); }
		}
	}
	else
	{
		endPadRot();
		// map scroll: the right button held at the screen centre, the cursor pushed away from it as far as the stick is
		// deflected (the game scrolls with the cursor's distance from where the button went down)
		if ((panX != 0 || panY != 0) && !lDown)
		{
			if (!padPan && !rDown)
			{
				padPan = true;
				curX = bw / 2; curY = bh / 2;
				push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
				mouseButton(1, true);
			}
			if (padPan)
			{
				float m = sqrtf(panX * panX + panY * panY), r = std::min(bw, bh) * 0.3f * padPanSpeed / 100.f * std::min(1.f, m);
				float ox = panX / std::max(m, 1e-3f) * r, oy = panY / std::max(m, 1e-3f) * r;
				curX = std::max(0, std::min(bw - 1, bw / 2 + (int)lroundf(ox))); curY = std::max(0, std::min(bh - 1, bh / 2 + (int)lroundf(oy)));
				push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
			}
		}
		else endPadPan();
	}
	edgeScroll(now);
	// zoom: the stick (camera role) and held d-pad buttons
	if (zoomY != 0) { zoomAcc += -zoomY * 10.f * dt; int n = (int)truncf(zoomAcc); if (n) { zoomAcc -= n; cursorHome(); wheel(n); } }
	if (zoomHoldDir && now >= zoomNextAt) { wheel(zoomHoldDir); zoomNextAt = now + 110; }
}

// ---- touchpad mode
int tpMax = 0;
int64_t tpDownAt = 0, tpTapAt = -100000, tpTwoAt = 0;
float tpX = 0, tpY = 0, tpCX = 0, tpCY = 0, tpDist = 0, tpWheel = 0;
bool tpZoomed = false;   // this two-finger touch zooms (it then does not scroll as well)
// the fingers left: with DRAG THE MAP the camera finishes its move (dragTick releases the button), else the button goes up
void tpEndPan(int64_t now)
{
	tpPan = false;
	if (!rDown) { dragMode = 0; return; }
	if (dragActive) { finishing = true; finishUntil = now + 600; return; }
	rDown = false; dragMode = 0; push(WM_RBUTTONUP, mouseFlags(), xy(), 40);
	toCursor();   // the game's cursor back under the drawn one
}
void touchpadHold(int64_t now)
{
	// a finger held still: the left button goes down (a drag then draws the selection box)
	if (tpDown && !tpMoved && !tpDrag && tpMax == 1 && now - tpDownAt >= 450) { tpDrag = true; toCursor(); mouseButton(0, true); }
}
void touchpad(int action, int count, const float* xs, const float* ys, int64_t now)
{
	enum { DOWN = 0, UP = 1, MOVE = 2, CANCEL = 3, PDOWN = 5, PUP = 6 };
	cursorShown = true;
	cursorHome();
	float slop = std::max(16, scrH / 60);
	if (action == DOWN)
	{
		tpDown = true; tpMoved = false; tpMax = 1; tpTwoMoved = false;
		tpX = xs[0]; tpY = ys[0]; tpDownAt = now;
		tpDrag = false;
		if (now - tpTapAt < 260) { tpDrag = true; toCursor(); mouseButton(0, true); }   // tap, then touch again and drag: selection box
	}
	else if (action == PDOWN)
	{
		tpMax = std::max(tpMax, count);
		if (tpDrag) { tpDrag = false; mouseButton(0, false); }
		tpTwoAt = now; tpTwoMoved = false;
		tpCX = 0; tpCY = 0; for (int i = 0; i < count; i++) { tpCX += xs[i] / count; tpCY += ys[i] / count; }
		tpDist = count >= 2 ? hypotf(xs[1] - xs[0], ys[1] - ys[0]) : 0; tpWheel = 0; tpZoomed = false;
	}
	else if (action == MOVE)
	{
		if (count == 1 && tpMax == 1)
		{
			float dx = xs[0] - tpX, dy = ys[0] - tpY;
			if (!tpMoved && fabsf(dx) + fabsf(dy) < slop) return;
			tpMoved = true;
			float g = 1.5f * cursorSpeed / 100.f;
			cSX += dx * g; cSY += dy * g; clampCursor();
			tpX = xs[0]; tpY = ys[0];
			mapTo(cSX, cSY); push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
		}
		else if (count >= 2)
		{
			float cx = 0, cy = 0; for (int i = 0; i < count; i++) { cx += xs[i] / count; cy += ys[i] / count; }
			float d = hypotf(xs[1] - xs[0], ys[1] - ys[0]);
			if (count == 2)
			{
				// pinch zooms; both fingers moving together scroll the map exactly like a one-finger swipe in the gesture mode
				// (the right button held; with DRAG THE MAP the map follows the fingers)
				if (!tpPan)
				{
					tpWheel += d - tpDist; tpDist = d;
					if (fabsf(tpWheel) > 50) { tpTwoMoved = true; tpZoomed = true; int n = (int)(tpWheel / 50); tpWheel -= n * 50.f; wheel(n); }
				}
				if (!tpPan && !tpRot && !tpZoomed && fabsf(cx - tpCX) + fabsf(cy - tpCY) > std::max(40, scrH / 30))
				{
					tpTwoMoved = true; tpPan = true;
					finishing = false;
					if (rt::config.panInvert && vpValid && now - vpAt < 500) { curX = bw / 2; curY = bh / 2; } else mapTo(tpCX, tpCY);
					push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
					rDown = true; push(WM_RBUTTONDOWN, mouseFlags(), xy(), 0);
					dragMode = 2;   // (dragTick: the swipe of the gesture mode)
					panBegin(tpCX, tpCY);
				}
				if (tpPan) panMove(cx, cy);
			}
			else if (!tpPan && !tpRot && fabsf(cx - tpCX) > std::max(40, scrH / 30))
			{
				// three fingers sideways: the camera turns (the middle button)
				tpTwoMoved = true; tpRot = true;
				curX = panVX = bw / 2; curY = panVY = bh / 2; push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
				mouseButton(2, true);
				tpCX = cx; tpCY = cy;
			}
			if (tpRot)
			{
				panRelative((cx - tpCX) * bw / std::max(1, vw) * kPanGain * rt::config.rotateSpeed / 100.f, 0.f, true);
				tpCX = cx; tpCY = cy;
			}
		}
	}
	else if (action == PUP)
	{
		if (count == 2 && !tpTwoMoved && tpMax == 2 && now - tpTwoAt < 350) { toCursor(); clickWithMods(true); }   // two-finger tap: right click
		if (tpPan) tpEndPan(now);
		if (tpRot) { tpRot = false; mouseButton(2, false); toCursor(); }
	}
	else if (action == UP || action == CANCEL)
	{
		if (tpPan) tpEndPan(now);
		if (tpRot) { tpRot = false; mouseButton(2, false); toCursor(); }
		if (tpDrag) { tpDrag = false; mapTo(cSX, cSY); mouseButton(0, false); }
		else if (action == UP && tpMax == 1 && !tpMoved && now - tpDownAt < 300) { toCursor(); clickWithMods(hud::mouseMode(1)); tpTapAt = now; }
		tpDown = false; tpMax = 0;
	}
}
}

namespace input
{
void setScreen(int sw, int sh) { scrW = sw; scrH = sh; hud::setScreen(sw, sh); }
void setViewProj(const float* m) { std::lock_guard<std::mutex> g(mu); memcpy(vp, m, sizeof vp); vpValid = true; vpAt = nowMs(); }
void dragTick()
{
	std::lock_guard<std::mutex> g(mu);
	int64_t now = nowMs();
	padTick(now);
	if (touchMode == 1) touchpadHold(now);
	if (!dragActive) return;
	if (finishing)
	{
		// the finger is up: keep scrolling until the grabbed point reaches where it let go (at most 0.6 s)
		float qx, qy;
		bool there = !project(anchorW, qx, qy) || fabsf(fingerBX - qx) + fabsf(fingerBY - qy) < 10.f;
		if (there || now >= finishUntil || !rDown)
		{
			finishing = false; dragActive = false;
			if (rDown) { rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 0); }
			dragMode = 0;
			return;
		}
	}
	else if (dragMode != 2 || !rDown)
	{
		dragActive = false;
		static int nl = 0;
		if (nl++ < 20) log("input: drag the map ended: speed %.2f px/s per offset pixel", speed);
		return;
	}
	// The game scrolls while the right button is held: the camera's speed follows the cursor's offset from where the
	// button went down. So the offset is set from how far the grabbed point is from the finger: far -> fast, under
	// the finger -> zero, the camera stops. The speed per offset pixel depends on the zoom and is measured on the way
	// (against the offset of a tenth of a second ago, the game's reaction time).
	float px, py;
	if (!project(anchorW, px, py)) return;
	float dt = std::max(1, (int)(now - lastTickAt)) / 1000.f;
	const CmdHist* h = nullptr;
	for (auto it = cmdHist.rbegin(); it != cmdHist.rend(); ++it) if (now - it->t >= 100) { h = &*it; break; }
	if (h)
	{
		float o2 = h->ox * h->ox + h->oy * h->oy;
		if (o2 > 225.f && dt < 0.1f)
		{
			float vx_ = (px - lastPX) / dt, vy_ = (py - lastPY) / dt;
			float obs = -(vx_ * h->ox + vy_ * h->oy) / o2;   // the picture moves against the offset
			if (obs > 3.f && obs < 40.f) speed = speed * 0.92f + obs * 0.08f;
		}
	}
	lastPX = px; lastPY = py; lastTickAt = now;
	const float tau = 0.18f;                 // seconds to close the gap (longer than the game's reaction time of about 0.1 s: no overshoot)
	float k = 1.f / (tau * speed);
	// finger velocity: the camera is also sent the finger's own speed (less lag), the gap term corrects the rest
	float fdx = (fingerBX - lastFX) / dt, fdy = (fingerBY - lastFY) / dt;
	lastFX = fingerBX; lastFY = fingerBY;
	if (finishing) fdx = fdy = 0;
	fvX = fvX * 0.5f + fdx * 0.5f; fvY = fvY * 0.5f + fdy * 0.5f;
	float ox = -(fingerBX - px) * k - 0.6f * fvX / speed, oy = -(fingerBY - py) * k - 0.6f * fvY / speed;
	float lim = std::min(bw, bh) * 0.36f, len = sqrtf(ox * ox + oy * oy);
	if (len > lim) { ox *= lim / len; oy *= lim / len; }
	if (fabsf(fingerBX - px) + fabsf(fingerBY - py) < 4.f) ox = oy = 0;
	{ static int nl = 0; if (nl++ < 80) log("input: drag tick point %.0f,%.0f finger %.0f,%.0f offset %.0f,%.0f speed %.2f", px, py, fingerBX, fingerBY, ox, oy, speed); }
	curX = std::max(0, std::min(bw - 1, (int)lroundf(pressX + ox))); curY = std::max(0, std::min(bh - 1, (int)lroundf(pressY + oy)));
	push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
	cmdHist.push_back({now, ox, oy});
	while (cmdHist.size() > 64) cmdHist.pop_front();
}
void kbButtonRect(int& x, int& y, int& w, int& h) { if (hud::kbRect(x, y, w, h)) return; int u = hud::buttonUnit(); x = u / 3; y = u / 3; w = u * 3 / 2; h = u; }

void modButtonRect(int idx, int& x, int& y, int& w, int& h) { int u = std::max(40, scrH / 15); w = u; h = u * 3 / 4; x = u / 3; y = u / 3 + u + u / 4 + idx * (h + u / 6); }
bool modActive(int idx) { return idx == 0 ? ctrlSticky : altSticky; }
void setBackSize(int w, int h) { bw = w; bh = h; }
void backSize(int& w, int& h) { w = bw; h = bh; }
int takeHaptic() { return hapticReq.exchange(0); }
std::vector<gfx::Piece> zoomPieces()
{
	std::lock_guard<std::mutex> g(mu);
	if (!zoomed()) return {};
	zoomClamp();
	float W = (float)bw, H = (float)bh, tw = bw - kSideW, th = bh - kBarH;
	return {{0, 0, tw / W, th / H, zox / W, zoy / H, tw / zoom / W, th / zoom / H},   // battlefield
		{0, th / H, tw / W, kBarH / H, 0, th / H, tw / W, kBarH / H},                 // the button bar under it
		{tw / W, 0, kSideW / W, 1, tw / W, 0, kSideW / W, 1}};                        // sidebar
}
void setView(int x, int y, int w, int h, int backW, int backH) { vx = x; vy = y; vw = w; vh = h; bw = backW; bh = backH; }

void onMouse(int action, float x, float y, int buttons, float vscroll)
{
	std::lock_guard<std::mutex> g(mu);
	enum { HOVER_EXIT = 10 };
	if (action == HOVER_EXIT) return;
	if (!mouseSeen) { mouseSeen = true; log("input: physical mouse"); }
	static int held = 0;          // buttons as of the last event (bit 0 left, 1 right, 2 middle)
	static bool onHud = false;    // the left button went down on an on-screen button / the keyboard button
	cursorShown = true;
	cSX = x; cSY = y;
	buttons &= 7;
	int changed = buttons ^ held;
	if ((changed & 1) && (buttons & 1))
	if (onScreenButtons())
	{
		int bx, by, bw2, bh2;
		kbButtonRect(bx, by, bw2, bh2);
		std::vector<hud::KeyEv> kev;
		if (x >= bx && x < bx + bw2 && y >= by && y < by + bh2) { kbToggle = true; onHud = true; }
		else if (hud::onTouch(0, 0, 1, &x, &y, kev)) onHud = true;
		applyKeyEvs(kev);
	}
	else if ((changed & 1) && onHud)
	{
		std::vector<hud::KeyEv> kev;
		hud::onTouch(1, 0, 1, &x, &y, kev);
		applyKeyEvs(kev);
	}
	if (!padPan && !padRot)
	{
		int ox = curX, oy = curY;
		mapTo(x, y);
		if (curX != ox || curY != oy) push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
	}
	for (int b = 0; b < 3; b++)
	{
		if (!(changed & (1 << b))) continue;
		if (b == 0 && onHud) { if (!(buttons & 1)) onHud = false; continue; }
		mouseButton(b, (buttons >> b) & 1);
	}
	held = buttons;
	static float acc = 0;
	acc += vscroll;
	int n = (int)truncf(acc);
	if (n) { acc -= n; wheel(n); }
}

void onPadKey(bool down, int code)
{
	std::lock_guard<std::mutex> g(mu);
	int b = -1;
	switch (code)
	{
	case 96: case 23: b = PB_A; break; case 97: case 4: b = PB_B; break; case 99: b = PB_X; break; case 100: b = PB_Y; break;
	case 102: b = PB_LB; break; case 103: b = PB_RB; break; case 104: b = PB_LT; break; case 105: b = PB_RT; break;
	case 106: b = PB_L3; break; case 107: b = PB_R3; break; case 108: case 82: b = PB_START; break; case 109: b = PB_BACK; break;
	case 19: b = PB_UP; break; case 20: b = PB_DOWN; break; case 21: b = PB_LEFT; break; case 22: b = PB_RIGHT; break;
	}
	if (!padSeen) { padSeen = true; log("input: gamepad"); }
	if (b < 0) return;
	padKeyDown[b] = down;
	padUpdate(b);
}

void onPadAxes(float lx, float ly, float rx, float ry, float lt, float rt, float hx, float hy)
{
	std::lock_guard<std::mutex> g(mu);
	if (!padSeen) { padSeen = true; log("input: gamepad"); }
	axLX = lx; axLY = ly; axRX = rx; axRY = ry;
	auto set = [](int b, bool on) { if (padAxisDown[b] != on) { padAxisDown[b] = on; padUpdate(b); } };
	set(PB_LT, lt > (padAxisDown[PB_LT] ? 0.35f : 0.55f));
	set(PB_RT, rt > (padAxisDown[PB_RT] ? 0.35f : 0.55f));
	set(PB_LEFT, hx < -0.5f); set(PB_RIGHT, hx > 0.5f); set(PB_UP, hy < -0.5f); set(PB_DOWN, hy > 0.5f);
}

bool setOption(const std::string& k, const std::string& v)
{
	std::lock_guard<std::mutex> g(mu);
	auto stick = [](const std::string& s) { return s == "none" ? 0 : s == "pan" ? 1 : s == "cursor" ? 2 : s == "rotate" ? 3 : -1; };
	if (k == "touch_mode") touchMode = v == "1" ? 1 : 0;
	else if (k == "cursor_speed") { int pc = atoi(v.c_str()); if (pc >= 25 && pc <= 400) cursorSpeed = pc; }
	else if (k == "pad_pan_speed") { int pc = atoi(v.c_str()); if (pc >= 25 && pc <= 400) padPanSpeed = pc; }
	else if (k == "pad_ls") { int r = stick(v); if (r >= 0) padStick[0] = r; }
	else if (k == "pad_rs") { int r = stick(v); if (r >= 0) padStick[1] = r; }
	else if (k.rfind("pad_", 0) == 0)
	{
		for (int b = 0; b < PB_N; b++) if (k.compare(4, std::string::npos, kPadNames[b]) == 0) { binds[b] = parseBind(v); bindsSet[b] = true; return true; }
		return false;
	}
	else return false;
	return true;
}

// called once after the launcher options are read: the defaults for the buttons the launcher did not set, and a log line
void logOptions()
{
	std::lock_guard<std::mutex> g(mu);
	std::string m;
	for (int b = 0; b < PB_N; b++)
	{
		if (!bindsSet[b]) binds[b] = parseBind(kPadDefaults[b]);
		const Bind& k = binds[b];
		static const char* kn[] = {"-", "lmb", "rmb", "mmb", "rotl", "rotr", "zin", "zout"};
		char t[40];
		if (k.kind == BK_KEY) snprintf(t, sizeof t, "%s%s=%s0x%x", b ? " " : "", kPadNames[b], k.ctrl ? "ctrl+" : "", k.vk); else snprintf(t, sizeof t, "%s%s=%s", b ? " " : "", kPadNames[b], kn[k.kind]);
		m += t;
	}
	if (touchMode == 1) cursorShown = true;
	static const char* sn[] = {"none", "map", "cursor", "camera"};
	log("input: touch %s, cursor speed %d%%; gamepad: left stick %s, right stick %s, scroll speed %d%%, %s", touchMode ? "touchpad" : "gestures", cursorSpeed, sn[padStick[0]], sn[padStick[1]], padPanSpeed, m.c_str());
}

bool cursor(float& x, float& y, bool& pressed, float& size)
{
	std::lock_guard<std::mutex> g(mu);
	if (!cursorShown) return false;
	cursorHome();
	x = cSX; y = cSY; pressed = lDown || rDown || mDown; size = std::max(1.f, scrH / 540.f);   // 2x at 1080 lines (a PC cursor is 32 pixels)
	return true;
}

bool takeKeyboardToggle() { std::lock_guard<std::mutex> g(mu); bool r = kbToggle; kbToggle = false; return r; }

void onTouch(int action, int idx, int count, const float* xs, const float* ys)
{
	std::lock_guard<std::mutex> g(mu);
	enum { DOWN = 0, UP = 1, MOVE = 2, CANCEL = 3, PDOWN = 5, PUP = 6 };
	int64_t now = nowMs();
	// RA2: the on-screen key panels and the keyboard button are not drawn yet, so they take no touches
	if (onScreenButtons())
	{
		std::vector<hud::KeyEv> kev;
		bool used = hud::onTouch(action, idx, count, xs, ys, kev);
		if (used && (action == 0 || action == 5)) haptic(1);
		for (auto& k : kev) if (k.ctrl && k.down && k.vk >= '0' && k.vk <= '9') haptic(3);   // a group set by holding its button
		applyKeyEvs(kev);   // (Alt arrives as WM_SYSKEYDOWN/UP with the context bit, as on Windows)
		if (used) { swallow = (action == 0 || action == 5) ? true : swallow; if (action == 1 || action == 3) swallow = false; return; }
	}
	if (onScreenButtons())
	{
		int bx, by, bw2, bh2;
		kbButtonRect(bx, by, bw2, bh2);
		if (action == DOWN && xs[0] >= bx && xs[0] < bx + bw2 && ys[0] >= by && ys[0] < by + bh2) { kbToggle = true; swallow = true; return; }
		if (swallow) { if (action == UP || action == CANCEL) swallow = false; return; }
	}
	if (touchMode == 1) { touchpad(action, count, xs, ys, now); return; }
	if (action == 0) cursorShown = false;   // gestures: the cursor of the mouse / gamepad hides until they are used again
	if (action == DOWN && finishing)
	{
		// a new touch while the camera was still catching up: stop it there
		finishing = false; dragActive = false; dragMode = 0;
		if (rDown) { rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 0); }
	}
	if (action == DOWN)
	{
		mapTo(xs[0], ys[0]);
		{ static int nl = 0; if (nl++ < 20) log("input: DOWN screen %.0f,%.0f -> game %d,%d (back %dx%d view %d,%d %dx%d)", xs[0], ys[0], curX, curY, bw, bh, vx, vy, vw, vh); }   // every touch otherwise
		startX = xs[0]; startY = ys[0]; moved = false; downAt = now; twoMoved = false; threeSeen = false;
		push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
		// the button press is deferred: a tap clicks, a quick swipe pans the camera, hold-then-drag selects
		pending = true; dragMode = 0; startCX = curX; startCY = curY;
		onRadar = inRadar(curX, curY);
		if (onRadar) { static int nr = 0; if (nr++ < 10) log("input: touch on the minimap at %d,%d", curX, curY); }
	}
	else if (action == PDOWN)
	{
		if (count == 2)
		{
			// a second finger: abandon the one-finger gesture
			if (lDown) { lDown = false; push(WM_LBUTTONUP, mouseFlags(), xy(), 30); }
			if (rDown) { rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 30); }
			if (mDown) { mDown = false; push(WM_MBUTTONUP, mouseFlags(), xy(), 30); twoPan = false; }
			pending = false; dragMode = 0;
			twoAt = now; twoMoved = false; twoPan = false;
			twoStartX = (xs[0] + xs[1]) / 2; twoStartY = (ys[0] + ys[1]) / 2;
			lastDist = hypotf(xs[1] - xs[0], ys[1] - ys[0]); wheelAcc = 0;
		}
	}
	else if (action == MOVE)
	{
		if (count == 1 && !threeSeen)
		{
			mapTo(xs[0], ys[0]);
			if (pending && !moved && fabsf(xs[0] - startX) + fabsf(ys[0] - startY) > std::max(24, scrH / 50))
			{
				moved = true;
				int cx = curX, cy = curY;
				curX = startCX; curY = startCY;
				// minimap: the right button moves the camera there, held while the finger moves
				if (onRadar) { dragMode = 3; rDown = true; push(WM_RBUTTONDOWN, mouseFlags(), xy(), 0); }
				// (in menus every drag is a left drag: sliders, lists)
				else if (now - downAt >= 250 || hud::mouseMode(0) || rt::shellActive()) { if (!rt::shellActive()) haptic(2); dragMode = 1; lDown = true; push(WM_LBUTTONDOWN, mouseFlags(), xy(), 0); }
				else
				{
					dragMode = 2; rDown = true;
					// drag the map: the button goes down at the screen centre, so the cursor's offset (the game's scroll
					// speed) has room in every direction and never reaches the edges, where the game edge-scrolls
					if (rt::config.panInvert && vpValid && now - vpAt < 500) { curX = bw / 2; curY = bh / 2; push(WM_MOUSEMOVE, mouseFlags(), xy(), 0); }
					push(WM_RBUTTONDOWN, mouseFlags(), xy(), 0); panBegin(startX, startY);
				}
				curX = cx; curY = cy;
			}
			if (dragMode == 2) panMove(xs[0], ys[0]);
			else if (pending || dragMode) push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
		}
		else if (count == 2)
		{
			float cx = (xs[0] + xs[1]) / 2, cy = (ys[0] + ys[1]) / 2, d = hypotf(xs[1] - xs[0], ys[1] - ys[0]);
			if (fabsf(d - lastDist) > std::max(20, scrH / 40)) twoMoved = true;
			// pinch -> zoom of the picture (RA2 has no camera zoom); not while the two fingers scroll the map
			if (!twoPan && lastDist > 1 && d > 1) zoomBy(d / lastDist, cx, cy);
			lastDist = d;
			// centre drift -> camera pan (right-drag)
			if (!twoPan && fabsf(cx - twoStartX) + fabsf(cy - twoStartY) > std::max(60, scrH / 20))
			{
				twoMoved = true; twoPan = true;
				mapTo(twoStartX, twoStartY); push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
				rDown = true; push(WM_RBUTTONDOWN, mouseFlags(), xy(), 0); panBegin(twoStartX, twoStartY);   // RA2 scrolls with the right button
			}
			if (twoPan) panMove(cx, cy);
		}
	}
	else if (action == PUP)
	{
		if (count == 2 && twoPan) { twoPan = false; if (rDown) { rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 30); } }
		else if (count == 2 && !twoMoved && now - twoAt < 350)
		{
			// a tap of two fingers = cancel / command (right click)
			mapTo(twoStartX, twoStartY);
			push(WM_MOUSEMOVE, mouseFlags(), xy(), 0);
			clickWithMods(true);
		}
	}
	else if (action == UP || action == CANCEL)
	{
		// tap = left click, long press = right click; on the minimap the other way round: a tap (right click) moves the
		// camera, a long press (left click) sends the selected units there
		if (pending && dragMode == 0 && action == UP) { bool lp = now - downAt >= 600; clickWithMods((onRadar ? !lp : lp) != hud::mouseMode(1)); }   // RMB button lit: tap = right click
		if (lDown) { lDown = false; push(WM_LBUTTONUP, mouseFlags(), xy(), 40); }
		if (rDown && dragMode == 2 && dragActive && action == UP) { finishing = true; finishUntil = now + 600; pending = false; prevCount = count; return; }   // drag the map: the camera finishes the move
		if (rDown && (dragMode == 2 || dragMode == 3)) { rDown = false; push(WM_RBUTTONUP, mouseFlags(), xy(), 40); }
		if (mDown) { mDown = false; twoPan = false; push(WM_MBUTTONUP, mouseFlags(), xy(), 40); }
		pending = false; dragMode = 0;
		threeSeen = false;
	}
	prevCount = count;
}

namespace
{
int vkOf(int a, int& chr, bool shift)
{
	chr = 0;
	if (a >= 29 && a <= 54) { int l = a - 29; chr = shift ? 'A' + l : 'a' + l; return 'A' + l; }   // AKEYCODE_A..Z
	if (a >= 7 && a <= 16) { int d = a - 7; static const char sh[] = ")!@#$%^&*("; chr = shift ? sh[d] : '0' + d; return '0' + d; }
	switch (a)
	{
	case 62: chr = ' '; return 0x20;
	case 66: chr = 13; return 0x0d;
	case 67: chr = 8; return 0x08;
	case 111: case 4: return 0x1b;   // ESC / BACK
	case 61: chr = 9; return 0x09;
	case 19: return 0x26; case 20: return 0x28; case 21: return 0x25; case 22: return 0x27;
	case 112: return 0x2e; case 122: return 0x24; case 123: return 0x23; case 92: return 0x21; case 93: return 0x22;
	case 59: case 60: return 0x10; case 113: case 114: return 0x11; case 57: case 58: return 0x12;
	case 69: chr = shift ? '_' : '-'; return 0xbd; case 70: chr = shift ? '+' : '='; return 0xbb;
	case 55: chr = shift ? '<' : ','; return 0xbc; case 56: chr = shift ? '>' : '.'; return 0xbe;
	case 76: chr = shift ? '?' : '/'; return 0xbf; case 74: chr = shift ? ':' : ';'; return 0xba; case 75: chr = shift ? '"' : '\''; return 0xde;
	case 71: chr = shift ? '{' : '['; return 0xdb; case 72: chr = shift ? '}' : ']'; return 0xdd; case 73: chr = shift ? '|' : '\\'; return 0xdc;
	case 68: chr = shift ? '~' : '`'; return 0xc0;
	case 124: return 0x2d; case 115: return 0x14; case 121: return 0x13; case 116: return 0x91; case 143: return 0x90;   // Insert, Caps Lock, Pause, Scroll Lock, Num Lock
	case 154: chr = '/'; return 0x6f; case 155: chr = '*'; return 0x6a; case 156: chr = '-'; return 0x6d; case 157: chr = '+'; return 0x6b;   // number pad
	case 158: chr = '.'; return 0x6e; case 160: chr = 13; return 0x0d;
	}
	if (a >= 144 && a <= 153) { chr = '0' + (a - 144); return 0x60 + (a - 144); }   // number pad 0-9
	if (a >= 131 && a <= 142) return 0x70 + (a - 131);   // F1..F12
	return 0;
}
}

void onChar(unsigned cu)
{
	std::lock_guard<std::mutex> g(mu);
	if (cu == '\n' || cu == '\r') return;   // Enter comes through onKey
	int vk = 0;
	if (cu >= 'a' && cu <= 'z') vk = 'A' + (cu - 'a'); else if (cu >= 'A' && cu <= 'Z') vk = cu; else if (cu >= '0' && cu <= '9') vk = cu; else if (cu == ' ') vk = 0x20;
	if (vk) push(WM_KEYDOWN, vk, 1, 0);
	push(WM_CHAR, cu, 1, 0);
	if (vk) push(WM_KEYUP, vk, 1u | 0xc0000000u, 0);
}

void onKey(bool down, int a, int meta)
{
	std::lock_guard<std::mutex> g(mu);
	bool shift = (meta & 0x1) != 0 || keys[0x10];
	int chr;
	int vk = vkOf(a, chr, shift);
	if (!vk) return;
	keyEvent(vk, down);
	if (down && chr && !keys[0x11] && !keys[0x12]) push(WM_CHAR, chr, 1, 0);
	if (!kbSeen) { kbSeen = true; log("input: physical keyboard"); }
}
}

// ---- guest side: the Win32 message pump
namespace
{
bool pollMsg(Msg& out)
{
	std::lock_guard<std::mutex> g(mu);
	if (!started)
	{
		started = true;
		q.push_front({kHwnd, WM_SETFOCUS, 0, 0, 0, 0, 0});
		q.push_front({kHwnd, WM_ACTIVATE, 1, 0, 0, 0, 0});
		q.push_front({kHwnd, WM_ACTIVATEAPP, 1, 0, 0, 0, 0});
	}
	if (q.empty() || q.front().readyAt > nowMs()) return false;
	out = q.front();
	q.pop_front();
	switch (out.msg)
	{
	case WM_LBUTTONDOWN: lGot = true; break; case WM_LBUTTONUP: lGot = false; break;
	case WM_RBUTTONDOWN: rGot = true; break; case WM_RBUTTONUP: rGot = false; break;
	case WM_MBUTTONDOWN: mGot = true; break; case WM_MBUTTONUP: mGot = false; break;
	}
	return true;
}
void fillMsg(uint32_t p, const Msg& m)
{
	guest::store<uint32_t>(p, m.hwnd); guest::store<uint32_t>(p + 4, m.msg); guest::store<uint32_t>(p + 8, m.wp); guest::store<uint32_t>(p + 12, m.lp);
	guest::store<uint32_t>(p + 16, (uint32_t)nowMs()); guest::store<int32_t>(p + 20, m.x); guest::store<int32_t>(p + 24, m.y);
}
int16_t keyState(uint32_t vk)
{
	std::lock_guard<std::mutex> g(mu);
	// mouse buttons as the game's message queue sees them: a tap is queued as down+up at once, and the game must still
	// see the button held while it handles the down message (minimap camera jump)
	bool d = vk < 256 && (vk == 1 ? lGot : vk == 2 ? rGot : vk == 4 ? mGot : keys[vk]);
	{ static const bool tr = getenv("RA2_TRACECUR") != nullptr; static int n = 0; if (tr && vk <= 2 && (n++ % 500 == 0 || d)) log("keyState(%u) #%d -> %d", vk, n, d); }
	return d ? (int16_t)0x8001 : 0;
}
}

namespace input
{
// The message queue for the window manager (user32_wm.cpp): it routes, paints and dispatches.
void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
	std::lock_guard<std::mutex> g(mu);
	q.push_back({hwnd, msg, wp, lp, 0, curX, curY});
}
// The first ready message that `accept` takes (it may rewrite hwnd / lParam: routing); removed when `remove`.
bool takeIf(const std::function<bool(uint32_t& hwnd, uint32_t msg, uint32_t& lp)>& accept, uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, bool remove)
{
	{
		std::lock_guard<std::mutex> g(mu);
		if (!started)
		{
			started = true;
			q.push_front({kHwnd, WM_SETFOCUS, 0, 0, 0, 0, 0});
			q.push_front({kHwnd, WM_ACTIVATE, 1, 0, 0, 0, 0});
			q.push_front({kHwnd, WM_ACTIVATEAPP, 1, 0, 0, 0, 0});
		}
	}
	std::unique_lock<std::mutex> g(mu);
	int64_t now = nowMs();
	for (auto it = q.begin(); it != q.end(); ++it)
	{
		if (it->readyAt > now) break;
		uint32_t h = it->hwnd, l = it->lp;
		g.unlock();
		bool ok = accept(h, it->msg, l);
		g.lock();
		if (!ok) continue;
		hwnd = h; msg = it->msg; wp = it->wp; lp = l;
		if (remove)
		{
			switch (msg)
			{
			case WM_LBUTTONDOWN: lGot = true; break; case WM_LBUTTONUP: lGot = false; break;
			case WM_RBUTTONDOWN: rGot = true; break; case WM_RBUTTONUP: rGot = false; break;
			case WM_MBUTTONDOWN: mGot = true; break; case WM_MBUTTONUP: mGot = false; break;
			}
			q.erase(it);
		}
		return true;
	}
	return false;
}
bool take(uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, int& x, int& y, bool remove)
{
	Msg m;
	if (!pollMsg(m)) return false;
	hwnd = m.hwnd; msg = m.msg; wp = m.wp; lp = m.lp; x = m.x; y = m.y;
	if (!remove) { std::lock_guard<std::mutex> g(mu); q.push_front(m); }
	return true;
}
}
IMP_ID("USER32.dll", "GetKeyState", GetKeyState, 4) { SET((uint32_t)(int32_t)keyState(ARG(0))); }
IMP_ID("USER32.dll", "GetAsyncKeyState", GetAsyncKeyState, 4) { SET((uint32_t)(int32_t)keyState(ARG(0))); }

// MapVirtualKey for the game: 0 key -> scan code, 1 / 3 scan code -> key, 2 key -> character
uint32_t input::mapVirtualKey(uint32_t code, uint32_t type)
{
	if (type == 0 || type == 4) return scanOf(code) & 0xff;
	if (type == 1 || type == 3)
	{
		for (uint32_t vk = 1; vk < 256; vk++)
			if ((scanOf(vk) & 0xff) == (code & 0xff) && !(scanOf(vk) & 0x100)) return vk;
		return 0;
	}
	if (type == 2) return (code >= '0' && code <= '9') || (code >= 'A' && code <= 'Z') || code == ' ' ? code : 0;
	return 0;
}
