// DDRAW.dll: a software DirectDraw for Red Alert 2. The game draws everything itself into 16-bit surfaces and
// blits them to the primary surface; surfaces are plain RGB565 buffers in guest memory and the primary surface is
// handed to the presenter (ddraw_present.cpp: OpenGL ES on Android, optional frame dumps on the PC runner).
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <string>
#include <map>
#include <mutex>
#include <vector>

#include "ddraw.h"
#include "input.h"
#include "rt.h"

#define DD "DDRAW.dll"
using namespace rt;

namespace
{
constexpr uint32_t DD_OK = 0, DDERR_GENERIC = 0x80004005, DDERR_INVALIDPARAMS = 0x80070057, DDERR_UNSUPPORTED = 0x80004001,
	E_NOINTERFACE = 0x80004002, DDERR_NOTFOUND = 0x887600ff, DDERR_NOCLIPPERATTACHED = 0x88760244, DDERR_NOPALETTEATTACHED = 0x887600ea;
// DDSCAPS
constexpr uint32_t CAPS_BACKBUFFER = 0x4, CAPS_COMPLEX = 0x8, CAPS_FLIP = 0x10, CAPS_FRONTBUFFER = 0x20, CAPS_OFFSCREENPLAIN = 0x40,
	CAPS_PRIMARYSURFACE = 0x200, CAPS_SYSTEMMEMORY = 0x800, CAPS_VIDEOMEMORY = 0x4000, CAPS_LOCALVIDMEM = 0x10000000;
// DDSURFACEDESC flags
constexpr uint32_t SD_CAPS = 0x1, SD_HEIGHT = 0x2, SD_WIDTH = 0x4, SD_PITCH = 0x8, SD_BACKBUFFERCOUNT = 0x20, SD_CKSRCBLT = 0x10000,
	SD_LPSURFACE = 0x800, SD_PIXELFORMAT = 0x1000;

enum Kind { KDraw, KDraw2, KSurface, KClipper, KPalette, KCount };
struct Method { const char* name; int nargs; };
using Ms = std::vector<Method>;
Ms cat(Ms a, const Ms& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
const Ms kUnk = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}};
const Ms kDrawBase = cat(kUnk, {{"Compact", 0}, {"CreateClipper", 3}, {"CreatePalette", 4}, {"CreateSurface", 3}, {"DuplicateSurface", 2},
	{"EnumDisplayModes", 4}, {"EnumSurfaces", 4}, {"FlipToGDISurface", 0}, {"GetCaps", 2}, {"GetDisplayMode", 1}, {"GetFourCCCodes", 2},
	{"GetGDISurface", 1}, {"GetMonitorFrequency", 1}, {"GetScanLine", 1}, {"GetVerticalBlankStatus", 1}, {"Initialize", 1},
	{"RestoreDisplayMode", 0}, {"SetCooperativeLevel", 2}});
const Ms kDraw1 = cat(kDrawBase, {{"SetDisplayMode", 3}, {"WaitForVerticalBlank", 2}});
const Ms kDraw2m = cat(kDrawBase, {{"SetDisplayMode", 5}, {"WaitForVerticalBlank", 2}, {"GetAvailableVidMem", 3}});
const Ms kSurf = cat(kUnk, {{"AddAttachedSurface", 1}, {"AddOverlayDirtyRect", 1}, {"Blt", 5}, {"BltBatch", 3}, {"BltFast", 5},
	{"DeleteAttachedSurface", 2}, {"EnumAttachedSurfaces", 2}, {"EnumOverlayZOrders", 3}, {"Flip", 2}, {"GetAttachedSurface", 2},
	{"GetBltStatus", 1}, {"GetCaps", 1}, {"GetClipper", 1}, {"GetColorKey", 2}, {"GetDC", 1}, {"GetFlipStatus", 1},
	{"GetOverlayPosition", 2}, {"GetPalette", 1}, {"GetPixelFormat", 1}, {"GetSurfaceDesc", 1}, {"Initialize", 2}, {"IsLost", 0},
	{"Lock", 4}, {"ReleaseDC", 1}, {"Restore", 0}, {"SetClipper", 1}, {"SetColorKey", 2}, {"SetOverlayPosition", 2}, {"SetPalette", 1},
	{"Unlock", 1}, {"UpdateOverlay", 5}, {"UpdateOverlayDisplay", 1}, {"UpdateOverlayZOrder", 2},
	{"GetDDInterface", 1}, {"PageLock", 1}, {"PageUnlock", 1}, {"SetSurfaceDesc", 2}});
const Ms kClip = cat(kUnk, {{"GetClipList", 3}, {"GetHWnd", 1}, {"Initialize", 2}, {"IsClipListChanged", 1}, {"SetClipList", 2}, {"SetHWnd", 2}});
const Ms kPal = cat(kUnk, {{"GetCaps", 1}, {"GetEntries", 4}, {"Initialize", 3}, {"SetEntries", 4}});
const Ms& methodsOf(Kind k) { static const Ms* t[KCount] = {&kDraw1, &kDraw2m, &kSurf, &kClip, &kPal}; return *t[k]; }
const char* kindName(Kind k) { static const char* n[KCount] = {"IDirectDraw", "IDirectDraw2", "IDirectDrawSurface", "IDirectDrawClipper", "IDirectDrawPalette"}; return n[k]; }

struct Obj
{
	Kind kind;
	uint32_t addr = 0, ref = 1;
	// surface
	uint32_t caps = 0, w = 0, h = 0, pitch = 0, bits = 0;   // bits: guest address of the RGB565 pixels
	bool hasKey = false;
	uint16_t key = 0;
	Obj* back = nullptr;                                     // the attached back buffer of a flipping primary
	bool locked = false;
};

std::recursive_mutex mu;
std::map<uint32_t, Obj*> objs;
uint32_t vtables[KCount] = {};
std::vector<std::pair<Kind, int>> methodIds;
Obj* primary = nullptr;
uint32_t modeW = 640, modeH = 480, modeBpp = 16;
bool modeSet = false;
const auto kT0 = std::chrono::steady_clock::now();

void dispatch(CPU* c);

uint32_t vtableFor(Kind k)
{
	if (vtables[k]) return vtables[k];
	const Ms& ms = methodsOf(k);
	uint32_t vt = gmalloc(4 * (uint32_t)ms.size());
	for (size_t i = 0; i < ms.size(); i++)
	{
		methodIds.push_back({k, (int)i});
		uint32_t stub = imports::addDynamic("ddraw.dll", std::string(kindName(k)) + "::" + ms[i].name, dispatch, 4 * (ms[i].nargs + 1), (uint32_t)methodIds.size() - 1);
		guest::store<uint32_t>(vt + 4 * (uint32_t)i, stub);
	}
	return vtables[k] = vt;
}

Obj* make(Kind k)
{
	auto* o = new Obj;
	o->kind = k;
	o->addr = gmalloc(16);
	guest::store<uint32_t>(o->addr, vtableFor(k));
	std::lock_guard<std::recursive_mutex> l(mu);
	objs[o->addr] = o;
	return o;
}
Obj* find(uint32_t a) { std::lock_guard<std::recursive_mutex> l(mu); auto it = objs.find(a); return it == objs.end() ? nullptr : it->second; }

void allocPixels(Obj* s)
{
	s->pitch = (s->w * 2 + 7) & ~7u;
	s->bits = gmalloc(std::max<uint32_t>(s->pitch * s->h, 16), 64);
	memset(guest::host(s->bits), 0, s->pitch * s->h);
}

// DDPIXELFORMAT of RGB565
void putPixelFormat(uint32_t p)
{
	memset(guest::host(p), 0, 32);
	guest::store<uint32_t>(p, 32);
	guest::store<uint32_t>(p + 4, 0x40);    // DDPF_RGB
	guest::store<uint32_t>(p + 12, 16);
	guest::store<uint32_t>(p + 16, 0xf800);
	guest::store<uint32_t>(p + 20, 0x07e0);
	guest::store<uint32_t>(p + 24, 0x001f);
}
// DDSURFACEDESC (v1, 108 bytes)
void putDesc(uint32_t d, Obj* s, bool withPointer)
{
	uint32_t size = guest::load<uint32_t>(d);
	memset(guest::host(d), 0, size >= 108 ? size : 108);
	guest::store<uint32_t>(d, size >= 108 ? size : 108);
	guest::store<uint32_t>(d + 4, SD_CAPS | SD_HEIGHT | SD_WIDTH | SD_PITCH | SD_PIXELFORMAT | (withPointer ? SD_LPSURFACE : 0));
	guest::store<uint32_t>(d + 8, s->h);
	guest::store<uint32_t>(d + 12, s->w);
	guest::store<uint32_t>(d + 16, s->pitch);
	if (withPointer) guest::store<uint32_t>(d + 36, s->bits);
	if (s->hasKey) { guest::store<uint32_t>(d + 64, s->key); guest::store<uint32_t>(d + 68, s->key); }
	putPixelFormat(d + 72);
	guest::store<uint32_t>(d + 104, s->caps);
}

struct Rect { int l, t, r, b; };
Rect readRect(uint32_t p, const Obj* s)
{
	if (!p) return {0, 0, (int)s->w, (int)s->h};
	return {(int)guest::load<uint32_t>(p), (int)guest::load<uint32_t>(p + 4), (int)guest::load<uint32_t>(p + 8), (int)guest::load<uint32_t>(p + 12)};
}

void present(Obj* s)
{
	if (!s || !s->bits) return;
	ddraw::present((const uint16_t*)guest::host(s->bits), (int)s->w, (int)s->h, (int)s->pitch);
}
bool isScreen(const Obj* s) { return s && (s->caps & CAPS_PRIMARYSURFACE); }

// copy (with stretching when the sizes differ) and an optional source colour key
void blit(Obj* dst, Rect dr, Obj* src, Rect sr, bool keyed, uint16_t key)
{
	int dw = dr.r - dr.l, dh = dr.b - dr.t, sw = sr.r - sr.l, sh = sr.b - sr.t;
	if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
	uint8_t* d0 = guest::host(dst->bits);
	const uint8_t* s0 = guest::host(src->bits);
	bool same = dw == sw && dh == sh;
	for (int y = 0; y < dh; y++)
	{
		int dy = dr.t + y;
		if (dy < 0 || dy >= (int)dst->h) continue;
		int sy = sr.t + (same ? y : (int)((int64_t)y * sh / dh));
		if (sy < 0 || sy >= (int)src->h) continue;
		uint16_t* drow = (uint16_t*)(d0 + (size_t)dy * dst->pitch);
		const uint16_t* srow = (const uint16_t*)(s0 + (size_t)sy * src->pitch);
		if (same && !keyed && dr.l >= 0 && sr.l >= 0 && dr.r <= (int)dst->w && sr.r <= (int)src->w)
		{
			memmove(drow + dr.l, srow + sr.l, (size_t)dw * 2);
			continue;
		}
		for (int x = 0; x < dw; x++)
		{
			int dx = dr.l + x, sx = sr.l + (same ? x : (int)((int64_t)x * sw / dw));
			if (dx < 0 || dx >= (int)dst->w || sx < 0 || sx >= (int)src->w) continue;
			uint16_t v = srow[sx];
			if (keyed && v == key) continue;
			drow[dx] = v;
		}
	}
}
void fill(Obj* dst, Rect r, uint16_t color)
{
	r.l = std::max(r.l, 0); r.t = std::max(r.t, 0); r.r = std::min(r.r, (int)dst->w); r.b = std::min(r.b, (int)dst->h);
	for (int y = r.t; y < r.b; y++)
	{
		uint16_t* row = (uint16_t*)(guest::host(dst->bits) + (size_t)y * dst->pitch);
		std::fill(row + r.l, row + r.r, color);
	}
}

uint32_t createSurface(uint32_t desc, uint32_t out)
{
	uint32_t flags = guest::load<uint32_t>(desc + 4), caps = (flags & SD_CAPS) ? guest::load<uint32_t>(desc + 104) : 0;
	Obj* s = make(KSurface);
	s->caps = caps;
	if (caps & CAPS_PRIMARYSURFACE)
	{
		s->w = modeW; s->h = modeH;
		s->caps |= CAPS_VIDEOMEMORY | CAPS_LOCALVIDMEM | CAPS_FRONTBUFFER;
		primary = s;
		input::setBackSize((int)s->w, (int)s->h);
		if ((flags & SD_BACKBUFFERCOUNT) && guest::load<uint32_t>(desc + 20))
		{
			Obj* b = make(KSurface);
			b->caps = CAPS_BACKBUFFER | CAPS_VIDEOMEMORY | CAPS_LOCALVIDMEM | (caps & (CAPS_FLIP | CAPS_COMPLEX));
			b->w = s->w; b->h = s->h;
			allocPixels(b);
			s->back = b;
		}
	}
	else
	{
		s->w = (flags & SD_WIDTH) ? guest::load<uint32_t>(desc + 12) : modeW;
		s->h = (flags & SD_HEIGHT) ? guest::load<uint32_t>(desc + 8) : modeH;
		if (!(caps & CAPS_SYSTEMMEMORY)) s->caps |= CAPS_VIDEOMEMORY | CAPS_LOCALVIDMEM;
	}
	if (flags & SD_CKSRCBLT) { s->hasKey = true; s->key = (uint16_t)guest::load<uint32_t>(desc + 64); }
	allocPixels(s);
	log("ddraw: CreateSurface caps %x %ux%u%s -> %08x (pixels %08x)", caps, s->w, s->h, s->back ? " +back buffer" : "", s->addr, s->bits);
	guest::store<uint32_t>(out, s->addr);
	return DD_OK;
}

void dispatch(CPU* c)
{
	auto [kind, mi] = methodIds[imports::current->user];
	const char* name = methodsOf(kind)[mi].name;
	uint32_t self = ARG(0);
	Obj* o = find(self);
	auto is = [&](const char* n) { return strcmp(name, n) == 0; };
	{
		static std::map<std::string, int> seen;
		std::lock_guard<std::recursive_mutex> l(mu);
		std::string key = std::string(kindName(kind)) + "::" + name;
		if (seen[key]++ < 3 && !is("Lock") && !is("Unlock") && !is("BltFast") && !is("Blt"))
			log("ddraw: %s(%08x, %08x, %08x, %08x)", key.c_str(), ARG(1), ARG(2), ARG(3), ARG(4));
	}
	if (!o) { log("ddraw: %s on unknown object %08x", name, self); SET(DDERR_INVALIDPARAMS); return; }

	// ---- IUnknown
	if (is("AddRef")) { SET(++o->ref); return; }
	if (is("Release")) { SET(o->ref > 1 ? --o->ref : 0); return; }   // objects are kept: the game may still hold pointers
	if (is("QueryInterface"))
	{
		const uint8_t* g = guest::host(ARG(1));
		uint32_t d1 = guest::load<uint32_t>(ARG(1));
		log("ddraw: QueryInterface %s {%08x-%04x-...}", kindName(kind), d1, *(const uint16_t*)(g + 4));
		if (kind == KDraw || kind == KDraw2)
		{
			// IID_IDirectDraw {6C14DB80} / IID_IDirectDraw2 {B3A6F3E0}
			if (d1 == 0xb3a6f3e0u) { Obj* d2 = make(KDraw2); guest::store<uint32_t>(ARG(2), d2->addr); SET(DD_OK); return; }
			if (d1 == 0x6c14db80u) { o->ref++; guest::store<uint32_t>(ARG(2), self); SET(DD_OK); return; }
		}
		if (kind == KSurface && (d1 == 0x6c14db81u || d1 == 0x57805885u || d1 == 0xda044e00u))   // IDirectDrawSurface / 2 / 3: one vtable
		{
			o->ref++; guest::store<uint32_t>(ARG(2), self); SET(DD_OK); return;
		}
		guest::store<uint32_t>(ARG(2), 0);
		SET(E_NOINTERFACE);
		return;
	}

	if (kind == KDraw || kind == KDraw2)
	{
		if (is("SetCooperativeLevel") || is("Compact") || is("RestoreDisplayMode") || is("FlipToGDISurface") || is("Initialize")) { SET(DD_OK); return; }
		if (is("SetDisplayMode"))
		{
			modeW = ARG(1); modeH = ARG(2); modeBpp = ARG(3); modeSet = true;
			log("ddraw: SetDisplayMode %ux%u %u bpp", modeW, modeH, modeBpp);
			input::setBackSize((int)modeW, (int)modeH);
			SET(modeBpp == 16 ? DD_OK : DDERR_UNSUPPORTED);
			return;
		}
		if (is("CreateSurface")) { SET(createSurface(ARG(1), ARG(2))); return; }
		if (is("CreateClipper")) { Obj* k = make(KClipper); guest::store<uint32_t>(ARG(2), k->addr); SET(DD_OK); return; }
		if (is("CreatePalette")) { Obj* p = make(KPalette); guest::store<uint32_t>(ARG(3), p->addr); SET(DD_OK); return; }
		if (is("EnumDisplayModes"))
		{
			// (flags, desc filter, context, callback): 16-bit modes; the callback returns 0 to stop
			// (the screen-shaped mode the Android app picks comes first)
			uint32_t modes[8][2] = {{rt::config.wideW, rt::config.wideH}, {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 720}, {1920, 1080}};
			uint32_t d = gmalloc(108);
			for (auto& m : modes)
			{
				if (!m[0] || !m[1]) continue;
				Obj tmp; tmp.w = m[0]; tmp.h = m[1]; tmp.pitch = m[0] * 2;
				guest::store<uint32_t>(d, 108);
				putDesc(d, &tmp, false);
				if (!callGuestRet(c, ARG(4), {d, ARG(3)}, 8)) break;
			}
			gfree(d);
			SET(DD_OK);
			return;
		}
		if (is("GetDisplayMode"))
		{
			Obj tmp; tmp.w = modeW; tmp.h = modeH; tmp.pitch = modeW * 2;
			putDesc(ARG(1), &tmp, false);
			SET(DD_OK);
			return;
		}
		if (is("GetCaps"))
		{
			// DDCAPS: hardware blits with colour keys and plenty of video memory
			for (int i = 1; i <= 2; i++)
			{
				uint32_t p = ARG(i);
				if (!p) continue;
				uint32_t size = guest::load<uint32_t>(p);
				memset(guest::host(p), 0, std::max<uint32_t>(size, 4));
				guest::store<uint32_t>(p, size);
				if (size >= 64)
				{
					guest::store<uint32_t>(p + 4, 0x40 | 0x200 | 0x400);   // DDCAPS_BLT | BLTCOLORFILL | BLTSTRETCH
					guest::store<uint32_t>(p + 12, 0x200);                  // CKEY: DDCKEYCAPS_SRCBLT
					guest::store<uint32_t>(p + 60, 256u << 20);             // total video memory
					guest::store<uint32_t>(p + 64, 256u << 20);             // free
				}
			}
			SET(DD_OK);
			return;
		}
		if (is("GetAvailableVidMem")) { if (ARG(2)) guest::store<uint32_t>(ARG(2), 256u << 20); if (ARG(3)) guest::store<uint32_t>(ARG(3), 256u << 20); SET(DD_OK); return; }
		if (is("GetMonitorFrequency")) { guest::store<uint32_t>(ARG(1), 60); SET(DD_OK); return; }
		if (is("GetVerticalBlankStatus")) { guest::store<uint32_t>(ARG(1), 1); SET(DD_OK); return; }
		if (is("GetScanLine")) { guest::store<uint32_t>(ARG(1), 0); SET(DD_OK); return; }
		if (is("WaitForVerticalBlank")) { SET(DD_OK); return; }
		if (is("GetFourCCCodes")) { guest::store<uint32_t>(ARG(1), 0); SET(DD_OK); return; }
		log("ddraw: %s::%s not implemented", kindName(kind), name);
		SET(DDERR_UNSUPPORTED);
		return;
	}

	if (kind == KSurface)
	{
		if (static const char* ts = getenv("RA2_TRACESURF"); ts && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - kT0).count() >= atoi(ts))
		{ static int n = 0; if (strcmp(name, "IsLost") && n++ < 300) log("surf %08x (caps %x %ux%u) %s from %08x", o->addr, o->caps, o->w, o->h, name, guest::load<uint32_t>(c->r[ESP])); }
		if (is("Lock"))
		{
			if (const char* t = getenv("RA2_TRACELOCK"))
			{
				static int n = 0;
				if (++n == atoi(t)) { log("ring at Lock #%d of %08x:", n, self); traceDumpCurrent(256); }
			}
			// (rect, desc, flags, event)
			putDesc(ARG(2), o, true);
			if (ARG(1))
			{
				Rect r = readRect(ARG(1), o);
				guest::store<uint32_t>(ARG(2) + 36, o->bits + (uint32_t)r.t * o->pitch + (uint32_t)r.l * 2);
			}
			o->locked = true;
			SET(DD_OK);
			return;
		}
		if (is("Unlock"))
		{
			o->locked = false;
			if (isScreen(o)) present(o);
			else if (static const char* d = getenv("RA2_DUMPSURF"); d)
			{
				// debugging: every 25th unlock of an off-screen surface is written as a picture
				static std::map<uint32_t, int> n;
				int k = n[o->addr]++;
				if (k % 25 == 0)
				{
					std::string f = std::string(d) + "/surf_" + std::to_string(o->addr) + "_" + std::to_string(k) + ".ppm";
					if (FILE* fp = fopen(f.c_str(), "wb"))
					{
						fprintf(fp, "P6\n%u %u\n255\n", o->w, o->h);
						for (uint32_t y = 0; y < o->h; y++)
							for (uint32_t x = 0; x < o->w; x++)
							{
								uint16_t p = guest::load<uint16_t>(o->bits + y * o->pitch + 2 * x);
								uint8_t rgb[3] = {(uint8_t)((p >> 8) & 0xf8), (uint8_t)((p >> 3) & 0xfc), (uint8_t)(p << 3)};
								fwrite(rgb, 1, 3, fp);
							}
						fclose(fp);
					}
				}
			}
			SET(DD_OK);
			return;
		}
		if (is("GetSurfaceDesc")) { putDesc(ARG(1), o, false); SET(DD_OK); return; }
		if (is("GetPixelFormat")) { putPixelFormat(ARG(1)); SET(DD_OK); return; }
		if (is("GetCaps")) { guest::store<uint32_t>(ARG(1), o->caps); SET(DD_OK); return; }
		if (is("IsLost") || is("Restore") || is("PageLock") || is("PageUnlock") || is("SetClipper") || is("SetPalette") || is("Initialize")
			|| is("GetBltStatus") || is("GetFlipStatus") || is("AddAttachedSurface") || is("DeleteAttachedSurface")) { SET(DD_OK); return; }
		if (is("GetClipper")) { guest::store<uint32_t>(ARG(1), 0); SET(DDERR_NOCLIPPERATTACHED); return; }
		if (is("GetPalette")) { guest::store<uint32_t>(ARG(1), 0); SET(DDERR_NOPALETTEATTACHED); return; }
		if (is("SetColorKey"))
		{
			// (flags, DDCOLORKEY*): DDCKEY_SRCBLT = 8
			if (ARG(1) & 8) { o->hasKey = ARG(2) != 0; if (ARG(2)) o->key = (uint16_t)guest::load<uint32_t>(ARG(2)); }
			SET(DD_OK);
			return;
		}
		if (is("GetColorKey"))
		{
			if (!o->hasKey) { SET(DDERR_NOTFOUND); return; }
			guest::store<uint32_t>(ARG(2), o->key); guest::store<uint32_t>(ARG(2) + 4, o->key);
			SET(DD_OK);
			return;
		}
		if (is("GetAttachedSurface"))
		{
			if (!o->back) { guest::store<uint32_t>(ARG(2), 0); SET(DDERR_NOTFOUND); return; }
			o->back->ref++;
			guest::store<uint32_t>(ARG(2), o->back->addr);
			SET(DD_OK);
			return;
		}
		if (is("Flip"))
		{
			if (o->back) { std::swap(o->bits, o->back->bits); present(o); }
			SET(DD_OK);
			return;
		}
		if (is("Blt"))
		{
			// (destRect, srcSurface, srcRect, flags, DDBLTFX*)
			uint32_t flags = ARG(4);
			if (static const char* tb = getenv("RA2_TRACEBLT"); tb && std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - kT0).count() >= atoi(tb))
			{ static int n = 0; if (n++ < 60) { Obj* s = find(ARG(2)); log("Blt %08x (caps %x %ux%u) <- %08x (%ux%u) flags %x", o->addr, o->caps, o->w, o->h, ARG(2), s ? s->w : 0, s ? s->h : 0, flags); } }
			Rect dr = readRect(ARG(1), o);
			if (flags & 0x400)   // DDBLT_COLORFILL: DDBLTFX.dwFillColor at +80
				fill(o, dr, (uint16_t)guest::load<uint32_t>(ARG(5) + 80));
			else if (Obj* s = find(ARG(2)))
			{
				bool keyed = (flags & 0x8000) && s->hasKey;   // DDBLT_KEYSRC
				uint16_t key = s->key;
				if ((flags & 0x10000) && ARG(5)) { keyed = true; key = (uint16_t)guest::load<uint32_t>(ARG(5) + 92); }   // DDBLT_KEYSRCOVERRIDE
				blit(o, dr, s, readRect(ARG(3), s), keyed, key);
			}
			if (isScreen(o)) present(o);
			SET(DD_OK);
			return;
		}
		if (is("BltFast"))
		{
			// (x, y, srcSurface, srcRect, trans): DDBLTFAST_SRCCOLORKEY = 1
			Obj* s = find(ARG(3));
			if (s)
			{
				Rect sr = readRect(ARG(4), s);
				int x = (int)ARG(1), y = (int)ARG(2);
				blit(o, {x, y, x + sr.r - sr.l, y + sr.b - sr.t}, s, sr, (ARG(5) & 1) && s->hasKey, s->key);
			}
			if (isScreen(o)) present(o);
			SET(DD_OK);
			return;
		}
		if (is("GetDC")) { guest::store<uint32_t>(ARG(1), 0x60002); SET(DD_OK); return; }
		if (is("ReleaseDC")) { SET(DD_OK); return; }
		if (is("GetDDInterface")) { SET(DDERR_UNSUPPORTED); return; }
		log("ddraw: IDirectDrawSurface::%s not implemented", name);
		SET(DDERR_UNSUPPORTED);
		return;
	}

	if (kind == KClipper)
	{
		if (is("SetHWnd") || is("Initialize") || is("SetClipList")) { SET(DD_OK); return; }
		if (is("GetHWnd")) { guest::store<uint32_t>(ARG(1), 0x30001); SET(DD_OK); return; }
		if (is("IsClipListChanged")) { guest::store<uint32_t>(ARG(1), 0); SET(DD_OK); return; }
		SET(DDERR_UNSUPPORTED);
		return;
	}
	// palette (8-bit modes are not used by the game)
	SET(DD_OK);
}
}

IMP_ID(DD, "DirectDrawCreate", DirectDrawCreate, 12)
{
	log("ddraw: DirectDrawCreate(guid %08x) from %08x", ARG(0), guest::load<uint32_t>(c->r[ESP]));
	if (!ARG(1)) { SET(DDERR_INVALIDPARAMS); return; }
	Obj* d = make(KDraw);
	guest::store<uint32_t>(ARG(1), d->addr);
	SET(DD_OK);
}
IMP_ID(DD, "DirectDrawEnumerateA", DirectDrawEnumerateA, 8)
{
	// one device: the primary display driver (NULL GUID)
	uint32_t desc = newStr("Primary Display Driver"), drv = newStr("display");
	callGuestRet(c, ARG(0), {0u, desc, drv, ARG(1)}, 16);
	SET(DD_OK);
}

void ddraw::mode(int& w, int& h) { w = (int)modeW; h = (int)modeH; if (!modeSet) { w = 800; h = 600; } }

const uint16_t* ddraw::pixelsOf(uint32_t gs, int& w, int& h, int& pitch)
{
	// the game's surface class keeps its IDirectDrawSurface pointer among its first fields
	for (uint32_t i = 1; i < 14; i++)
		if (Obj* o = find(guest::load<uint32_t>(gs + 4 * i)); o && o->kind == KSurface && o->bits)
		{
			w = (int)o->w; h = (int)o->h; pitch = (int)o->pitch;
			return (const uint16_t*)guest::host(o->bits);
		}
	// or a surface in ordinary memory: {vtable, width, height, lock level, bytes per pixel, buffer, buffer size}
	uint32_t gw = guest::load<uint32_t>(gs + 4), gh = guest::load<uint32_t>(gs + 8), bits = guest::load<uint32_t>(gs + 20);
	if (gw && gw <= 4096 && gh && gh <= 4096 && guest::load<uint32_t>(gs + 16) == 2 && bits && guest::load<uint32_t>(gs + 24) >= gw * gh * 2)
	{
		w = (int)gw; h = (int)gh; pitch = (int)gw * 2;
		return (const uint16_t*)guest::host(bits);
	}
	return nullptr;
}
