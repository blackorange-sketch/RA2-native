#include "cursor.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <strings.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <unistd.h>

#include "rt.h"

namespace
{
struct Frame
{
	int w = 0, h = 0, hx = 0, hy = 0;
	std::vector<cursor::Run> runs;
};
struct Cur
{
	std::string name;
	bool ok = false;
	std::vector<Frame> frames;
	std::vector<int> seq, ms;   // animation steps: frame index and how long it shows
	int totalMs = 0;
};

std::mutex mu;
std::vector<Cur> curs;           // handle = kBase + index
std::vector<std::string> bigs;   // archives in the order the game opened them (later ones override earlier ones)
uint32_t curHandle = 0;
bool everSet = false;
constexpr uint32_t kBase = 0x50000;

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

std::string lower(std::string s)
{
	for (auto& c : s) c = (char)tolower((unsigned char)(c == '/' ? '\\' : c));
	return s;
}

// RefPack (EA's LZ77 variant) used for compressed entries of .big archives
bool refpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out)
{
	if (in.size() < 5 || in[1] != 0xfb) return false;
	size_t p = 2, n = (in[0] & 0x80) ? 4 : 3;
	if (in[0] & 1) p += n;
	size_t total = 0;
	for (size_t k = 0; k < n && p < in.size(); k++) total = total << 8 | in[p++];
	if (total > (16u << 20)) return false;
	out.clear();
	out.reserve(total);
	auto lit = [&](size_t cnt) { while (cnt-- && p < in.size()) out.push_back(in[p++]); };
	auto copy = [&](size_t off, size_t cnt) {
		if (off > out.size()) return false;
		size_t s = out.size() - off;
		while (cnt--) out.push_back(out[s++]);
		return true;
	};
	while (p < in.size())
	{
		uint8_t b0 = in[p++];
		if (b0 < 0x80)
		{
			if (p >= in.size()) return false;
			uint8_t b1 = in[p++];
			lit(b0 & 3);
			if (!copy(((b0 & 0x60) << 3) + b1 + 1, ((b0 >> 2) & 7) + 3)) return false;
		}
		else if (b0 < 0xc0)
		{
			if (p + 1 >= in.size()) return false;
			uint8_t b1 = in[p++], b2 = in[p++];
			lit(b1 >> 6);
			if (!copy(((b1 & 0x3f) << 8) + b2 + 1, (b0 & 0x3f) + 4)) return false;
		}
		else if (b0 < 0xe0)
		{
			if (p + 2 >= in.size()) return false;
			uint8_t b1 = in[p++], b2 = in[p++], b3 = in[p++];
			lit(b0 & 3);
			if (!copy(((b0 & 0x10) << 12) + (b1 << 8) + b2 + 1, ((b0 & 0x0c) << 6) + b3 + 5)) return false;
		}
		else if (b0 < 0xfc) lit(((b0 & 0x1f) << 2) + 4);
		else { lit(b0 & 3); break; }
	}
	return true;
}

bool readHost(const std::string& hp, std::vector<uint8_t>& out)
{
	int fd = open(hp.c_str(), O_RDONLY);
	if (fd < 0) return false;
	off_t sz = lseek(fd, 0, SEEK_END);
	bool ok = sz > 0 && sz < (8 << 20);
	if (ok) { out.resize((size_t)sz); ok = pread(fd, out.data(), out.size(), 0) == (ssize_t)out.size(); }
	close(fd);
	return ok;
}

// entries of the game's .big archives: one pass over their tables when the first cursor is looked up (later archives override
// earlier ones); rebuilt when more archives were opened since
struct BigEntry { int file; uint32_t off, size; };
std::map<std::string, BigEntry> bigIndex;
size_t bigIndexed = 0;
void indexBigs()
{
	for (; bigIndexed < bigs.size(); bigIndexed++)
	{
		int fd = open(bigs[bigIndexed].c_str(), O_RDONLY);
		if (fd < 0) continue;
		uint8_t h[16];
		if (pread(fd, h, 16, 0) == 16 && memcmp(h, "BIG", 3) == 0)
		{
			uint32_t count = be32(h + 8), first = be32(h + 12);
			std::vector<uint8_t> toc(first > 16 && first < (64u << 20) ? first - 16 : 0);
			if (!toc.empty() && pread(fd, toc.data(), toc.size(), 16) == (ssize_t)toc.size())
			{
				size_t pos = 0;
				for (uint32_t i = 0; i < count && pos + 9 <= toc.size(); i++)
				{
					uint32_t off = be32(&toc[pos]), sz = be32(&toc[pos + 4]);
					const char* n = (const char*)&toc[pos + 8];
					size_t len = strnlen(n, toc.size() - pos - 8);
					pos += 8 + len + 1;
					if (len > 4 && (strncasecmp(n + len - 4, ".ani", 4) == 0 || strncasecmp(n + len - 4, ".cur", 4) == 0))
						bigIndex[lower(std::string(n, len))] = BigEntry{(int)bigIndexed, off, sz};
				}
			}
		}
		close(fd);
	}
}
bool readBig(const std::string& entry, std::vector<uint8_t>& out, std::string& from)
{
	indexBigs();
	auto it = bigIndex.find(entry);
	if (it == bigIndex.end() || it->second.size == 0 || it->second.size > (8u << 20)) return false;
	const std::string& path = bigs[it->second.file];
	int fd = open(path.c_str(), O_RDONLY);
	if (fd < 0) return false;
	std::vector<uint8_t> raw(it->second.size);
	bool ok = pread(fd, raw.data(), raw.size(), it->second.off) == (ssize_t)raw.size();
	close(fd);
	if (!ok) return false;
	if (raw.size() > 5 && raw[1] == 0xfb && (raw[0] & 0x3e) == 0x10) { if (!refpack(raw, out)) return false; }
	else out.swap(raw);
	from = path.substr(path.rfind('/') + 1);
	return true;
}

// equal-colour rectangles: runs along each row, then runs that repeat on the next row grow downwards
void toRuns(const std::vector<uint32_t>& px, int w, int h, std::vector<cursor::Run>& out)
{
	out.clear();
	std::vector<size_t> open, next;   // runs of the previous row (indices into out)
	for (int y = 0; y < h; y++)
	{
		next.clear();
		for (int x = 0; x < w;)
		{
			uint32_t c = px[(size_t)y * w + x];
			int x0 = x;
			while (x < w && px[(size_t)y * w + x] == c) x++;
			if ((c >> 24) < 8) continue;   // (nearly) transparent
			cursor::Run r{(int16_t)x0, (int16_t)y, (int16_t)(x - x0), 1, (uint8_t)(c & 0xff), (uint8_t)(c >> 8), (uint8_t)(c >> 16), (uint8_t)(c >> 24)};
			bool grown = false;
			for (size_t i : open)
			{
				cursor::Run& o = out[i];
				if (o.x == r.x && o.w == r.w && o.r == r.r && o.g == r.g && o.b == r.b && o.a == r.a && o.y + o.h == y) { o.h++; next.push_back(i); grown = true; break; }
			}
			if (!grown) { next.push_back(out.size()); out.push_back(r); }
		}
		open.swap(next);
	}
}

// one image of an .ico / .cur file (the largest one); BMP-style images with 1-32 bits per pixel
bool decodeCur(const uint8_t* d, size_t n, Frame& f)
{
	if (n < 6 || le16(d) != 0) return false;
	int type = le16(d + 2), count = le16(d + 4);
	if ((type != 1 && type != 2) || count < 1 || n < 6 + 16u * count) return false;
	int best = -1, bestW = 0;
	for (int i = 0; i < count; i++) { int w = d[6 + 16 * i] ? d[6 + 16 * i] : 256; if (w > bestW) { bestW = w; best = i; } }
	const uint8_t* e = d + 6 + 16 * best;
	uint32_t size = le32(e + 8), off = le32(e + 12);
	if (off >= n || size > n - off || size < 40) return false;
	const uint8_t* b = d + off;
	if (memcmp(b, "\x89PNG", 4) == 0) return false;   // (no PNG cursors in this game)
	uint32_t hs = le32(b);
	int w = (int)le32(b + 4), h2 = (int)le32(b + 8), bpp = le16(b + 14);
	if (hs < 40 || w <= 0 || w > 256 || h2 <= 0 || h2 > 512 || le32(b + 16) != 0) return false;
	int h = h2 / 2;
	if (h <= 0) return false;
	uint32_t clr = le32(b + 32);
	int pal = bpp <= 8 ? (clr ? (int)clr : 1 << bpp) : 0;
	size_t xs = ((size_t)w * bpp + 31) / 32 * 4, as = ((size_t)w + 31) / 32 * 4;
	const uint8_t* palp = b + hs, *xor_ = palp + 4 * pal, *and_ = xor_ + xs * h;
	if ((size_t)(and_ + as * h - b) > size) { if ((size_t)(and_ - b) > size) return false; and_ = nullptr; }
	f.w = w; f.h = h;
	f.hx = type == 2 ? le16(e + 4) : 0; f.hy = type == 2 ? le16(e + 6) : 0;
	std::vector<uint32_t> px((size_t)w * h);
	bool anyAlpha = false;
	if (bpp == 32) for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) if (xor_[xs * y + x * 4 + 3]) anyAlpha = true;
	for (int y = 0; y < h; y++)
	{
		const uint8_t* row = xor_ + xs * (h - 1 - y);   // bottom-up
		for (int x = 0; x < w; x++)
		{
			uint8_t r = 0, g = 0, bl = 0, a = 255;
			if (bpp == 32) { bl = row[x * 4]; g = row[x * 4 + 1]; r = row[x * 4 + 2]; a = row[x * 4 + 3]; }
			else if (bpp == 24) { bl = row[x * 3]; g = row[x * 3 + 1]; r = row[x * 3 + 2]; }
			else if (bpp == 16) { uint16_t v = le16(row + x * 2); r = (uint8_t)(((v >> 10) & 31) * 255 / 31); g = (uint8_t)(((v >> 5) & 31) * 255 / 31); bl = (uint8_t)((v & 31) * 255 / 31); }
			else
			{
				int idx = bpp == 8 ? row[x] : bpp == 4 ? (row[x / 2] >> (x & 1 ? 0 : 4)) & 15 : bpp == 1 ? (row[x / 8] >> (7 - (x & 7))) & 1 : 0;
				if (idx < pal) { bl = palp[idx * 4]; g = palp[idx * 4 + 1]; r = palp[idx * 4 + 2]; }
			}
			if (!(bpp == 32 && anyAlpha) && and_)
			{
				bool mask = (and_[as * (h - 1 - y) + x / 8] >> (7 - (x & 7))) & 1;
				// mask set: transparent where the colour is black; elsewhere Windows inverts the screen: drawn black here
				if (mask) { if (r | g | bl) { r = g = bl = 0; } else a = 0; }
			}
			px[(size_t)y * w + x] = (uint32_t)r | g << 8 | bl << 16 | (uint32_t)a << 24;
		}
	}
	toRuns(px, w, h, f.runs);
	return true;
}

// .ani: RIFF "ACON" with "anih", optional "rate" / "seq ", and a LIST "fram" of "icon" chunks (each a .cur file)
bool decodeAni(const std::vector<uint8_t>& d, Cur& c)
{
	if (d.size() < 12 || memcmp(d.data(), "RIFF", 4) != 0 || memcmp(d.data() + 8, "ACON", 4) != 0) return false;
	uint32_t nSteps = 0, jif = 10;
	std::vector<uint32_t> rate, seq;
	auto walk = [&](size_t p, size_t end, auto& self) -> void {
		while (p + 8 <= end)
		{
			const uint8_t* id = d.data() + p;
			uint32_t sz = le32(id + 4);
			size_t body = p + 8;
			if (sz > end - body) break;
			if (!memcmp(id, "anih", 4) && sz >= 36) { nSteps = le32(id + 8 + 8); jif = le32(id + 8 + 28) ? le32(id + 8 + 28) : 10; }
			else if (!memcmp(id, "rate", 4)) for (uint32_t i = 0; i + 4 <= sz; i += 4) rate.push_back(le32(id + 8 + i));
			else if (!memcmp(id, "seq ", 4)) for (uint32_t i = 0; i + 4 <= sz; i += 4) seq.push_back(le32(id + 8 + i));
			else if (!memcmp(id, "LIST", 4) && sz >= 4) self(body + 4, body + sz, self);
			else if (!memcmp(id, "icon", 4)) { Frame f; if (decodeCur(id + 8, sz, f)) c.frames.push_back(std::move(f)); }
			p = body + sz + (sz & 1);
		}
	};
	walk(12, d.size(), walk);
	if (c.frames.empty()) return false;
	uint32_t steps = nSteps ? nSteps : (uint32_t)(seq.empty() ? c.frames.size() : seq.size());
	for (uint32_t i = 0; i < steps; i++)
	{
		int fi = i < seq.size() ? (int)seq[i] : (int)(i % c.frames.size());
		if (fi < 0 || fi >= (int)c.frames.size()) fi = 0;
		c.seq.push_back(fi);
		c.ms.push_back((int)std::max(1u, i < rate.size() ? rate[i] : jif) * 1000 / 60);   // jiffies: 1/60 s
	}
	return true;
}
}

namespace cursor
{
void noteBig(const std::string& hp)
{
	std::lock_guard<std::mutex> g(mu);
	if (std::find(bigs.begin(), bigs.end(), hp) == bigs.end()) bigs.push_back(hp);
}

uint32_t load(const std::string& winPath)
{
	std::lock_guard<std::mutex> g(mu);
	Cur c;
	c.name = winPath;
	std::vector<uint8_t> data;
	std::string from;
	std::string hp = rt::hostPath(winPath);
	bool relative = !(winPath.size() > 1 && winPath[1] == ':') && !(winPath.size() && (winPath[0] == '\\' || winPath[0] == '/'));
	if (readHost(hp, data)) from = "file";
	// the PC game runs from its Data folder, so data\cursors\... is Data\Data\Cursors\... of the game folder
	else if (relative && readHost(rt::hostPath("Data\\" + winPath), data)) from = "Data\\" + winPath.substr(0, winPath.find_last_of("\\/") + 1);
	else
	{
		// relative to the game folder, as the archives name their entries
		std::string e = lower(winPath);
		if (e.size() > 2 && e[1] == ':') e = e.substr(2);
		while (!e.empty() && e[0] == '\\') e.erase(0, 1);
		if (e.rfind("ra3\\", 0) == 0) e = e.substr(4);
		if (!readBig(e, data, from)) data.clear();
	}
	if (!data.empty())
	{
		if (data.size() >= 4 && !memcmp(data.data(), "RIFF", 4)) c.ok = decodeAni(data, c);
		else { Frame f; if (decodeCur(data.data(), data.size(), f)) { c.frames.push_back(std::move(f)); c.seq.push_back(0); c.ms.push_back(1000); c.ok = true; } }
	}
	for (int m : c.ms) c.totalMs += m;
	static int logged = 0;
	if (logged++ < 80)
	{
		if (c.ok) rt::log("cursor %u: %s (%s, %zu frame(s), %dx%d, hot spot %d,%d)", kBase + (unsigned)curs.size(), winPath.c_str(), from.c_str(), c.frames.size(), c.frames[0].w, c.frames[0].h, c.frames[0].hx, c.frames[0].hy);
		else rt::log("cursor %u: %s %s", kBase + (unsigned)curs.size(), winPath.c_str(), data.empty() ? "not found" : "could not be read");
	}
	curs.push_back(std::move(c));
	return kBase + (uint32_t)curs.size() - 1;
}

uint32_t set(uint32_t h)
{
	std::lock_guard<std::mutex> g(mu);
	uint32_t prev = curHandle;
	curHandle = h;
	everSet = true;
	static int logged = 0;
	if (h != prev && logged++ < 40)
	{
		size_t i = h - kBase;
		rt::log("cursor: set %s", h == 0 ? "none (hidden)" : i < curs.size() ? curs[i].name.c_str() : "(not a game cursor)");
	}
	return prev;
}

State current(std::vector<Run>& runs, int& hx, int& hy, int& w, int& h)
{
	std::lock_guard<std::mutex> g(mu);
	if (!everSet) return kNone;
	if (curHandle == 0) return kHidden;
	size_t i = curHandle - kBase;
	if (i >= curs.size() || !curs[i].ok) return kNone;
	const Cur& c = curs[i];
	int step = 0;
	if (c.totalMs > 0 && c.seq.size() > 1)
	{
		int64_t t = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() % c.totalMs;
		while (step + 1 < (int)c.ms.size() && t >= c.ms[step]) { t -= c.ms[step]; step++; }
	}
	const Frame& f = c.frames[c.seq.empty() ? 0 : c.seq[step]];
	runs = f.runs;
	hx = f.hx; hy = f.hy; w = f.w; h = f.h;
	return kPicture;
}
}
