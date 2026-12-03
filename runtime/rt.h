// Shared pieces of the runtime: logging, guest strings, import macros, guest calls, path mapping.
#pragma once
#include <vector>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

#include "cpu.h"
#include "fpu.h"
#include "guest.h"
#include "imports.h"

namespace rt
{
// ---- configuration
struct Config
{
	std::string gameRoot = "/sdcard/RA3";   // host directory holding the game (what the guest sees as C:\RA3)
	std::string dataRoot = "/tmp/ra3-data";  // writable area for everything else (saves, options, logs)
	std::string logFile;
	std::string langDir;
	uint32_t wideW = 0, wideH = 0;           // a game resolution shaped like the phone's screen (offered first)                     // a language pack folder: its files replace the game folder's (language.mix...)
	// launcher settings (<app data>/launcher.cfg); the /sdcard flag files still override them
	std::string language = "russian";   // RA3_<language>_1.12.SkuDef
	std::string renderer = "opengl";     // launcher: "opengl" or "vulkan" (experimental)
	bool rendererSet = false;            // the launcher chose (else /sdcard/ra3_vulkan picks Vulkan)
	std::string mod;                     // launcher: the mod to start, its .skudef relative to <game folder>/Mods ("" = none)
	bool playMovies = true;              // cutscenes and videos
	bool fps60 = false;                  // experimental 60 fps cap
	bool perfOverlay = false;            // launcher: frame time and GPU time under the FPS counter (/sdcard/ra3_overlay also)
	float uiScale = 1.f;                 // in-game interface size (HUD panels in the screen corners)
	bool fastShaders = false;
	int renderScale = 0;                 // launcher: the game's resolution as % of the screen height (0: the game's own setting)
	int upscaler = 1;                    // launcher: the picture onto the screen with 0 bilinear, 1 SGSR 1, 2 FSR 1 (upscale.h)
	float sceneScale = 1.f;              // Vulkan: the 3D drawn at this share of the resolution, the interface at full size
	uint32_t renderW = 0, renderH = 0;   // the resolution renderScale put in the profiles (also offered in the mode list)
	int rotateSpeed = 300;               // launcher: two-finger camera rotation speed, percent of the map pan speed
	int buttonSize = 100;                // launcher: on-screen hotkey button size, percent
	int buttonOpacity = 100;             // launcher: on-screen button opacity, percent
	bool panInvert = false;              // launcher: a swipe drags the map (the camera moves the other way)
	bool wideScreen = false;             // launcher: game picture as wide as the screen allows (Options.ini resolution patched)            // pixel shaders in mediump (launcher option for Mali / weaker GPUs)
};
std::string commandLine();               // the game's command line (language config)
extern Config config;

extern void (*logHook)(const char*);   // optional extra sink (on-screen console, logcat)
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool verbose();                 // extra diagnostics: enabled by creating /sdcard/ra3_verbose
uint64_t heapLiveBytes();
uint64_t limiterWaitUs();
uint64_t limiterWaitTotalUs();   // monotonic
// app in the background (another app opened, screen off): the game thread waits in Present and the game clock stops
void setBackground(bool bg);
bool background();
void waitWhileBackground();      // game thread, from Present
uint64_t pausedNs();             // total time spent paused (subtracted from the game's clocks)
void audioPause(bool pause);
// interface scaling: a touch on an enlarged HUD panel is mapped back to where the game drew that panel (back buffer pixels)
void uiUnmap(int& x, int& y);
void perfHintFrame(uint64_t workNs, int renderTid);   // Android performance hint session (ADPF)
void fpsPinTick();          // time the game spent in its frame limiter since the last call
bool shellActive();   // a menu dialog is on screen (user32_wm.cpp): touches drag with the left button
bool existsCached(const std::string& hostPath);   // through the cached listing of its folder
void dirCacheInvalidate();   // after creating, deleting or renaming files (rt.cpp caches directory listings)
void ioStats(uint64_t& bytes, uint64_t& us, uint64_t& calls);   // cumulative ReadFile totals
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ---- guest memory layout
constexpr uint32_t HeapBase = 0x01000000, HeapEnd = 0x60000000;      // malloc arena
constexpr uint32_t Heap2Base = 0x80000000, Heap2End = 0xf0000000;    // its continuation above 2 GB (large mods)
constexpr uint32_t VmBase = 0x60000000, VmEnd = 0x6f000000;           // VirtualAlloc
constexpr uint32_t ThreadBase = 0x71000000, ThreadEnd = 0x7f000000;   // thread stacks and TEBs
constexpr uint32_t StackSize = 0x400000;
constexpr uint32_t ExitMagic = 0xfffffff0;

// ---- guest heap (heap.cpp)
void heapInit();
uint32_t gmalloc(uint32_t size, uint32_t align = 16);
void gfree(uint32_t p);
uint32_t grealloc(uint32_t p, uint32_t size);
uint32_t gsize(uint32_t p);
uint32_t vmAlloc(uint32_t size);   // page granular, committed, zeroed
bool heapReadable(uint32_t addr, uint32_t size);   // [addr, addr+size) lies in committed heap memory (any thread)

// ---- strings
std::string gstr(uint32_t a);                  // NUL-terminated byte string
std::string gstrn(uint32_t a, uint32_t n);
std::u16string gwstr(uint32_t a);
std::string utf16to8(const std::u16string& s);
std::u16string utf8to16(const std::string& s);
uint32_t putStr(uint32_t dst, const std::string& s);      // writes with NUL, returns length
uint32_t putWStr(uint32_t dst, const std::u16string& s);
uint32_t newStr(const std::string& s);                    // heap copy

// ---- calling back into guest code
void callGuest(CPU* c, uint32_t fn, std::initializer_list<uint32_t> args, int popBytes = -1);   // -1: cdecl
uint32_t callGuestRet(CPU* c, uint32_t fn, std::initializer_list<uint32_t> args, int popBytes = -1);

// ---- paths
std::string hostPath(const std::string& winPath);   // case-insensitive resolve under gameRoot / dataRoot

// ---- handles
uint32_t newHandle(void* obj, int kind);
void* getHandle(uint32_t h, int kind);
void closeHandle(uint32_t h);

// ---- threads (kernel32.cpp)
struct ThreadCtx { CPU* cpu; uint32_t tid; uint32_t teb; uint32_t stackTop; };
ThreadCtx& thisThread();
uint32_t makeTeb(uint32_t stackLow, uint32_t stackHigh, uint32_t tid);
void setLastError(uint32_t e);
uint32_t getLastError();
uint32_t eventCreate(bool manual, bool initial);
void eventSet(uint32_t h);
void eventReset(uint32_t h);
int waitHandles(const uint32_t* hs, int n, bool all, uint32_t ms);
void traceRegister(uint32_t tid);
void traceDump();
void profDump();
void traceDumpCurrent(int n);   // ring of the calling thread only
void watchArm(uint32_t guestAddr);   // write-protect the page; the next write is logged with the writer's call ring
bool watchHit(uint32_t guestAddr);
void traceProfile(int ms);
void callStats();
// Starts a detached host thread with a large stack (bionic's default of 1 MiB is too small for lifted code).
void spawnHostThread(std::function<void()> fn, size_t stackBytes = 64u << 20);
// Starts a host thread with a guest thread context (stack, TEB) and runs fn on it (timers, callbacks).
void spawnGuestThread(std::function<void(CPU*)> fn, const char* name);

// ---- formatting (fmt.cpp)
struct ArgReader
{
	uint32_t addr;
	uint32_t u32() { uint32_t v = guest::load<uint32_t>(addr); addr += 4; return v; }
	uint64_t u64() { uint64_t v = guest::load<uint64_t>(addr); addr += 8; return v; }
	double f64() { double v = guest::load<double>(addr); addr += 8; return v; }
};
std::string formatA(const std::string& fmt, ArgReader& ap);
std::u16string formatW(const std::u16string& fmt, ArgReader& ap);
int scanA(const std::string& in, const std::string& fmt, ArgReader& ap, bool secure = false);

// ---- image info (set by the loader)
extern uint32_t imageBase, imageEntry;
extern std::vector<std::pair<uint32_t, uint32_t>> imageSections;   // sections of the game image (guest address, size)
}

#define ARG(i) (::guest::load<uint32_t>(c->r[ESP] + 4 + 4 * (i)))
#define SET(v) (c->r[EAX] = (uint32_t)(v))
#define IMP_ID(dll, nm, id, pop)                                                                 \
	static void imp_##id(CPU* c);                                                                  \
	static const struct Reg_##id { Reg_##id() { imports::registerFn(dll, nm, imp_##id, pop); } } reg_##id; \
	static void imp_##id(CPU* c)
#define IMP_STD(dll, name, nargs) IMP_ID(dll, #name, name, 4 * (nargs))
#define IMP_C(dll, name) IMP_ID(dll, #name, name, 0)
#define RET_F(x) do { fpush(c, (x)); } while (0)

namespace rt
{
// Implicit TLS template (from the PE TLS directory); set by the runner before threads start.
struct TlsInfo { uint32_t start = 0, end = 0, zeroFill = 0, index = 0; };
extern TlsInfo tls;
uint32_t newGuestStack(uint32_t& low);   // allocates a thread stack, returns the top
uint32_t spawnMainThread(CPU* c);        // sets up TEB/TLS/stack for the calling (main) thread, returns stack top
}

namespace rt { extern std::atomic<uint32_t> gLowerCallers[64], gLowerKeys[64]; }
