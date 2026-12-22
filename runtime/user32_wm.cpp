// A small window manager for USER32: the game window, the shell's dialogs (built from the game's DIALOG resources)
// and the standard controls in them (button, static, edit, list box, combo box, scroll bar, trackbar). The game
// subclasses the controls with its own window procedures and draws them itself on its DirectDraw surface, so the
// controls here keep state and send the notifications Windows sends; they draw nothing.
//
// Messages: the input queue (input.cpp) carries posted and input messages; mouse messages go to the window under the
// cursor (or the capture), keys to the focus; WM_PAINT and WM_TIMER are generated when the queue is empty.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <strings.h>
#include <string>
#include <thread>
#include <vector>

#include "input.h"
#include "rt.h"
#include "shellwide.h"
#include "ddraw.h"

using namespace rt;

#define U "USER32.dll"
#define FIRST(n, ...) do { static int cnt_ = 0; if (cnt_++ < (n)) log(__VA_ARGS__); } while (0)

namespace
{
enum : uint32_t
{
	WM_CREATE = 0x01, WM_DESTROY = 0x02, WM_MOVE = 0x03, WM_SIZE = 0x05, WM_SETFOCUS = 0x07, WM_KILLFOCUS = 0x08, WM_ENABLE = 0x0a,
	WM_SETTEXT = 0x0c, WM_GETTEXT = 0x0d, WM_GETTEXTLENGTH = 0x0e, WM_PAINT = 0x0f, WM_CLOSE = 0x10, WM_ERASEBKGND = 0x14,
	WM_SHOWWINDOW = 0x18, WM_SETCURSOR = 0x20, WM_MOUSEACTIVATE = 0x21, WM_DRAWITEM = 0x2b, WM_MEASUREITEM = 0x2c, WM_SETFONT = 0x30,
	WM_GETFONT = 0x31, WM_WINDOWPOSCHANGED = 0x47, WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82, WM_NCHITTEST = 0x84, WM_GETDLGCODE = 0x87,
	WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_INITDIALOG = 0x110, WM_COMMAND = 0x111, WM_TIMER = 0x113,
	WM_HSCROLL = 0x114, WM_VSCROLL = 0x115, WM_CTLCOLORBTN = 0x135, WM_CTLCOLORSTATIC = 0x138,
	WM_MOUSEFIRST = 0x200, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_LBUTTONDBLCLK = 0x203,
	WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205, WM_MOUSELAST = 0x20e, WM_QUIT = 0x12,
};
constexpr uint32_t WS_CHILD = 0x40000000, WS_VISIBLE = 0x10000000, WS_DISABLED = 0x08000000, WS_TABSTOP = 0x00010000;
constexpr uint32_t kMain = 0x30001;

enum Kind { KGame, KDialog, KButton, KStatic, KEdit, KList, KCombo, KScroll, KTrack, KOther, KCount };
const char* kKindClass[KCount] = {"", "#32770", "button", "static", "edit", "listbox", "combobox", "scrollbar", "msctls_trackbar32", ""};

struct Win
{
	uint32_t hwnd = 0, parent = 0, id = 0, style = 0, exstyle = 0;
	Kind kind = KOther;
	std::string cls;
	uint32_t proc = 0;              // what GWL_WNDPROC returns: the game's procedure or a built-in stub
	int x = 0, y = 0, w = 0, h = 0; // in the parent's client area
	std::string text;
	bool invalid = true, destroyed = false;
	uint32_t userdata = 0, font = 0;
	std::map<int, uint32_t> extra;  // SetWindowLong with other indices (DWL_USER, class extra)
	std::vector<uint32_t> children;
	// dialogs
	uint32_t dlgProc = 0, msgResult = 0, endResult = 0;
	bool ended = false;
	// controls
	uint32_t check = 0;
	bool pressed = false;
	std::vector<std::pair<std::string, uint32_t>> items;
	int sel = -1, top = 0, itemH = 16;
	int rmin = 0, rmax = 100, pos = 0, page = 0;
	int dropH = 0;                  // combo box: the height given at creation (selection field + drop-down list)
	bool dropped = false;
	bool visible() const { return (style & WS_VISIBLE) != 0; }
	bool enabled() const { return !(style & WS_DISABLED); }
};

std::recursive_mutex mu;
std::map<uint32_t, Win> wins;
std::map<std::string, uint32_t> classProcs;   // registered classes (lower case) -> window procedure
uint32_t nextHwnd = kMain;
uint32_t focusWin = 0, captureWin = 0;
int cursorX = -1, cursorY = -1;   // where the last mouse message was (-1: none yet)
uint32_t builtinProc[KCount] = {};
bool quitPosted = false;

struct Timer { uint32_t hwnd, id, ms, proc; std::chrono::steady_clock::time_point next; };
std::vector<Timer> timers;

Win* get(uint32_t h) { auto it = wins.find(h); return it == wins.end() || it->second.destroyed ? nullptr : &it->second; }
std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

// absolute position of a window's client origin (the game window is at the screen origin)
void origin(uint32_t h, int& x, int& y)
{
	x = y = 0;
	for (Win* w = get(h); w && w->hwnd != kMain && (w->style & WS_CHILD || w->parent); w = get(w->parent)) { x += w->x; y += w->y; }
}
// the main window covers the display mode the game set (the touch layer may still be showing the previous picture)
void mainSize(int& w, int& h) { ddraw::mode(w, h); }

uint32_t send(CPU* c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
	uint32_t proc;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		Win* w = get(hwnd);
		if (!w || !w->proc) return 0;
		proc = w->proc;
	}
	static const bool msglog = getenv("RA2_MSGLOG") != nullptr;
	if (msglog && msg != WM_TIMER && msg != 0x4e3 && msg != 0x4e4) log("send %x msg %x wp %x lp %x", hwnd, msg, wp, lp);
	uint32_t r = callGuestRet(c, proc, {hwnd, msg, wp, lp}, 16);
	if (msg == WM_DRAWITEM && getenv("RA2_TRACEDRAW")) { static int n = 0; if (++n == atoi(getenv("RA2_TRACEDRAW"))) { log("ring after WM_DRAWITEM #%d (id %x):", n, wp); traceDumpCurrent(256); } }
	return r;
}
void notifyParent(CPU* c, Win* w, uint32_t code)
{
	uint32_t parent = w->parent, id = w->id, hwnd = w->hwnd;
	if (parent) send(c, parent, WM_COMMAND, (code << 16) | (id & 0xffff), hwnd);
}

uint32_t defProc(CPU* c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

// ---- built-in control procedures (one stub per kind; imports::current->user = kind)
int itemAt(Win* w, int y) { int i = w->top + (w->itemH > 0 ? y / w->itemH : 0); return i >= 0 && i < (int)w->items.size() ? i : -1; }
uint32_t putText(uint32_t dst, uint32_t cap, const std::string& s)
{
	if (!cap || !dst) return 0;
	uint32_t n = std::min<uint32_t>((uint32_t)s.size(), cap - 1);
	memcpy(guest::host(dst), s.data(), n);
	guest::store<uint8_t>(dst + n, 0);
	return n;
}
bool listHasStrings(const Win* w)
{
	if (w->kind == KList) return (w->style & 0x40) || !(w->style & 0x30);    // LBS_HASSTRINGS or not owner-drawn
	return (w->style & 0x200) || !(w->style & 0x30);                          // CBS_HASSTRINGS / CBS_OWNERDRAW*
}
// list box and combo box share the item messages (offsets differ)
bool listMsg(CPU* c, Win* w, uint32_t m, uint32_t wp, uint32_t lp, uint32_t& r)
{
	bool lb = w->kind == KList;
	auto is = [&](uint32_t lbm, uint32_t cbm) { return m == (lb ? lbm : cbm); };
	auto itemFrom = [&](uint32_t p) { return listHasStrings(w) ? std::make_pair(p ? gstr(p) : std::string(), 0u) : std::make_pair(std::string(), p); };
	int n = (int)w->items.size();
	if (is(0x180, 0x143)) { w->items.push_back(itemFrom(lp)); r = (uint32_t)n; w->invalid = true; return true; }   // ADDSTRING
	if (is(0x181, 0x14a)) { int i = (int)wp; if (i < 0 || i > n) i = n; w->items.insert(w->items.begin() + i, itemFrom(lp)); r = (uint32_t)i; w->invalid = true; return true; }
	if (is(0x182, 0x144)) { if ((int)wp >= 0 && (int)wp < n) { w->items.erase(w->items.begin() + wp); if (w->sel >= (int)w->items.size()) w->sel = -1; } r = (uint32_t)w->items.size(); w->invalid = true; return true; }
	if (is(0x184, 0x14b)) { w->items.clear(); w->sel = -1; w->top = 0; r = 0; w->invalid = true; return true; }
	if (is(0x186, 0x14e)) { w->sel = (int)wp < n ? (int)wp : -1; r = (uint32_t)w->sel; w->invalid = true; return true; }   // SETCURSEL
	if (is(0x188, 0x147)) { r = (uint32_t)w->sel; return true; }                                                           // GETCURSEL
	if (is(0x18b, 0x146)) { r = (uint32_t)n; return true; }                                                                // GETCOUNT
	if (is(0x189, 0x148)) { if ((int)wp < 0 || (int)wp >= n) { r = 0xffffffff; return true; }                              // GETTEXT
		if (listHasStrings(w)) { r = putText(lp, 0x10000, w->items[wp].first); } else { guest::store<uint32_t>(lp, w->items[wp].second); r = 4; } return true; }
	if (is(0x18a, 0x149)) { r = (int)wp >= 0 && (int)wp < n ? (uint32_t)w->items[wp].first.size() : 0xffffffff; return true; }
	if (is(0x199, 0x150)) { r = (int)wp >= 0 && (int)wp < n ? w->items[wp].second : 0xffffffff; return true; }           // GETITEMDATA
	if (is(0x19a, 0x151)) { if ((int)wp >= 0 && (int)wp < n) w->items[wp].second = lp; r = 0; return true; }             // SETITEMDATA
	if (is(0x18f, 0x14c) || is(0x1a2, 0x158))                                                                               // FINDSTRING(EXACT)
	{
		std::string s = lp ? lower(gstr(lp)) : "";
		bool exact = is(0x1a2, 0x158);
		r = 0xffffffff;
		for (int i = 0; i < n; i++)
		{
			std::string t = lower(w->items[i].first);
			if (exact ? t == s : t.rfind(s, 0) == 0) { r = (uint32_t)i; break; }
		}
		return true;
	}
	if (!lb && m == 0x14d) { uint32_t i; listMsg(c, w, 0x14c, wp, lp, i); if (i != 0xffffffff) w->sel = (int)i; r = i; return true; }   // CB_SELECTSTRING
	if (lb && m == 0x187) { r = (int)wp == w->sel ? 1 : 0; return true; }                                                  // LB_GETSEL
	if (lb && m == 0x185) { if (lp == 0xffffffff || (int)lp < n) w->sel = wp ? (int)lp : -1; r = 0; return true; }         // LB_SETSEL
	if (lb && m == 0x197) { w->top = std::max(0, (int)wp); r = 0; w->invalid = true; return true; }                         // LB_SETTOPINDEX
	if (lb && m == 0x18e) { r = (uint32_t)w->top; return true; }                                                           // LB_GETTOPINDEX
	if (!lb && m == 0x153 && wp == 0xffffffff) { if ((int)lp > 0) w->h = (int)lp + 6; r = 0; return true; }                // CB_SETITEMHEIGHT(-1): the selection field
	if (!lb && m == 0x154 && wp == 0xffffffff) { r = (uint32_t)std::max(0, w->h - 6); return true; }
	if (is(0x1a0, 0x153)) { if ((int)lp > 0) w->itemH = (int)lp; r = 0; return true; }                                      // SETITEMHEIGHT
	if (is(0x1a1, 0x154)) { r = (uint32_t)w->itemH; return true; }                                                          // GETITEMHEIGHT
	if (!lb && m == 0x152)                                                                                                  // CB_GETDROPPEDCONTROLRECT (screen)
	{
		int x, y; origin(w->hwnd, x, y);
		int h = std::max(w->dropH, w->h + w->itemH * std::min<int>(std::max<int>((int)w->items.size(), 1), 8) + 2);
		// the whole combo box when dropped down: the selection field and the list
		guest::store<int32_t>(lp, x); guest::store<int32_t>(lp + 4, y); guest::store<int32_t>(lp + 8, x + w->w); guest::store<int32_t>(lp + 12, y + h);
		r = 1; return true;
	}
	if (!lb && m == 0x14f) { w->dropped = wp != 0; r = 1; return true; }                                                    // CB_SHOWDROPDOWN
	if (!lb && m == 0x157) { r = w->dropped ? 1 : 0; return true; }                                                          // CB_GETDROPPEDSTATE
	if (lb && m == 0x198) { if (lp) { guest::store<int32_t>(lp, 0); guest::store<int32_t>(lp + 4, ((int)wp - w->top) * w->itemH);
		guest::store<int32_t>(lp + 8, w->w); guest::store<int32_t>(lp + 12, ((int)wp - w->top + 1) * w->itemH); } r = 0; return true; }   // LB_GETITEMRECT
	if (lb && m == 0x1a9) { int i = itemAt(w, (int16_t)(lp >> 16)); r = i < 0 ? 0x10000u | (uint32_t)n : (uint32_t)i; return true; }   // LB_ITEMFROMPOINT
	return false;
}

uint32_t controlProc(CPU* c, Kind kind, uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp)
{
	static const bool msglog = getenv("RA2_MSGLOG") != nullptr;
	if (msglog && m != WM_TIMER) log("builtin %s %x msg %x wp %x lp %x", kKindClass[kind], hwnd, m, wp, lp);
	std::unique_lock<std::recursive_mutex> l(mu);
	Win* w = get(hwnd);
	if (!w) return 0;
	uint32_t r = 0;
	switch (m)
	{
	case WM_SETTEXT: w->text = lp ? gstr(lp) : ""; w->invalid = true; return 1;
	case WM_GETTEXT: return putText(lp, wp, w->text);
	case WM_GETTEXTLENGTH: return (uint32_t)w->text.size();
	case WM_SETFONT: w->font = wp; return 0;
	case WM_GETFONT: return w->font;
	}
	if ((kind == KList || kind == KCombo) && listMsg(c, w, m, wp, lp, r)) return r;
	switch (kind)
	{
	case KButton:
	{
		uint32_t type = w->style & 0xf;
		switch (m)
		{
		case 0xf0: return w->check;                                   // BM_GETCHECK
		case 0xf1: w->check = wp; w->invalid = true; return 0;        // BM_SETCHECK
		case 0xf2: return w->check | (w->pressed ? 4 : 0);            // BM_GETSTATE
		case 0xf3: w->pressed = wp != 0; w->invalid = true; return 0; // BM_SETSTATE
		case 0xf5:                                                    // BM_CLICK
			l.unlock(); notifyParent(c, w, 0); return 0;
		case WM_GETDLGCODE: return type == 1 ? 0x2010 : 0x2000;
		case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
			if (!w->enabled()) return 0;
			w->pressed = true; w->invalid = true; captureWin = hwnd; focusWin = hwnd;
			return 0;
		case WM_LBUTTONUP:
		{
			bool was = w->pressed;
			w->pressed = false; w->invalid = true;
			if (captureWin == hwnd) captureWin = 0;
			int x = (int16_t)(lp & 0xffff), y = (int16_t)(lp >> 16);
			if (was && x >= 0 && y >= 0 && x < w->w && y < w->h)
			{
				if (type == 3 || type == 6) w->check = w->check ? 0 : 1;   // BS_AUTOCHECKBOX / AUTO3STATE
				if (type == 9)                                              // BS_AUTORADIOBUTTON: siblings off
				{
					if (Win* p = get(w->parent))
						for (uint32_t s : p->children) if (Win* sw = get(s); sw && sw->kind == KButton && (sw->style & 0xf) == 9) sw->check = 0;
					w->check = 1;
				}
				l.unlock();
				notifyParent(c, w, 0);   // BN_CLICKED
			}
			return 0;
		}
		case WM_PAINT:
			if (type == 0xb)   // BS_OWNERDRAW: the parent draws (WM_DRAWITEM)
			{
				uint32_t dis = gmalloc(48);
				// DRAWITEMSTRUCT: CtlType (ODT_BUTTON), CtlID, itemID, itemAction (ODA_DRAWENTIRE), itemState, hwndItem, hDC, rcItem, itemData
				const uint32_t v[12] = {4u, w->id, 0u, 1u, (w->pressed ? 1u : 0u) | (w->enabled() ? 0u : 4u) | (focusWin == hwnd ? 0x10u : 0u),
					hwnd, 0x60001u, 0u, 0u, (uint32_t)w->w, (uint32_t)w->h, 0u};
				for (int i = 0; i < 12; i++) guest::store<uint32_t>(dis + 4 * i, v[i]);
				w->invalid = false;
				uint32_t parent = w->parent, id = w->id;
				l.unlock();
				send(c, parent, WM_DRAWITEM, id, dis);
				gfree(dis);
				return 0;
			}
			break;
		}
		break;
	}
	case KStatic:
		if (m == WM_LBUTTONUP && (w->style & 0x100)) { l.unlock(); notifyParent(c, w, 0); return 0; }   // SS_NOTIFY: STN_CLICKED
		if (m == 0x170 || m == 0x172) { uint32_t o = w->extra[-100]; w->extra[-100] = lp; return o; }  // STM_SETICON / SETIMAGE
		break;
	case KEdit:
		switch (m)
		{
		case 0xc5: w->extra[-101] = wp; return 0;   // EM_LIMITTEXT
		case 0xb0: if (wp) guest::store<uint32_t>(wp, 0); if (lp) guest::store<uint32_t>(lp, (uint32_t)w->text.size()); return (uint32_t)w->text.size() << 16;
		case 0xb1: return 0;                        // EM_SETSEL
		case WM_GETDLGCODE: return 0x81;            // DLGC_WANTCHARS | DLGC_HASSETSEL
		case WM_LBUTTONDOWN: focusWin = hwnd; return 0;
		case WM_CHAR:
		{
			uint32_t lim = w->extra.count(-101) && w->extra[-101] ? w->extra[-101] : 0x7ffffffe;
			if (wp == 8) { if (!w->text.empty()) w->text.pop_back(); }
			else if (wp >= 32 && w->text.size() < lim) w->text += (char)wp;
			else return 0;
			w->invalid = true;
			l.unlock();
			notifyParent(c, w, 0x300);   // EN_CHANGE
			return 0;
		}
		}
		break;
	case KList:
		if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK)
		{
			int i = itemAt(w, (int16_t)(lp >> 16));
			focusWin = hwnd;
			if (i >= 0) { w->sel = i; w->invalid = true; }
			if (w->style & 1)   // LBS_NOTIFY
			{
				l.unlock();
				notifyParent(c, w, m == WM_LBUTTONDBLCLK ? 2 : 1);   // LBN_DBLCLK / LBN_SELCHANGE
			}
			return 0;
		}
		if (m == WM_GETDLGCODE) return 0x5;
		break;
	case KCombo:
		if (m == WM_LBUTTONDOWN && !w->items.empty())
		{
			// no drop-down list here: a tap selects the next item
			w->sel = (w->sel + 1) % (int)w->items.size();
			w->text = w->items[w->sel].first;
			w->invalid = true;
			l.unlock();
			notifyParent(c, w, 1);   // CBN_SELCHANGE
			return 0;
		}
		break;
	case KScroll:
		switch (m)
		{
		case 0xe0: { int o = w->pos; w->pos = std::clamp((int)wp, w->rmin, w->rmax); w->invalid = true; return (uint32_t)o; }   // SBM_SETPOS
		case 0xe1: return (uint32_t)w->pos;
		case 0xe2: w->rmin = (int)wp; w->rmax = (int)lp; return 0;
		case 0xe3: if (wp) guest::store<int32_t>(wp, w->rmin); if (lp) guest::store<int32_t>(lp, w->rmax); return 0;
		case 0xe9: case 0xea:   // SBM_SETSCROLLINFO / GETSCROLLINFO (SCROLLINFO: size, mask, min, max, page, pos, trackpos)
		{
			uint32_t si = lp, mask = guest::load<uint32_t>(si + 4);
			if (m == 0xe9)
			{
				if (mask & 1) { w->rmin = (int)guest::load<uint32_t>(si + 8); w->rmax = (int)guest::load<uint32_t>(si + 12); }
				if (mask & 2) w->page = (int)guest::load<uint32_t>(si + 16);
				if (mask & 4) w->pos = (int)guest::load<uint32_t>(si + 20);
				w->invalid = true;
				return (uint32_t)w->pos;
			}
			guest::store<int32_t>(si + 8, w->rmin); guest::store<int32_t>(si + 12, w->rmax); guest::store<int32_t>(si + 16, w->page);
			guest::store<int32_t>(si + 20, w->pos); guest::store<int32_t>(si + 24, w->pos);
			return 1;
		}
		}
		break;
	case KTrack:
		switch (m)
		{
		case 0x400: return (uint32_t)w->pos;                                    // TBM_GETPOS
		case 0x401: return (uint32_t)w->rmin;
		case 0x402: return (uint32_t)w->rmax;
		case 0x405: w->pos = std::clamp((int)lp, w->rmin, w->rmax); w->invalid = true; return 0;   // TBM_SETPOS
		case 0x406: w->rmin = (int16_t)(lp & 0xffff); w->rmax = (int16_t)(lp >> 16); return 0;     // TBM_SETRANGE
		case 0x407: w->rmin = (int)lp; return 0;
		case 0x408: w->rmax = (int)lp; return 0;
		case WM_LBUTTONDOWN: case WM_MOUSEMOVE:
			if (m == WM_MOUSEMOVE && !(wp & 1)) break;
			if (w->w > 0)
			{
				int x = (int16_t)(lp & 0xffff);
				w->pos = std::clamp(w->rmin + (w->rmax - w->rmin) * x / w->w, w->rmin, w->rmax);
				w->invalid = true;
				captureWin = hwnd;
				uint32_t parent = w->parent, pos = (uint32_t)w->pos;
				l.unlock();
				send(c, parent, WM_HSCROLL, (pos << 16) | 5 /*TB_THUMBTRACK*/, hwnd);
				return 0;
			}
			break;
		case WM_LBUTTONUP: if (captureWin == hwnd) captureWin = 0; { uint32_t parent = w->parent; l.unlock(); send(c, parent, WM_HSCROLL, 8 /*TB_ENDTRACK*/, hwnd); } return 0;
		}
		break;
	default: break;
	}
	l.unlock();
	return defProc(c, hwnd, m, wp, lp);
}

uint32_t dialogProc(CPU* c, uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp)
{
	uint32_t dp;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		Win* w = get(hwnd);
		if (!w) return 0;
		dp = w->dlgProc;
	}
	if (dp)
	{
		uint32_t r = callGuestRet(c, dp, {hwnd, m, wp, lp}, 16);
		if (r)
		{
			// messages whose result is the dialog procedure's own return value; others return DWL_MSGRESULT
			if (m == WM_INITDIALOG || m == 0x133 || m == WM_CTLCOLORBTN || m == WM_CTLCOLORSTATIC || (m >= 0x132 && m <= 0x138) || m == 0x2e || m == 0x2f) return r;
			std::lock_guard<std::recursive_mutex> l(mu);
			Win* w = get(hwnd);
			return w ? w->msgResult : 0;
		}
	}
	if (m == WM_CLOSE) return 0;   // dialogs do not close themselves (the dialog procedure ends them)
	return defProc(c, hwnd, m, wp, lp);
}

void builtin(CPU* c)
{
	Kind k = (Kind)imports::current->user;
	uint32_t r = k == KDialog ? dialogProc(c, ARG(0), ARG(1), ARG(2), ARG(3)) : controlProc(c, k, ARG(0), ARG(1), ARG(2), ARG(3));
	SET(r);
}
uint32_t builtinFor(Kind k)
{
	if (!builtinProc[k]) builtinProc[k] = imports::addDynamic("user32.dll", std::string("wndproc:") + (k == KOther ? "default" : kKindClass[k]), builtin, 16, k);
	return builtinProc[k];
}
Kind kindOf(const std::string& cls)
{
	std::string lc = lower(cls);
	for (int k = KDialog; k < KOther; k++) if (lc == kKindClass[k]) return (Kind)k;
	return KOther;
}

// A window that goes away (destroyed or hidden) uncovers what was below it: as on Windows, the windows it overlapped
// get repainted (the game's menus redraw themselves only on WM_PAINT; without this the screen kept showing the
// closed save dialog over the in-game menu)
void uncover(uint32_t gone)
{
	int gx, gy;
	Win* g = get(gone);
	if (!g || !g->visible()) return;
	origin(gone, gx, gy);
	int gr = gx + g->w, gb = gy + g->h;
	std::vector<uint32_t> st = {kMain};
	while (!st.empty())
	{
		uint32_t h = st.back(); st.pop_back();
		if (h == gone) continue;
		Win* w = get(h);
		if (!w || w->destroyed || !w->visible()) continue;
		int x, y; origin(h, x, y);
		int ww = h == kMain ? 0 : w->w, wh = h == kMain ? 0 : w->h;
		if (h == kMain) mainSize(ww, wh);
		if (x < gr && y < gb && x + ww > gx && y + wh > gy) w->invalid = true;
		for (uint32_t k : w->children) st.push_back(k);
	}
}

void destroy(CPU* c, uint32_t h)
{
	{ std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(h); if (w && w->parent && !(get(w->parent) && get(w->parent)->destroyed)) uncover(h); }
	std::vector<uint32_t> kids;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		Win* w = get(h);
		if (!w) return;
		kids = w->children;
	}
	for (uint32_t k : kids) destroy(c, k);
	send(c, h, WM_DESTROY, 0, 0);
	send(c, h, WM_NCDESTROY, 0, 0);
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(h);
	if (!w) return;
	if (Win* p = get(w->parent)) p->children.erase(std::remove(p->children.begin(), p->children.end(), h), p->children.end());
	w->destroyed = true;
	if (focusWin == h) focusWin = w->parent;
	if (captureWin == h) captureWin = 0;
	timers.erase(std::remove_if(timers.begin(), timers.end(), [h](const Timer& t) { return t.hwnd == h; }), timers.end());
}

uint32_t create(CPU* c, uint32_t exstyle, const std::string& cls, const std::string& title, uint32_t style, int x, int y, int w, int h,
	uint32_t parent, uint32_t id, uint32_t param, uint32_t dlgProc = 0)
{
	uint32_t hwnd;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		hwnd = nextHwnd++;
		Win& n = wins[hwnd];
		n.hwnd = hwnd;
		n.parent = parent;
		n.id = (style & WS_CHILD) ? id : 0;
		n.style = style; n.exstyle = exstyle;
		n.cls = cls;
		n.kind = dlgProc ? KDialog : kindOf(cls);
		auto cp = classProcs.find(lower(cls));
		n.proc = n.kind == KOther && cp != classProcs.end() ? cp->second : builtinFor(n.kind == KOther && cp == classProcs.end() ? KOther : n.kind);
		if (n.kind == KOther && cp != classProcs.end()) n.kind = KGame;
		n.dlgProc = dlgProc;
		if (hwnd == kMain) { int mw, mh; mainSize(mw, mh); n.x = n.y = 0; n.w = mw; n.h = mh; }
		else { n.x = x; n.y = y; n.w = w; n.h = h; }
		n.text = title;
		if (n.kind == KCombo || n.kind == KList) n.itemH = 16;
		// like Windows: a drop-down combo box's window is only its selection field; the height asked for includes the list
		if (n.kind == KCombo && (style & 3) >= 2) { n.dropH = h; n.h = std::min(h, n.itemH + 6); }
		if (Win* p = get(parent)) p->children.push_back(hwnd);
	}
	if (!dlgProc)
	{
		uint32_t cs = gmalloc(48);   // CREATESTRUCTA
		uint32_t clsS = newStr(cls), titleS = newStr(title);
		const uint32_t v[12] = {param, 0x400000u, 0u, parent, (uint32_t)h, (uint32_t)w, (uint32_t)y, (uint32_t)x, style, titleS, clsS, exstyle};
		for (int i = 0; i < 12; i++) guest::store<uint32_t>(cs + 4 * i, v[i]);
		send(c, hwnd, WM_NCCREATE, 0, cs);
		send(c, hwnd, WM_CREATE, 0, cs);
		gfree(cs);
	}
	return hwnd;
}

// ---- dialog templates (DLGTEMPLATE / DLGTEMPLATEEX)
struct Reader
{
	uint32_t p;
	uint16_t u16() { uint16_t v = guest::load<uint16_t>(p); p += 2; return v; }
	uint32_t u32() { uint32_t v = guest::load<uint32_t>(p); p += 4; return v; }
	// sz_Or_Ord: 0 (none), 0xFFFF + ordinal, or a UTF-16 string
	std::string szOrOrd(uint16_t* ord = nullptr)
	{
		uint16_t f = u16();
		if (f == 0) return "";
		if (f == 0xffff) { uint16_t o = u16(); if (ord) *ord = o; return "#" + std::to_string(o); }
		std::string s(1, (char)f);
		for (uint16_t ch; (ch = u16()) != 0;) s += ch < 128 ? (char)ch : '?';
		return s;
	}
	void align4() { p = (p + 3) & ~3u; }
};

// dialog units -> pixels (base units of the 8 pt dialog font)
constexpr int kBaseX = 6, kBaseY = 13;
int dux(int v) { return v * kBaseX / 4; }
int duy(int v) { return v * kBaseY / 8; }

uint32_t createDialog(CPU* c, uint32_t tmpl, uint32_t parent, uint32_t proc, uint32_t param)
{
	Reader r{tmpl};
	bool ex = guest::load<uint16_t>(tmpl) == 1 && guest::load<uint16_t>(tmpl + 2) == 0xffff;
	uint32_t style, exstyle;
	uint16_t count;
	int x, y, cx, cy;
	if (ex) { r.p += 4; r.u32(); exstyle = r.u32(); style = r.u32(); }
	else { style = r.u32(); exstyle = r.u32(); }
	count = r.u16();
	x = (int16_t)r.u16(); y = (int16_t)r.u16(); cx = (int16_t)r.u16(); cy = (int16_t)r.u16();
	r.szOrOrd();                       // menu
	std::string cls = r.szOrOrd();     // class
	std::string title = r.szOrOrd();
	if (style & 0x40)                  // DS_SETFONT
	{
		r.u16();
		if (ex) { r.u16(); r.u16(); }
		r.szOrOrd();
	}
	int px = dux(x), py = duy(y), pw = dux(cx), ph = duy(cy);
	if (style & 0x800)   // DS_CENTER
	{
		int mw, mh; mainSize(mw, mh);
		px = (mw - pw) / 2; py = (mh - ph) / 2;
	}
	log("dialog: template %08x %s, %u items, %d,%d %dx%d du -> %d,%d %dx%d px, style %x, '%s'", tmpl, ex ? "EX" : "", count, x, y, cx, cy, px, py, pw, ph, style, title.c_str());
	uint32_t dlg = create(c, exstyle, cls.empty() ? "#32770" : cls, title, style & ~WS_CHILD ? style : style, px, py, pw, ph, parent ? parent : kMain, 0, param, proc);
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		if (Win* d = get(dlg)) { d->kind = KDialog; d->proc = builtinFor(KDialog); d->style |= WS_CHILD; }
	}
	uint32_t firstTab = 0;
	for (uint16_t i = 0; i < count; i++)
	{
		r.align4();
		uint32_t istyle, iex, iid;
		if (ex) { r.u32(); iex = r.u32(); istyle = r.u32(); }
		else { istyle = r.u32(); iex = r.u32(); }
		int ix = (int16_t)r.u16(), iy = (int16_t)r.u16(), icx = (int16_t)r.u16(), icy = (int16_t)r.u16();
		iid = ex ? r.u32() : r.u16();
		uint16_t ord = 0;
		std::string icls = r.szOrOrd(&ord);
		// the names GetClassName returns on Windows (the game compares them case-sensitively)
		if (ord) { static const char* atoms[] = {"Button", "Edit", "Static", "ListBox", "ScrollBar", "ComboBox"}; icls = ord >= 0x80 && ord <= 0x85 ? atoms[ord - 0x80] : icls; }
		std::string ititle = r.szOrOrd();
		uint16_t extra = r.u16();
		r.p += extra;
		uint32_t h = create(c, iex, icls, ititle, istyle | WS_CHILD, dux(ix), duy(iy), dux(icx), duy(icy), dlg, iid, 0);
		FIRST(400, "dialog %x item %u: id %u class %s style %x %d,%d %dx%d '%s' -> %x", dlg, i, iid, icls.c_str(), istyle, dux(ix), duy(iy), dux(icx), duy(icy), ititle.c_str(), h);
		if (!firstTab && (istyle & WS_TABSTOP) && (istyle & WS_VISIBLE)) firstTab = h;
	}
	uint32_t r0 = send(c, dlg, WM_INITDIALOG, firstTab, param);
	if (r0 && firstTab) { std::lock_guard<std::recursive_mutex> l(mu); focusWin = firstTab; }
	return dlg;
}
uint32_t templateOf(uint32_t name)
{
	// FindResourceA(0, name, RT_DIALOG) / LoadResource are in win32_ra2.cpp: walk again here
	uint32_t pe = guest::load<uint32_t>(imageBase + 0x3c);
	uint32_t rva = guest::load<uint32_t>(imageBase + pe + 24 + 96 + 2 * 8);
	if (!rva) return 0;
	uint32_t root = imageBase + rva;
	auto find = [&](uint32_t dir, uint32_t id) -> uint32_t {
		uint16_t nn = guest::load<uint16_t>(dir + 12), ni = guest::load<uint16_t>(dir + 14);
		std::string nm = id >= 0x10000 ? lower(gstr(id)) : "";
		for (uint32_t i = 0; i < (uint32_t)nn + ni; i++)
		{
			uint32_t e = dir + 16 + 8 * i, n = guest::load<uint32_t>(e), off = guest::load<uint32_t>(e + 4);
			bool match;
			if (n & 0x80000000)
			{
				if (nm.empty()) continue;
				uint32_t s = root + (n & 0x7fffffff);
				std::string t;
				for (uint16_t k = 0, len = guest::load<uint16_t>(s); k < len; k++) t += (char)tolower(guest::load<uint16_t>(s + 2 + 2 * k));
				match = t == nm;
			}
			else match = nm.empty() && n == id;
			if (match) return off;
		}
		return 0xffffffff;
	};
	uint32_t t = find(root, 5);
	if (t == 0xffffffff || !(t & 0x80000000)) return 0;
	uint32_t n = find(root + (t & 0x7fffffff), name);
	if (n == 0xffffffff || !(n & 0x80000000)) return 0;
	uint32_t lang = guest::load<uint32_t>(root + (n & 0x7fffffff) + 16 + 4);
	return imageBase + guest::load<uint32_t>(root + lang);
}

// ---- default window procedure
uint32_t defProc(CPU* c, uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp)
{
	std::unique_lock<std::recursive_mutex> l(mu);
	Win* w = get(hwnd);
	switch (m)
	{
	case WM_PAINT: if (w) w->invalid = false; return 0;
	case WM_ERASEBKGND: return 1;
	case WM_SETTEXT: if (w) w->text = lp ? gstr(lp) : ""; return 1;
	case WM_GETTEXT: return w ? putText(lp, wp, w->text) : 0;
	case WM_GETTEXTLENGTH: return w ? (uint32_t)w->text.size() : 0;
	case WM_NCHITTEST: return 1;           // HTCLIENT
	case WM_MOUSEACTIVATE: return 1;       // MA_ACTIVATE
	case WM_SETCURSOR: return 0;
	case WM_NCCREATE: return 1;
	case WM_CLOSE: l.unlock(); destroy(c, hwnd); return 0;
	case WM_GETDLGCODE: return 0;
	}
	return 0;
}

// ---- routing of queued messages
uint32_t childAt(uint32_t h, int x, int y)   // x, y in h's client area
{
	Win* w = get(h);
	if (!w) return h;
	for (auto it = w->children.rbegin(); it != w->children.rend(); ++it)
	{
		Win* k = get(*it);
		if (!k || !k->visible()) continue;
		// static controls without SS_NOTIFY answer WM_NCHITTEST with HTTRANSPARENT: the mouse goes to what is below them
		// (the campaign screen's side icons are such statics; the dialog hit-tests them itself)
		if (k->kind == KStatic && !(k->style & 0x100)) continue;
		if (x >= k->x && y >= k->y && x < k->x + k->w && y < k->y + k->h)
			return k->enabled() ? childAt(*it, x - k->x, y - k->y) : h;
	}
	return h;
}
void route(uint32_t& hwnd, uint32_t msg, uint32_t& lp)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && msg != 0x20a && hwnd == kMain)
	{
		int x = (int16_t)(lp & 0xffff), y = (int16_t)(lp >> 16);
		cursorX = x; cursorY = y;   // GetCursorPos (the main window's client area starts at the screen origin)
		uint32_t t = captureWin && get(captureWin) ? captureWin : childAt(kMain, x, y);
		if (t != kMain)
		{
			int ox, oy;
			origin(t, ox, oy);
			x -= ox; y -= oy;
			hwnd = t;
			lp = (uint32_t)(x & 0xffff) | ((uint32_t)(y & 0xffff) << 16);
		}
	}
	else if ((msg >= WM_KEYDOWN && msg <= 0x109) && hwnd == kMain && focusWin && focusWin != kMain && get(focusWin))
		hwnd = focusWin;
}
// WM_TIMER / WM_PAINT when nothing is queued
bool synth(uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, bool remove, uint32_t fMin = 0, uint32_t fMax = 0)
{
	auto inRange = [&](uint32_t m) { return (!fMin && !fMax) || (m >= fMin && m <= fMax); };
	std::lock_guard<std::recursive_mutex> l(mu);
	auto now = std::chrono::steady_clock::now();
	for (auto& t : timers)
		if (inRange(WM_TIMER) && now >= t.next)
		{
			if (remove) t.next = now + std::chrono::milliseconds(t.ms);
			hwnd = t.hwnd; msg = WM_TIMER; wp = t.id; lp = t.proc;
			return true;
		}
	if (!inRange(WM_PAINT)) return false;
	// parents paint before their children
	std::vector<uint32_t> stack = {kMain};
	while (!stack.empty())
	{
		uint32_t h = stack.back();
		stack.pop_back();
		Win* w = get(h);
		if (!w || !w->visible()) continue;
		if (w->invalid) { hwnd = h; msg = WM_PAINT; wp = lp = 0; return true; }
		for (auto it = w->children.rbegin(); it != w->children.rend(); ++it) stack.push_back(*it);
	}
	return false;
}
bool isUnder(uint32_t h, uint32_t top)   // h is top or a descendant of it
{
	for (Win* w = get(h); w; w = get(w->parent)) if (w->hwnd == top) return true;
	return false;
}
// PeekMessage / GetMessage filters: hwnd (0: any; else the window and its children), message range (0, 0: all)
bool nextMsg(uint32_t& hwnd, uint32_t& msg, uint32_t& wp, uint32_t& lp, bool remove, uint32_t fHwnd = 0, uint32_t fMin = 0, uint32_t fMax = 0)
{
	auto inRange = [&](uint32_t m) { return (!fMin && !fMax) || (m >= fMin && m <= fMax); };
	auto accept = [&](uint32_t& h, uint32_t m, uint32_t& l) {
		if (!inRange(m)) return false;
		route(h, m, l);
		if (fHwnd && fHwnd != 0xffffffff) { std::lock_guard<std::recursive_mutex> g(mu); if (!isUnder(h, fHwnd)) return false; }
		return true;
	};
	if (input::takeIf(accept, hwnd, msg, wp, lp, remove)) return true;
	if (quitPosted && inRange(WM_QUIT)) { hwnd = 0; msg = WM_QUIT; wp = lp = 0; if (remove) quitPosted = false; return true; }
	if (!synth(hwnd, msg, wp, lp, remove, fMin, fMax)) return false;
	if (fHwnd && fHwnd != 0xffffffff) { std::lock_guard<std::recursive_mutex> g(mu); if (!isUnder(hwnd, fHwnd)) return false; }
	return true;
}
void fill(uint32_t p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
	float cx = 0, cy = 0, sz; bool pr;
	input::cursor(cx, cy, pr, sz);
	guest::store<uint32_t>(p, hwnd); guest::store<uint32_t>(p + 4, msg); guest::store<uint32_t>(p + 8, wp); guest::store<uint32_t>(p + 12, lp);
	guest::store<uint32_t>(p + 16, (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	guest::store<int32_t>(p + 20, (int32_t)cx); guest::store<int32_t>(p + 24, (int32_t)cy);
}
uint32_t dispatch(CPU* c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
	if (msg == WM_TIMER && lp) return callGuestRet(c, lp, {hwnd, msg, wp, 0u}, 16);
	// like Windows, a window whose WM_PAINT handler validates nothing (no BeginPaint / ValidateRect / DefWindowProc)
	// gets WM_PAINT again: the shell animates its dialogs that way
	return send(c, hwnd, msg, wp, lp);
}

// test input for the PC runner: RA2_CLICKS="ms:x,y;ms:kVK" (ms after start; kVK = a key press, e.g. k27 = Esc)
struct TestClick { int64_t at; int x, y; bool done; int vk = 0; int phase = 0; };   // phase: 0 down (then up 100 ms later), 1 up
std::vector<TestClick> testClicks = [] {
	std::vector<TestClick> v;
	if (const char* e = getenv("RA2_CLICKS"))
		for (const char* p = e; *p;)
		{
			TestClick t{strtoll(p, (char**)&p, 10), 0, 0, false};
			if (*p == ':' && p[1] == 'k') t.vk = (int)strtol(p + 2, (char**)&p, 10);
			else if (*p == ':') t.x = (int)strtol(p + 1, (char**)&p, 10);
			if (*p == ',') t.y = (int)strtol(p + 1, (char**)&p, 10);
			v.push_back(t);
			while (*p && *p != ';') p++;
			if (*p == ';') p++;
		}
	return v;
}();
auto startTime = std::chrono::steady_clock::now();
void testInput()
{
	int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
	for (auto& t : testClicks)
		if (!t.done && ms >= t.at)
		{
			t.done = true;
			if (t.vk)
			{
				log("test key %d", t.vk);
				input::post(kMain, WM_KEYDOWN, (uint32_t)t.vk, t.vk == 27 ? 0x00010001u : 1u);
				input::post(kMain, WM_KEYUP, (uint32_t)t.vk, t.vk == 27 ? 0xC0010001u : 0xC0000001u);
				continue;
			}
			// RA2_CLICKSHOWN: points of the picture as shown (wide menus), like touches
			if (static const bool shown = getenv("RA2_CLICKSHOWN") != nullptr; shown && t.phase == 0) shellwide::toGame(t.x, t.y);
			uint32_t lp = (uint32_t)(t.x & 0xffff) | ((uint32_t)t.y << 16);
			if (t.phase == 1) { input::post(kMain, WM_LBUTTONUP, 0, lp); continue; }
			log("test click at %d,%d", t.x, t.y);
			input::post(kMain, WM_MOUSEMOVE, 0, lp);
			input::post(kMain, WM_LBUTTONDOWN, 1, lp);
			TestClick up = t; up.at = ms + (getenv("RA2_HOLD") ? atoi(getenv("RA2_HOLD")) : 100); up.done = false; up.phase = 1;
			testClicks.push_back(up);
			break;   // (the vector grew)
		}
}
}

// ================= window classes and windows
IMP_ID(U, "RegisterClassA", RegisterClassA, 4)
{
	uint32_t wc = ARG(0);
	std::string name = wc ? (guest::load<uint32_t>(wc + 36) >= 0x10000 ? gstr(guest::load<uint32_t>(wc + 36)) : "#atom") : "";
	{ std::lock_guard<std::recursive_mutex> l(mu); classProcs[lower(name)] = guest::load<uint32_t>(wc + 4); }
	log("RegisterClassA(%s): wndproc %x", name.c_str(), guest::load<uint32_t>(wc + 4));
	SET(0xc001);
}
IMP_ID(U, "CreateWindowExA", CreateWindowExA, 48)
{
	std::string cls = ARG(1) >= 0x10000 ? gstr(ARG(1)) : "#" + std::to_string(ARG(1));
	std::string title = ARG(2) ? gstr(ARG(2)) : "";
	uint32_t h = create(c, ARG(0), cls, title, ARG(3), (int)ARG(4), (int)ARG(5), (int)ARG(6), (int)ARG(7), ARG(8), ARG(9), ARG(11));
	log("CreateWindowExA(class %s, '%s', style %x, %d,%d %dx%d, parent %x) -> %x", cls.c_str(), title.c_str(), ARG(3), (int)ARG(4), (int)ARG(5), (int)ARG(6), (int)ARG(7), ARG(8), h);
	SET(h);
}
IMP_ID(U, "DestroyWindow", DestroyWindow, 4) { destroy(c, ARG(0)); SET(1); }
IMP_ID(U, "CloseWindow", CloseWindow, 4) { SET(1); }
IMP_ID(U, "ShowWindow", ShowWindow, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	if (!w) { SET(0); return; }
	bool was = w->visible();
	if (was && !ARG(1)) uncover(ARG(0));
	if (ARG(1)) w->style |= WS_VISIBLE; else w->style &= ~WS_VISIBLE;
	w->invalid = true;
	SET(was);
}
IMP_ID(U, "UpdateWindow", UpdateWindow, 4)
{
	bool inv;
	{ std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); inv = w && w->invalid && w->visible(); }
	if (inv) dispatch(c, ARG(0), WM_PAINT, 0, 0);
	SET(1);
}
static void moveTo(CPU* c, uint32_t h, int x, int y, int cx, int cy, bool move, bool size)
{
	{ static const bool msglog = getenv("RA2_MSGLOG") != nullptr; if (msglog) log("move %x to %d,%d %dx%d (%d%d)", h, x, y, cx, cy, move, size); }
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		Win* w = get(h);
		if (!w) return;
		if (move && h != kMain) { w->x = x; w->y = y; }
		if (size && h != kMain)
		{
			w->w = cx;
			if (w->dropH) w->dropH = cy;   // a drop-down combo box keeps its selection field's height; this sizes the list
			else w->h = cy;
		}
		cy = w->h;
		w->invalid = true;
	}
	if (size) send(c, h, WM_SIZE, 0, (uint32_t)(cx & 0xffff) | ((uint32_t)cy << 16));
}
IMP_ID(U, "MoveWindow", MoveWindow, 24) { moveTo(c, ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), true, true); SET(1); }
IMP_ID(U, "SetWindowPos", SetWindowPos, 28)
{
	uint32_t f = ARG(6);
	moveTo(c, ARG(0), (int)ARG(2), (int)ARG(3), (int)ARG(4), (int)ARG(5), !(f & 2), !(f & 1));
	std::lock_guard<std::recursive_mutex> l(mu);
	if (Win* w = get(ARG(0)))
	{
		if (f & 0x40) w->style |= WS_VISIBLE;     // SWP_SHOWWINDOW
		if (f & 0x80) { uncover(ARG(0)); w->style &= ~WS_VISIBLE; }   // SWP_HIDEWINDOW
	}
	SET(1);
}
IMP_ID(U, "GetWindowRect", GetWindowRect, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	int x = 0, y = 0, cw = 0, ch = 0;
	if (w) { origin(ARG(0), x, y); cw = w->w; ch = w->h; if (ARG(0) == kMain) mainSize(cw, ch); }
	guest::store<int32_t>(ARG(1), x); guest::store<int32_t>(ARG(1) + 4, y); guest::store<int32_t>(ARG(1) + 8, x + cw); guest::store<int32_t>(ARG(1) + 12, y + ch);
	SET(w != nullptr);
}
IMP_ID(U, "GetClientRect", GetClientRect, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	int cw = 0, ch = 0;
	if (!w || ARG(0) == kMain) mainSize(cw, ch); else { cw = w->w; ch = w->h; }
	guest::store<int32_t>(ARG(1), 0); guest::store<int32_t>(ARG(1) + 4, 0); guest::store<int32_t>(ARG(1) + 8, cw); guest::store<int32_t>(ARG(1) + 12, ch);
	SET(1);
}
IMP_ID(U, "ClientToScreen", ClientToScreen, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	int x, y; origin(ARG(0), x, y);
	guest::store<int32_t>(ARG(1), guest::load<int32_t>(ARG(1)) + x); guest::store<int32_t>(ARG(1) + 4, guest::load<int32_t>(ARG(1) + 4) + y);
	SET(1);
}
IMP_ID(U, "ScreenToClient", ScreenToClient, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	int x, y; origin(ARG(0), x, y);
	guest::store<int32_t>(ARG(1), guest::load<int32_t>(ARG(1)) - x); guest::store<int32_t>(ARG(1) + 4, guest::load<int32_t>(ARG(1) + 4) - y);
	SET(1);
}
IMP_ID(U, "GetParent", GetParent, 4) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); SET(w ? w->parent : 0); }
IMP_ID(U, "GetWindow", GetWindow, 8)
{
	// GW_HWNDFIRST 0, LAST 1, NEXT 2, PREV 3, OWNER 4, CHILD 5
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	uint32_t r = 0;
	if (w)
	{
		if (ARG(1) == 5) r = w->children.empty() ? 0 : w->children.front();
		else if (ARG(1) == 4) r = 0;
		else if (Win* p = get(w->parent))
		{
			auto& s = p->children;
			auto it = std::find(s.begin(), s.end(), ARG(0));
			if (ARG(1) == 0) r = s.front();
			else if (ARG(1) == 1) r = s.back();
			else if (ARG(1) == 2 && it != s.end() && it + 1 != s.end()) r = *(it + 1);
			else if (ARG(1) == 3 && it != s.begin() && it != s.end()) r = *(it - 1);
		}
	}
	SET(r);
}
IMP_ID(U, "GetTopWindow", GetTopWindow, 4) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0) ? ARG(0) : kMain); SET(w && !w->children.empty() ? w->children.back() : 0); }
IMP_ID(U, "GetDlgItem", GetDlgItem, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	uint32_t r = 0;
	if (w) for (uint32_t k : w->children) if (Win* kw = get(k); kw && kw->id == ARG(1)) { r = k; break; }
	SET(r);
}
IMP_ID(U, "GetDlgCtrlID", GetDlgCtrlID, 4) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); SET(w ? w->id : 0); }
IMP_ID(U, "GetClassNameA", GetClassNameA, 12) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); SET(putText(ARG(1), ARG(2), w ? w->cls : "")); }
IMP_ID(U, "IsWindowVisible", IsWindowVisible, 4) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); SET(w && w->visible()); }
IMP_ID(U, "IsWindowEnabled", IsWindowEnabled, 4) { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); SET(w && w->enabled()); }
IMP_ID(U, "EnableWindow", EnableWindow, 8)
{
	bool was = false;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		Win* w = get(ARG(0));
		if (!w) { SET(0); return; }
		was = !w->enabled();
		if (ARG(1)) w->style &= ~WS_DISABLED; else w->style |= WS_DISABLED;
		w->invalid = true;
	}
	send(c, ARG(0), WM_ENABLE, ARG(1) ? 1 : 0, 0);
	SET(was);
}
IMP_ID(U, "EnumChildWindows", EnumChildWindows, 12)
{
	std::vector<uint32_t> all;
	{
		std::lock_guard<std::recursive_mutex> l(mu);
		std::vector<uint32_t> st = {ARG(0) ? ARG(0) : kMain};
		while (!st.empty())
		{
			uint32_t h = st.back(); st.pop_back();
			if (Win* w = get(h)) for (auto it = w->children.rbegin(); it != w->children.rend(); ++it) { all.push_back(*it); st.push_back(*it); }
		}
	}
	for (uint32_t h : all) if (!callGuestRet(c, ARG(1), {h, ARG(2)}, 8)) break;
	SET(1);
}
IMP_ID(U, "WindowFromPoint", WindowFromPoint, 8) { std::lock_guard<std::recursive_mutex> l(mu); SET(childAt(kMain, (int)ARG(0), (int)ARG(1))); }
IMP_ID(U, "ChildWindowFromPoint", ChildWindowFromPoint, 12)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	uint32_t r = ARG(0);
	if (w) for (auto it = w->children.rbegin(); it != w->children.rend(); ++it)
		if (Win* k = get(*it); k && (int)ARG(1) >= k->x && (int)ARG(2) >= k->y && (int)ARG(1) < k->x + k->w && (int)ARG(2) < k->y + k->h) { r = *it; break; }
	SET(r);
}
IMP_ID(U, "ChildWindowFromPointEx", ChildWindowFromPointEx, 16)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	uint32_t r = ARG(0);
	if (w) for (auto it = w->children.rbegin(); it != w->children.rend(); ++it)
		if (Win* k = get(*it); k && (!(ARG(3) & 1) || k->visible()) && (!(ARG(3) & 2) || k->enabled())
			&& (int)ARG(1) >= k->x && (int)ARG(2) >= k->y && (int)ARG(1) < k->x + k->w && (int)ARG(2) < k->y + k->h) { r = *it; break; }
	SET(r);
}
IMP_ID(U, "BringWindowToTop", BringWindowToTop, 4)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	if (Win* w = get(ARG(0))) if (Win* p = get(w->parent))
	{
		auto& s = p->children;
		s.erase(std::remove(s.begin(), s.end(), ARG(0)), s.end());
		s.push_back(ARG(0));
	}
	SET(1);
}
IMP_ID(U, "SetActiveWindow", SetActiveWindow, 4) { SET(kMain); }
IMP_ID(U, "GetActiveWindow", GetActiveWindow, 0) { SET(kMain); }

// ================= text, long values
IMP_ID(U, "SetWindowTextA", SetWindowTextA, 8) { send(c, ARG(0), WM_SETTEXT, 0, ARG(1)); SET(1); }
IMP_ID(U, "GetWindowTextA", GetWindowTextA, 12) { SET(send(c, ARG(0), WM_GETTEXT, ARG(2), ARG(1))); }
IMP_ID(U, "SetDlgItemTextA", SetDlgItemTextA, 12)
{
	uint32_t h = 0;
	{ std::lock_guard<std::recursive_mutex> l(mu); if (Win* w = get(ARG(0))) for (uint32_t k : w->children) if (Win* kw = get(k); kw && kw->id == ARG(1)) h = k; }
	if (h) send(c, h, WM_SETTEXT, 0, ARG(2));
	SET(h != 0);
}
static uint32_t dlgItem(uint32_t dlg, uint32_t id)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	if (Win* w = get(dlg)) for (uint32_t k : w->children) if (Win* kw = get(k); kw && kw->id == id) return k;
	return 0;
}
IMP_ID(U, "SendDlgItemMessageA", SendDlgItemMessageA, 20) { uint32_t h = dlgItem(ARG(0), ARG(1)); SET(h ? send(c, h, ARG(2), ARG(3), ARG(4)) : 0); }
IMP_ID(U, "CheckDlgButton", CheckDlgButton, 12) { uint32_t h = dlgItem(ARG(0), ARG(1)); if (h) send(c, h, 0xf1, ARG(2), 0); SET(h != 0); }
IMP_ID(U, "IsDlgButtonChecked", IsDlgButtonChecked, 8) { uint32_t h = dlgItem(ARG(0), ARG(1)); SET(h ? send(c, h, 0xf0, 0, 0) : 0); }
IMP_ID(U, "SetWindowLongA", SetWindowLongA, 12)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	if (!w) { SET(0); return; }
	int32_t i = (int32_t)ARG(1);
	uint32_t old = 0, v = ARG(2);
	switch (i)
	{
	case -4: old = w->proc; w->proc = v; if (getenv("RA2_MSGLOG")) log("subclass %x (%s): %x -> %x", w->hwnd, w->cls.c_str(), old, v); break;          // GWL_WNDPROC (DWL_DLGPROC = 4 for dialogs below)
	case -21: old = w->userdata; w->userdata = v; break; // GWL_USERDATA
	case -16: old = w->style; w->style = v; break;       // GWL_STYLE
	case -20: old = w->exstyle; w->exstyle = v; break;   // GWL_EXSTYLE
	case -12: old = w->id; w->id = v; break;             // GWL_ID
	default:
		if (w->kind == KDialog && i == 0) { old = w->msgResult; w->msgResult = v; break; }   // DWL_MSGRESULT
		if (w->kind == KDialog && i == 4) { old = w->dlgProc; w->dlgProc = v; break; }       // DWL_DLGPROC
		old = w->extra[i]; w->extra[i] = v;
	}
	SET(old);
}
IMP_ID(U, "GetWindowLongA", GetWindowLongA, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	if (!w) { SET(0); return; }
	int32_t i = (int32_t)ARG(1);
	switch (i)
	{
	case -4: SET(w->proc); return;
	case -21: SET(w->userdata); return;
	case -16: SET(w->style); return;
	case -20: SET(w->exstyle); return;
	case -12: SET(w->id); return;
	case -8: SET(w->parent); return;   // GWL_HWNDPARENT
	case -6: SET(imageBase); return;   // GWL_HINSTANCE
	}
	if (w->kind == KDialog && i == 0) { SET(w->msgResult); return; }
	if (w->kind == KDialog && i == 4) { SET(w->dlgProc); return; }
	SET(w->extra.count(i) ? w->extra[i] : 0);
}

// ================= messages
IMP_ID(U, "SendMessageA", SendMessageA, 16) { SET(send(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
IMP_ID(U, "PostMessageA", PostMessageA, 16) { input::post(ARG(0) ? ARG(0) : kMain, ARG(1), ARG(2), ARG(3)); SET(1); }
IMP_ID(U, "PostQuitMessage", PostQuitMessage, 4) { quitPosted = true; }
IMP_ID(U, "CallWindowProcA", CallWindowProcA, 20) { SET(ARG(0) ? callGuestRet(c, ARG(0), {ARG(1), ARG(2), ARG(3), ARG(4)}, 16) : 0); }
IMP_ID(U, "DefWindowProcA", DefWindowProcA, 16) { SET(defProc(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
IMP_ID(U, "TranslateMessage", TranslateMessage, 4) { SET(0); }   // the input layer already sends WM_CHAR
IMP_ID(U, "IsDialogMessageA", IsDialogMessageA, 8) { SET(0); }   // messages are dispatched normally
IMP_ID(U, "PeekMessageA", PeekMessageA, 20)
{
	testInput();
	uint32_t h, m, wp, lp;
	bool remove = ARG(4) & 1;
	{
		static int n = 0;
		if ((ARG(1) || ARG(2) || ARG(3)) && n++ < 10) log("PeekMessageA filter: hwnd %x range %x-%x flags %x", ARG(1), ARG(2), ARG(3), ARG(4));
	}
	if (!nextMsg(h, m, wp, lp, remove, ARG(1), ARG(2), ARG(3))) { SET(0); return; }
	{ static int n = 0; if (getenv("RA2_MSGLOG") && n++ < 400) log("PeekMessageA -> hwnd %x msg %x wp %x lp %x %s", h, m, wp, lp, remove ? "remove" : "peek"); }
	if (ARG(0)) fill(ARG(0), h, m, wp, lp);
	SET(1);
}
IMP_ID(U, "GetMessageA", GetMessageA, 16)
{
	uint32_t h, m, wp, lp;
	for (;;)
	{
		testInput();
		if (nextMsg(h, m, wp, lp, true, ARG(1), ARG(2), ARG(3))) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (ARG(0)) fill(ARG(0), h, m, wp, lp);
	SET(m != WM_QUIT);
}
IMP_ID(U, "DispatchMessageA", DispatchMessageA, 4)
{
	uint32_t p = ARG(0);
	{ static int n = 0; if (getenv("RA2_MSGLOG") && n++ < 400) log("DispatchMessageA hwnd %x msg %x", guest::load<uint32_t>(p), guest::load<uint32_t>(p + 4)); }
	SET(dispatch(c, guest::load<uint32_t>(p), guest::load<uint32_t>(p + 4), guest::load<uint32_t>(p + 8), guest::load<uint32_t>(p + 12)));
}

// ================= dialogs
IMP_ID(U, "CreateDialogIndirectParamA", CreateDialogIndirectParamA, 20) { log("CreateDialogIndirectParamA(template %x, parent %x, proc %x, param %x)", ARG(1), ARG(2), ARG(3), ARG(4)); SET(createDialog(c, ARG(1), ARG(2), ARG(3), ARG(4))); }
IMP_ID(U, "CreateDialogParamA", CreateDialogParamA, 20)
{
	uint32_t t = templateOf(ARG(1));
	if (!t) { log("CreateDialogParamA: template %x not found", ARG(1)); SET(0); return; }
	SET(createDialog(c, t, ARG(2), ARG(3), ARG(4)));
}
static uint32_t modal(CPU* c, uint32_t tmpl, uint32_t parent, uint32_t proc, uint32_t param)
{
	if (!tmpl) { SET(0xffffffff); return 0xffffffff; }
	uint32_t dlg = createDialog(c, tmpl, parent, proc, param);
	log("dialog %x: modal loop", dlg);
	for (;;)
	{
		{
			std::lock_guard<std::recursive_mutex> l(mu);
			Win* w = get(dlg);
			if (!w || w->ended) break;
		}
		testInput();
		uint32_t h, m, wp, lp;
		if (nextMsg(h, m, wp, lp, true)) { if (m == WM_QUIT) { quitPosted = true; break; } dispatch(c, h, m, wp, lp); }
		else std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	uint32_t r;
	{ std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(dlg); r = w ? w->endResult : 0; }
	destroy(c, dlg);
	log("dialog %x: modal loop done -> %d", dlg, (int)r);
	return r;
}
IMP_ID(U, "DialogBoxParamA", DialogBoxParamA, 20) { SET(modal(c, templateOf(ARG(1)), ARG(2), ARG(3), ARG(4))); }
IMP_ID(U, "DialogBoxIndirectParamA", DialogBoxIndirectParamA, 20) { SET(modal(c, ARG(1), ARG(2), ARG(3), ARG(4))); }
IMP_ID(U, "EndDialog", EndDialog, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	if (w) { w->ended = true; w->endResult = ARG(1); w->style &= ~WS_VISIBLE; }
	SET(w != nullptr);
}
IMP_ID(U, "GetNextDlgTabItem", GetNextDlgTabItem, 12)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* d = get(ARG(0));
	if (!d || d->children.empty()) { SET(0); return; }
	std::vector<uint32_t> tabs;
	for (uint32_t k : d->children) if (Win* kw = get(k); kw && (kw->style & WS_TABSTOP) && kw->visible() && kw->enabled()) tabs.push_back(k);
	if (tabs.empty()) { SET(0); return; }
	auto it = std::find(tabs.begin(), tabs.end(), ARG(1));
	if (it == tabs.end()) { SET(tabs.front()); return; }
	if (ARG(2)) SET(it == tabs.begin() ? tabs.back() : *(it - 1));
	else SET(it + 1 == tabs.end() ? tabs.front() : *(it + 1));
}

// ================= focus, capture
IMP_ID(U, "SetFocus", SetFocus, 4)
{
	uint32_t old;
	{ std::lock_guard<std::recursive_mutex> l(mu); old = focusWin; focusWin = ARG(0); }
	if (old && old != ARG(0)) send(c, old, WM_KILLFOCUS, ARG(0), 0);
	if (ARG(0) && old != ARG(0)) send(c, ARG(0), WM_SETFOCUS, old, 0);
	SET(old);
}
IMP_ID(U, "GetFocus", GetFocus, 0) { std::lock_guard<std::recursive_mutex> l(mu); SET(focusWin ? focusWin : kMain); }
IMP_ID(U, "SetCapture", SetCapture, 4) { std::lock_guard<std::recursive_mutex> l(mu); uint32_t o = captureWin; captureWin = ARG(0); SET(o); }
IMP_ID(U, "ReleaseCapture", ReleaseCapture, 0) { std::lock_guard<std::recursive_mutex> l(mu); captureWin = 0; SET(1); }
IMP_ID(U, "GetCapture", GetCapture, 0) { std::lock_guard<std::recursive_mutex> l(mu); SET(captureWin); }

// ================= painting
static void invalidate(uint32_t h)
{
	Win* w = get(h);
	if (!w) return;
	w->invalid = true;
	for (uint32_t k : w->children) invalidate(k);
}
IMP_ID(U, "InvalidateRect", InvalidateRect, 12) { std::lock_guard<std::recursive_mutex> l(mu); invalidate(ARG(0) ? ARG(0) : kMain); SET(1); }
IMP_ID(U, "ValidateRect", ValidateRect, 8) { std::lock_guard<std::recursive_mutex> l(mu); if (Win* w = get(ARG(0))) w->invalid = false; SET(1); }
IMP_ID(U, "RedrawWindow", RedrawWindow, 16)
{
	uint32_t f = ARG(3);
	{ std::lock_guard<std::recursive_mutex> l(mu); if (f & 1) invalidate(ARG(0) ? ARG(0) : kMain); }   // RDW_INVALIDATE
	if (f & 0x100) { bool inv; { std::lock_guard<std::recursive_mutex> l(mu); Win* w = get(ARG(0)); inv = w && w->invalid; } if (inv) dispatch(c, ARG(0), WM_PAINT, 0, 0); }   // RDW_UPDATENOW
	SET(1);
}
IMP_ID(U, "GetUpdateRect", GetUpdateRect, 12)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	bool inv = w && w->invalid;
	if (ARG(1)) { guest::store<int32_t>(ARG(1), 0); guest::store<int32_t>(ARG(1) + 4, 0); guest::store<int32_t>(ARG(1) + 8, inv ? w->w : 0); guest::store<int32_t>(ARG(1) + 12, inv ? w->h : 0); }
	SET(inv);
}
IMP_ID(U, "BeginPaint", BeginPaint, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Win* w = get(ARG(0));
	if (ARG(1))
	{
		memset(guest::host(ARG(1)), 0, 64);
		guest::store<uint32_t>(ARG(1), 0x60001);
		if (w) { guest::store<int32_t>(ARG(1) + 16, w->w); guest::store<int32_t>(ARG(1) + 20, w->h); }
	}
	if (w) w->invalid = false;
	SET(0x60001);
}
IMP_ID(U, "EndPaint", EndPaint, 8) { SET(1); }

// ================= timers
IMP_ID(U, "SetTimer", SetTimer, 16)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	uint32_t id = ARG(0) ? ARG(1) : 0x1000 + (uint32_t)timers.size();
	timers.erase(std::remove_if(timers.begin(), timers.end(), [&](const Timer& t) { return t.hwnd == ARG(0) && t.id == id; }), timers.end());
	timers.push_back({ARG(0), id, std::max<uint32_t>(ARG(2), 10), ARG(3), std::chrono::steady_clock::now() + std::chrono::milliseconds(ARG(2))});
	{ static int n = 0; if (n++ < 30 || verbose()) log("SetTimer(hwnd %x, id %u, %u ms, proc %x)", ARG(0), id, ARG(2), ARG(3)); }
	SET(id);
}
IMP_ID(U, "KillTimer", KillTimer, 8)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	timers.erase(std::remove_if(timers.begin(), timers.end(), [&](const Timer& t) { return t.hwnd == ARG(0) && t.id == ARG(1); }), timers.end());
	SET(1);
}

void rt::shellControls(std::vector<shellwide::Rect>& buttons, std::vector<shellwide::Rect>& others)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	for (auto& [h, w] : wins)
	{
		if (w.destroyed || !w.visible() || w.kind == KDialog || w.kind == KGame || !w.parent) continue;
		Win* p = get(w.parent);
		if (!p || p->kind != KDialog || !p->visible() || p->w < 780) continue;
		int x, y; origin(h, x, y);
		(w.kind == KButton ? buttons : others).push_back({x, y, w.w, w.h});
	}
}
std::vector<shellwide::Rect> rt::shellPopups()
{
	std::lock_guard<std::recursive_mutex> l(mu);
	std::vector<shellwide::Rect> v;
	for (auto& [h, w] : wins)
		if (w.kind == KDialog && w.visible() && !w.destroyed && w.w < 780 && w.h < 580)
		{
			int x, y; origin(h, x, y);
			v.push_back({x, y, w.w, w.h});
		}
	return v;
}

bool rt::shellActive()
{
	std::lock_guard<std::recursive_mutex> l(mu);
	for (auto& [h, w] : wins)
		if (w.kind == KDialog && w.visible() && !w.destroyed) return true;
	return false;
}

// The cursor is where the last mouse message put it (the middle of the screen before any): the game scrolls the map
// when it is at an edge, so a fixed (0, 0) would scroll it to the top-left corner forever.
IMP_ID(U, "GetCursorPos", GetCursorPos, 4)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	int x = cursorX, y = cursorY;
	if (x < 0) { int w, h; mainSize(w, h); x = w / 2; y = h / 2; }
	{ static const bool tr = getenv("RA2_TRACECUR") != nullptr; static int n = 0; if (tr && n++ % 500 == 0) log("GetCursorPos #%d -> %d,%d", n, x, y); }
	guest::store<int32_t>(ARG(0), x); guest::store<int32_t>(ARG(0) + 4, y);
	SET(1);
}
