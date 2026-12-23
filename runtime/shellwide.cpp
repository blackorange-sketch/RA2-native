// Wide menus: see shellwide.h.
#include "shellwide.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <list>
#include <mutex>

#include "game_build.h"
#include "rt.h"

namespace shellwide
{
namespace
{
constexpr int W = 800, H = 600, kPage = 632, kPageH = 568, kPanel = W - kPage;
constexpr int kEdge = 8;        // the page's metal frame at both sides keeps its width
constexpr int kBarCap = 24;     // so do the ends of the status bar

std::atomic<int> wantW{0};
std::atomic<int> shownW{0};     // width of the picture shown now (0: the game's own)

struct Page
{
	int w, h;                     // the size of the game's picture
	std::vector<uint16_t> px;     // 800x600: the page's art
	std::vector<uint16_t> base;   // the same picture where the controls' 800x600 are (px, unless the art is off it)
	std::vector<uint16_t> wide;   // its page part spread to the left area (made when first needed)
};
constexpr int kBattleBar = 32;  // the bar under a battle
struct BattlePage { int w = 0, h = 0; std::vector<uint16_t> base, wide; } battlePage;
std::mutex mu;
std::list<Page> pages;          // the latest first
std::vector<uint16_t> out, clean, view, movie, movieWide;
std::atomic<int> orgX{0}, orgY{0};   // where the menu is in the game's picture
std::vector<int> mapX, mapArt;  // column of the left area -> source column * 256: for the film, for the pages' art
int mapFor = 0;

void makeMap(int left)
{
	if (mapFor == left) return;
	mapFor = left;
	mapX.resize(left);
	const float pm = kPage - 2 * kEdge, lm = (float)left - 2 * kEdge, ratio = lm / pm;
	// source = a*t + (1-a)*t^3 for t in -1..1: the middle is widened a little (mid), the sides take the rest
	const float mid = 1.f + (ratio - 1.f) * 0.38f, a = std::min(1.4f, ratio / mid);
	for (int x = 0; x < left; x++)
	{
		float s;
		if (x < kEdge) s = (float)x;
		else if (x >= left - kEdge) s = (float)(kPage - (left - x));
		else
		{
			float t = (x - kEdge + 0.5f) / lm * 2.f - 1.f;
			s = kEdge + (a * t + (1.f - a) * t * t * t + 1.f) * 0.5f * pm - 0.5f;
		}
		mapX[x] = (int)(std::max(0.f, std::min((float)kPage - 1.001f, s)) * 256.f);
	}
	mapArt = mapX;
	if (gb::kArtHasIcons)
	{
		// the art's emblems lie under the same emblems drawn as controls: the middle stays as it is, the sides take
		// all of the width
		const float c = 155.f, half = pm / 2, k = (lm / 2 - half) / ((half - c) * (half - c));
		for (int x = kEdge; x < left - kEdge; x++)
		{
			float d = x - (left - kPage) / 2 - kPage / 2, m = fabsf(d);
			float v = m <= c ? m : c + (sqrtf(1.f + 4.f * k * (m - c)) - 1.f) / (2.f * k);   // m = v + k (v - c)^2
			mapArt[x] = (int)(std::max(0.f, std::min((float)kPage - 1.001f, kPage / 2 + (d < 0 ? -v : v))) * 256.f);
		}
	}
	for (auto& p : pages) p.wide.clear();
	movieWide.clear();
}
// one row of the page spread over the left area (blending neighbours; f: 0..32)
void spreadRow(const uint16_t* s, uint16_t* d, int left, const std::vector<int>& map)
{
	for (int x = 0; x < left; x++)
	{
		int c = map[x] >> 8, f = (map[x] & 255) >> 3;
		uint32_t p = s[c], q = s[c + 1];
		if (p == q || !f) { d[x] = (uint16_t)p; continue; }
		p = (p | p << 16) & 0x07e0f81fu; q = (q | q << 16) & 0x07e0f81fu;
		p = (p + (((q - p) * (uint32_t)f) >> 5)) & 0x07e0f81fu;
		d[x] = (uint16_t)(p | p >> 16);
	}
}
// Red Alert 2's larger pictures: the panel has more slots there and the buttons sit in those (the last ones below our
// 600 lines): each goes to its slot of the ordinary panel (nine, 42 lines apart), from the bottom up, one in a slot
struct Slot { Rect from; int y; };
std::vector<Slot> slots(int ox, int oy, std::vector<Rect>* others = nullptr)
{
	std::vector<Rect> b, o;
	rt::shellControls(b, o);
	std::vector<Slot> v;
	std::sort(b.begin(), b.end(), [](const Rect& a, const Rect& c) { return a.y > c.y; });
	int next = 8;
	for (auto& r : b)
	{
		if (r.x < ox + kPage || r.h > 60 || r.w < 60) { o.push_back(r); continue; }
		int k = (int)lroundf((r.y + r.h / 2 - oy - 220) / 42.f);
		k = std::max(0, std::min(next, k)); next = k - 1;
		v.push_back({r, 220 + 42 * k - r.h / 2});
	}
	if (others) *others = o;
	return v;
}
// the menu's 800x600 of a picture, its corner at (x0, y0)
void crop(const uint16_t* px, int w, int h, int pitch, int x0, int y0, std::vector<uint16_t>& v)
{
	v.assign(W * H, 0);
	int l = std::max(0, -x0), r = std::min(W, w - x0);
	for (int y = std::max(0, -y0); y < H && y0 + y < h; y++)
		if (r > l) memcpy(&v[y * W + l], (const uint16_t*)((const uint8_t*)px + (size_t)(y0 + y) * pitch) + x0 + l, (size_t)(r - l) * 2);
}
// is this the menu around the page (the panel above its buttons, the status bar)? 0..100, black does not count
int frameLike(const uint16_t* a, const uint16_t* b)
{
	int n = 0, eq = 0;
	for (int y = 0; y < H; y += 5)
		for (int x = y < kPageH ? kPage : 0; x < (y < kPageH ? W : kPage) && (y < 190 || y >= kPageH); x += 3)
			if (uint16_t v = b[y * W + x]) { n++; eq += a[y * W + x] == v; }
	return n ? eq * 100 / n : 0;
}
// how much of the area is the same in both pictures, 0..100 (every 7th column of every 9th row; black in b does not count)
int same(const uint16_t* a, const uint16_t* b, int x0, int y0, int x1, int y1)
{
	int n = 0, eq = 0;
	for (int y = y0; y < y1; y += y1 - y0 > 40 ? 9 : 3)
		for (int x = x0; x < x1; x += 7) if (uint16_t v = b[y * W + x]) { n++; eq += a[y * W + x] == v; }
	return n ? eq * 100 / n : 0;
}
}

void setWidth(int w) { wantW = w; }

void pageDrawn(const uint16_t* px, int w, int h, int pitch, int ax, int ay, bool more)
{
	if (w < W || h < H || wantW <= W) return;
	std::lock_guard<std::mutex> l(mu);
	if (more && !pages.empty() && pages.front().w == w && pages.front().h == h) pages.pop_front();
	Page p;
	p.w = w; p.h = h;
	crop(px, w, h, pitch, ax, ay, p.px);
	crop(px, w, h, pitch, (w - W) / 2, (h - H) / 2, p.base);
	// no status bar (Red Alert 2 leaves it out of the larger pictures): one made of the page's metal frame
	bool bar = false;   // (what is there are remains of a battle)
	if (ay == (h - H) / 2) for (int y = kPageH; y < H; y++) for (int x = 0; x < kPage; x += 3) bar |= p.px[y * W + x] != 0;
	if (!bar)
		for (int y = 0; y < H - kPageH; y++)
		{
			const int n = H - kPageH, s = y < 8 ? y : y >= n - 8 ? kPageH - n + y : kPageH / 2;
			for (int x = 0; x < kPage; x++) p.px[(kPageH + y) * W + x] = s == kPageH / 2 && x >= 8 && x < kPage - 8 ? 0 : p.px[s * W + x];
		}
	for (auto it = pages.begin(); it != pages.end(); ++it)
		if (it->w == w && it->h == h && !memcmp(it->px.data(), p.px.data(), W * H * 2)) { it->base = std::move(p.base); pages.splice(pages.begin(), pages, it); return; }
	pages.push_front(std::move(p));
	if (pages.size() > 8) pages.pop_back();
}

void battlePageDrawn(const uint16_t* px, int w, int h, int pitch)
{
	if (wantW <= W || w <= W || h < H) return;
	std::lock_guard<std::mutex> l(mu);
	BattlePage& p = battlePage;
	std::vector<uint16_t> now((size_t)w * h);
	for (int y = 0; y < h; y++) memcpy(&now[(size_t)y * w], (const uint8_t*)px + (size_t)y * pitch, (size_t)w * 2);
	if (p.w == w && p.h == h && p.base == now) return;
	p.w = w; p.h = h; p.base = std::move(now);
	const int left = w - kPanel, barY = h - kBattleBar;
	// how far the art goes
	int aw = 0, ah = 0;
	for (int y = 0; y < barY; y++)
		for (int x = left - 1; x >= 0; x--) if (p.base[(size_t)y * w + x]) { aw = std::max(aw, x + 1); ah = y + 1; break; }
	p.wide.clear();
	if (aw < 400 || ah < 300 || (aw >= left - 4 && ah >= barY - 4)) return;   // nothing there, or nothing missing
	p.wide = p.base;
	const float am = (float)aw - 2 * kEdge, lm = (float)left - 2 * kEdge, ratio = lm / am, mid = 1.f + (ratio - 1.f) * 0.5f, a = std::min(1.4f, ratio / mid);
	std::vector<int> map(left);
	for (int x = 0; x < left; x++)
	{
		float t = (x - kEdge + 0.5f) / lm * 2.f - 1.f;
		float s = x < kEdge ? (float)x : x >= left - kEdge ? (float)(aw - (left - x)) : kEdge + (a * t + (1.f - a) * t * t * t + 1.f) * 0.5f * am - 0.5f;
		map[x] = (int)(std::max(0.f, std::min((float)aw - 1.001f, s)) * 256.f);
	}
	for (int y = 0; y < barY; y++)
	{
		// (lower than the battle: its upper and lower frame as they are, the rest a little longer)
		int sy = ah >= barY - 4 || y < kEdge ? y : y >= barY - kEdge ? ah - (barY - y) : kEdge + (y - kEdge) * (ah - 2 * kEdge) / (barY - 2 * kEdge);
		spreadRow(&p.base[(size_t)std::min(sy, ah - 1) * w], &p.wide[(size_t)y * w], left, map);
	}
	for (int y = barY; y < h; y++)   // the bar under it: its even middle goes on up to the end piece
	{
		uint16_t* d = &p.wide[(size_t)y * w];
		int gap = left;
		for (int yy = barY; yy < h; yy++) { int x = aw; while (x < left && !p.base[(size_t)yy * w + x]) x++; gap = std::min(gap, x); }
		for (int x = aw; x < gap; x++) d[x] = d[x - 200];
	}
}

namespace
{
const uint16_t* composeBattle(const uint16_t* px, int w, int h, int pitch, int& outW, int& outH, int& outPitch)
{
	const BattlePage& p = battlePage;
	if (p.w != w || p.h != h || p.wide.empty() || !rt::shellActive()) return nullptr;
	const int left = w - kPanel;
	int n = 0, eq = 0;
	for (int y = 0; y < h; y += 9)
		for (int x = 0; x < left; x += 7)
			if (uint16_t v = p.base[(size_t)y * w + x]) { n++; eq += *((const uint16_t*)((const uint8_t*)px + (size_t)y * pitch) + x) == v; }
	if (!n || eq * 100 / n < 30) return nullptr;
	out.resize((size_t)w * h);
	for (int y = 0; y < h; y++)
	{
		const uint16_t *s = (const uint16_t*)((const uint8_t*)px + (size_t)y * pitch), *b = &p.base[(size_t)y * w], *a = &p.wide[(size_t)y * w];
		uint16_t* d = &out[(size_t)y * w];
		for (int x = 0; x < left; x++) d[x] = s[x] == b[x] ? a[x] : s[x];
		memcpy(d + left, s + left, kPanel * 2);
	}
	outW = w; outH = h; outPitch = w * 2;
	return out.data();
}
}

const uint16_t* compose(const uint16_t* px, int w, int h, int pitch, int& outW, int& outH, int& outPitch)
{
	const int ow = wantW;
	if (ow <= W || w < W || h < H || (!shownW && !rt::shellActive()))   // (between two pages there is no window for a moment)
	{
		shownW = 0;
		return nullptr;
	}
	std::vector<Rect> pop = rt::shellPopups();
	std::lock_guard<std::mutex> l(mu);
	const int ox = (w - W) / 2, oy = (h - H) / 2;
	crop(px, w, h, pitch, ox, oy, view);
	for (auto& r : pop) { r.x -= ox; r.y -= oy; }

	// a menu at all? (movies also play with the menu's window still there)
	const Page* frame = nullptr; int like = 39;
	for (auto& p : pages)
		if (p.w == w && p.h == h) { int m = std::max(frameLike(view.data(), p.base.data()), same(view.data(), p.base.data(), 0, 0, kPage, kPageH)); if (m > like) { like = m; frame = &p; } }
	if (!frame) { shownW = 0; clean.clear(); return composeBattle(px, w, h, pitch, outW, outH, outPitch); }
	const uint16_t* game = px; const int gamePitch = pitch;
	px = view.data(); pitch = W * 2;

	// the picture without the message boxes: what they cover comes from the last picture before they opened
	bool first = clean.empty();
	if (first) clean.resize(W * H);
	for (int y = 0; y < H; y++)
	{
		const uint16_t* s = (const uint16_t*)((const uint8_t*)px + (size_t)y * pitch);
		int x = 0;
		if (!first)
			while (x < W)
			{
				// up to the next box in this row
				int bx = W, be = W;
				for (auto& r : pop)
					if (y >= r.y && y < r.y + r.h && r.x + r.w > x && std::max(r.x, x) < bx) { bx = std::max(r.x, x); be = std::min(W, r.x + r.w); }
				memcpy(&clean[y * W + x], s + x, (size_t)(bx - x) * 2);
				x = be;
			}
		else memcpy(&clean[y * W], s, W * 2);
	}

	const int left = ow - kPanel, off = (left - kPage) / 2;
	makeMap(left);
	out.resize((size_t)ow * H);

	// Red Alert 2's larger pictures keep parts of the battle where the page's art does not reach: there only controls count
	std::vector<Rect> ctl;
	if (ox || oy) { rt::shellControls(ctl, ctl); for (auto& c : ctl) { c.x -= ox; c.y -= oy; } }
	const int artEnd = ox || oy ? kPageH - oy : H;
	auto isControl = [&](int x, int y) {
		for (auto& c : ctl) if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) return true;
		return false;
	};
	// the page: on a known background its controls are what differs from it; a page that matches none (the main
	// menu's film) is spread as a whole
	Page* bg = nullptr; int best = 30;
	for (auto& p : pages) if (p.w == w && p.h == h) { int m = same(clean.data(), p.base.data(), 0, 0, kPage, kPageH); if (m > best) { best = m; bg = &p; } }
	if (bg)
	{
		if (bg->wide.empty())
		{
			bg->wide.resize((size_t)left * kPageH);
			for (int y = 0; y < kPageH; y++) spreadRow(&bg->px[y * W], &bg->wide[(size_t)y * left], left, mapArt);
		}
		for (int y = 0; y < kPageH; y++)
		{
			uint16_t* d = &out[(size_t)y * ow];
			memcpy(d, &bg->wide[(size_t)y * left], (size_t)left * 2);
			const uint16_t *s = &clean[y * W], *b = &bg->base[y * W];
			if (!memcmp(s, b, kPage * 2)) continue;
			for (int x = 0; x < kPage; x++) if (s[x] != b[x] && (y < artEnd || isControl(x, y))) d[off + x] = s[x];
		}
	}
	else
	{
		bool all = movieWide.empty();
		if (all) { movie.resize(kPage * kPageH); movieWide.resize((size_t)left * kPageH); }
		for (int y = 0; y < kPageH; y++)
		{
			uint16_t* m = &movie[y * kPage];
			if (all || memcmp(m, &clean[y * W], kPage * 2)) { memcpy(m, &clean[y * W], kPage * 2); spreadRow(m, &movieWide[(size_t)y * left], left, mapX); }
			memcpy(&out[(size_t)y * ow], &movieWide[(size_t)y * left], (size_t)left * 2);
		}
	}
	// the status bar: its ends and its text as they are, the empty middle of the frame repeated between them
	for (int y = kPageH; y < H; y++)
	{
		const uint16_t *s = &clean[y * W], *b = &frame->px[y * W], *b0 = &frame->base[y * W];
		uint16_t* d = &out[(size_t)y * ow];
		memcpy(d, b, kBarCap * 2);
		for (int x = kBarCap; x < left - kBarCap; x++) d[x] = b[kBarCap + (int)((int64_t)(x - kBarCap) * (kPage - 2 * kBarCap) / (left - 2 * kBarCap))];
		memcpy(d + left - kBarCap, b + kPage - kBarCap, kBarCap * 2);
		if (y >= kPageH + 2) for (int x = 0; x < kPage; x++) if (s[x] != b0[x] && (y < artEnd || isControl(x, y))) d[x] = s[x];   // (the film covers two lines of it)
	}
	// the button panel
	for (int y = 0; y < H; y++)
	{
		const uint16_t *s = &clean[y * W + kPage], *b = &frame->px[y * W + kPage], *b0 = &frame->base[y * W + kPage];
		uint16_t* d = &out[(size_t)y * ow + left];
		for (int x = 0; x < kPanel; x++) d[x] = s[x] != b0[x] ? s[x] : b[x];
	}
	if (ox || oy)
	{
		constexpr int kSlots = 190;   // under the panel's screen: only controls (the buttons slide in the game's own slots)
		std::vector<Rect> others;
		std::vector<Slot> sl = slots(ox, oy, &others);
		for (int y = kSlots; y < H; y++) memcpy(&out[(size_t)y * ow + left], &frame->px[y * W + kPage], kPanel * 2);
		for (auto& r : others)
			for (int y = std::max(kSlots, r.y - oy); y < std::min(H, r.y - oy + r.h); y++)
				for (int x = std::max(kPage, r.x - ox); x < std::min(W, r.x - ox + r.w); x++)
					if (uint16_t v = clean[y * W + x]; v != frame->base[y * W + x]) out[(size_t)y * ow + left + x - kPage] = v;
		for (auto& s : sl)
			for (int y = 0; y < s.from.h; y++)
				if (s.y + y >= 0 && s.y + y < H && s.from.y + y < h)
				{
					int x0 = s.from.x - ox - kPage, n = std::min(s.from.w, kPanel - x0);
					if (n > 0) memcpy(&out[(size_t)(s.y + y) * ow + left + x0], (const uint16_t*)((const uint8_t*)game + (size_t)(s.from.y + y) * gamePitch) + s.from.x, (size_t)n * 2);
				}
	}
	// the message boxes, centred like the page
	for (auto& r : pop)
		for (int y = std::max(0, r.y); y < std::min(H, r.y + r.h); y++)
		{
			int x0 = std::max(0, r.x), x1 = std::min(W, r.x + r.w);
			if (x1 > x0) memcpy(&out[(size_t)y * ow + off + x0], (const uint16_t*)((const uint8_t*)px + (size_t)y * pitch) + x0, (size_t)(x1 - x0) * 2);
		}
	shownW = ow; orgX = ox; orgY = oy;
	outW = ow; outH = H; outPitch = ow * 2;
	return out.data();
}

void toGame(int& x, int& y)
{
	const int ow = shownW;
	if (!ow) return;
	const int left = ow - kPanel, off = (left - kPage) / 2;
	const int ox = orgX, oy = orgY;
	for (auto& r : rt::shellPopups())
		if (r.x -= ox, r.y -= oy; x - off >= r.x && x - off < r.x + r.w && y >= r.y && y < r.y + r.h) { x += ox - off; y += oy; return; }
	if (x >= left)                                                     // the panel
	{
		x -= left - kPage;
		if (ox || oy)
			for (auto& s : slots(ox, oy))
				if (y >= s.y - 2 && y < s.y + s.from.h + 2) { x += ox; y = s.from.y + std::max(0, std::min(s.from.h - 1, y - s.y)); return; }
	}
	else if (y >= kPageH) x = std::min(x, kPage - 1);                  // the bar
	else x = std::max(0, std::min(kPage - 1, x - off));                // the page
	x += ox; y += oy;
}
}
