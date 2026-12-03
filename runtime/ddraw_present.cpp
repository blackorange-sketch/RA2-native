// Presenting the DirectDraw primary surface. Android: converted to RGBA and handed to the GL layer (gfx.h).
// PC runner: RA2_DUMP=<dir> writes every RA2_DUMP_EVERY-th frame (default 60) as a PPM picture.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "ddraw.h"
#include "gfx.h"
#include "rt.h"

namespace ddraw
{
namespace
{
std::atomic<uint64_t> gFrames{0};
inline uint32_t rgba(uint16_t p)
{
	uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
	r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
	return 0xff000000u | (b << 16) | (g << 8) | r;
}
}
uint64_t frames() { return gFrames.load(); }

void present(const uint16_t* px, int w, int h, int pitch)
{
	uint64_t n = ++gFrames;
#ifdef __ANDROID__
	// The game draws as fast as it can (150+ pictures a second in battles) although the screen shows 60: pace it to the
	// display by waiting here, on the game's thread, until a 60th of a second has passed since the previous picture.
	// Its logic runs on its own timers, so only the useless extra pictures go (and the CPU load with them).
	{
		using clk = std::chrono::steady_clock;
		static clk::time_point next = clk::now();
		auto now = clk::now();
		if (now < next) { std::this_thread::sleep_until(next); now = next; }
		next = (now - next > std::chrono::milliseconds(50) ? now : next) + std::chrono::microseconds(16667);
	}
	// every picture is posted (the platform thread shows the latest one at the display's rate): skipping one could leave
	// a stale picture on the screen once the game stops drawing
	static std::vector<uint32_t> buf;
	buf.resize((size_t)w * h);
	for (int y = 0; y < h; y++)
	{
		const uint16_t* row = (const uint16_t*)((const uint8_t*)px + (size_t)y * pitch);
		for (int x = 0; x < w; x++) buf[(size_t)y * w + x] = rgba(row[x]);
	}
	gfx::postOverlay(buf.data(), w, h);
#else
	static const char* dir = getenv("RA2_DUMP");
	static const int every = getenv("RA2_DUMP_EVERY") ? atoi(getenv("RA2_DUMP_EVERY")) : 60;
	if (n == 1 || n % 300 == 0) rt::log("ddraw: frame %llu (%dx%d)", (unsigned long long)n, w, h);
	if (!dir || (n % (uint64_t)(every > 0 ? every : 60)) != 1) return;
	std::string f = std::string(dir) + "/frame" + std::to_string(n) + ".ppm";
	FILE* o = fopen(f.c_str(), "wb");
	if (!o) return;
	fprintf(o, "P6\n%d %d\n255\n", w, h);
	std::vector<uint8_t> line((size_t)w * 3);
	for (int y = 0; y < h; y++)
	{
		const uint16_t* row = (const uint16_t*)((const uint8_t*)px + (size_t)y * pitch);
		for (int x = 0; x < w; x++) { uint32_t c = rgba(row[x]); line[3 * x] = c & 255; line[3 * x + 1] = (c >> 8) & 255; line[3 * x + 2] = (c >> 16) & 255; }
		fwrite(line.data(), 1, line.size(), o);
	}
	fclose(o);
#endif
}
}
