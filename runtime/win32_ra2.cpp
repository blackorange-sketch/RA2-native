// Win32 functions Red Alert 2 / Yuri's Revenge imports that RA3 did not: the statically linked MSVC 6 CRT's
// KERNEL32 needs (locale, environment, console), the ANSI USER32 window/dialog calls, GDI, OLE, VERSION, COMCTL32,
// the WSOCK32 extras and binkw32 (videos: not decoded yet, the game is told they cannot be opened).
// Most of these are stubs that log their first calls: the log shows which ones the game really depends on.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include "rt.h"
#include "input.h"
#include "cursor.h"

using namespace rt;

#define K "KERNEL32.dll"
#define U "USER32.dll"
#define G "GDI32.dll"
#define OLE "ole32.dll"
#define OA "OLEAUT32.dll"
#define CC "COMCTL32.dll"
#define VER "VERSION.dll"
#define IMM "IMM32.dll"
#define SHE "SHELL32.dll"
#define WS "WSOCK32.dll"
#define BINK "binkw32.dll"

// logs the first few calls of a stub
#define FIRST(n, ...) do { static std::atomic<int> cnt_{0}; if (cnt_++ < (n)) log(__VA_ARGS__); } while (0)

// ================= KERNEL32: CRT support (MSVC 6 runtime linked into the game)
IMP_STD(K, GetVersion, 0) { SET(0xc0000a04); }   // Windows 98 (4.10), as the game expects
IMP_STD(K, SetHandleCount, 1) { SET(ARG(0)); }
IMP_STD(K, GetFileType, 1) { uint32_t h = ARG(0); SET(h >= 0xfffffff4u ? 2 : 1); }   // std handles: character device; files: disk
IMP_STD(K, SetStdHandle, 2) { SET(1); }
IMP_STD(K, GetConsoleMode, 2) { SET(0); }
IMP_STD(K, WriteConsoleA, 5) { log("console: %s", gstrn(ARG(1), ARG(2)).c_str()); if (ARG(3)) guest::store<uint32_t>(ARG(3), ARG(2)); SET(1); }
IMP_STD(K, PeekConsoleInputA, 4) { if (ARG(3)) guest::store<uint32_t>(ARG(3), 0); SET(1); }
IMP_STD(K, FatalAppExitA, 2) { fatal("FatalAppExit: %s", gstr(ARG(1)).c_str()); }
IMP_STD(K, GetCPInfo, 2)
{
	uint32_t p = ARG(1);
	memset(guest::host(p), 0, 20);
	guest::store<uint32_t>(p, 1);        // MaxCharSize
	guest::store<uint8_t>(p + 4, '?');   // DefaultChar
	SET(1);
}
IMP_STD(K, IsValidCodePage, 1) { SET(1); }
IMP_STD(K, IsValidLocale, 2) { SET(1); }
IMP_STD(K, EnumSystemLocalesA, 2) { SET(1); }
// environment block: empty (two terminators)
IMP_STD(K, GetEnvironmentStrings, 0) { static uint32_t a = [] { uint32_t p = gmalloc(16); guest::store<uint32_t>(p, 0); return p; }(); SET(a); }
IMP_STD(K, GetEnvironmentStringsW, 0) { static uint32_t a = [] { uint32_t p = gmalloc(16); guest::store<uint32_t>(p, 0); return p; }(); SET(a); }
IMP_STD(K, FreeEnvironmentStringsA, 1) { SET(1); }
IMP_STD(K, FreeEnvironmentStringsW, 1) { SET(1); }
// character types for the CRT's ctype tables (Latin-1 is enough for an English game)
static uint16_t ctype1(uint32_t ch)
{
	uint16_t t = 0;
	if (ch >= 'A' && ch <= 'Z') t |= 0x1 | 0x100;              // C1_UPPER | C1_ALPHA
	if (ch >= 'a' && ch <= 'z') t |= 0x2 | 0x100;              // C1_LOWER | C1_ALPHA
	if (ch >= '0' && ch <= '9') t |= 0x4;                      // C1_DIGIT
	if (ch == ' ' || (ch >= 9 && ch <= 13)) t |= 0x8;          // C1_SPACE
	if (ch == ' ' || ch == '\t') t |= 0x40;                    // C1_BLANK
	if (ch < 32 || ch == 127) t |= 0x20;                       // C1_CNTRL
	if ((ch > 32 && ch < 48) || (ch > 57 && ch < 65) || (ch > 90 && ch < 97) || (ch > 122 && ch < 127)) t |= 0x10;   // C1_PUNCT
	if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) t |= 0x80;   // C1_XDIGIT
	if (ch >= 0xc0 && ch <= 0xff && ch != 0xd7 && ch != 0xf7) t |= 0x100 | (ch < 0xdf ? 0x1 : 0x2);
	return t;
}
IMP_STD(K, GetStringTypeA, 5)
{
	// (lcid, type, src, count, out)
	int n = (int)ARG(3);
	if (n < 0) n = (int)gstr(ARG(2)).size() + 1;
	for (int i = 0; i < n; i++) guest::store<uint16_t>(ARG(4) + 2 * i, ARG(1) == 1 ? ctype1(guest::load<uint8_t>(ARG(2) + i)) : 0);
	SET(1);
}
IMP_STD(K, GetStringTypeW, 4)
{
	// (type, src, count, out)
	int n = (int)ARG(2);
	if (n < 0) n = (int)gwstr(ARG(1)).size() + 1;
	for (int i = 0; i < n; i++) { uint16_t ch = guest::load<uint16_t>(ARG(1) + 2 * i); guest::store<uint16_t>(ARG(3) + 2 * i, ARG(0) == 1 && ch < 256 ? ctype1(ch) : 0); }
	SET(1);
}
template <class T> static void lcmap(CPU* c, uint32_t flags, uint32_t src, int n, uint32_t dst, int cap)
{
	if (n < 0) { n = 0; while (guest::load<T>(src + sizeof(T) * n)) n++; n++; }
	if (!cap) { SET(n); return; }
	int m = std::min(n, cap);
	for (int i = 0; i < m; i++)
	{
		T ch = guest::load<T>(src + sizeof(T) * i);
		if ((flags & 0x200) && ch >= 'A' && ch <= 'Z') ch += 32;   // LCMAP_LOWERCASE
		if ((flags & 0x100) && ch >= 'a' && ch <= 'z') ch -= 32;   // LCMAP_UPPERCASE
		guest::store<T>(dst + sizeof(T) * i, ch);
	}
	SET(m);
}
IMP_STD(K, LCMapStringA, 6) { lcmap<uint8_t>(c, ARG(1), ARG(2), (int)ARG(3), ARG(4), (int)ARG(5)); }
IMP_STD(K, LCMapStringW, 6) { lcmap<uint16_t>(c, ARG(1), ARG(2), (int)ARG(3), ARG(4), (int)ARG(5)); }
template <class T> static void cmpstr(CPU* c, uint32_t flags, uint32_t a, int na, uint32_t b, int nb)
{
	auto len = [](uint32_t p, int n) { if (n >= 0) return n; int k = 0; while (guest::load<T>(p + sizeof(T) * k)) k++; return k; };
	na = len(a, na); nb = len(b, nb);
	for (int i = 0; i < std::min(na, nb); i++)
	{
		uint32_t x = guest::load<T>(a + sizeof(T) * i), y = guest::load<T>(b + sizeof(T) * i);
		if (flags & 1) { if (x >= 'a' && x <= 'z') x -= 32; if (y >= 'a' && y <= 'z') y -= 32; }   // NORM_IGNORECASE
		if (x != y) { SET(x < y ? 1 : 3); return; }
	}
	SET(na == nb ? 2 : na < nb ? 1 : 3);
}
IMP_STD(K, CompareStringA, 6) { cmpstr<uint8_t>(c, ARG(1), ARG(2), (int)ARG(3), ARG(4), (int)ARG(5)); }
IMP_STD(K, CompareStringW, 6) { cmpstr<uint16_t>(c, ARG(1), ARG(2), (int)ARG(3), ARG(4), (int)ARG(5)); }
IMP_STD(K, lstrlenA, 1) { SET(ARG(0) ? strlen((const char*)guest::host(ARG(0))) : 0); }
IMP_STD(K, lstrlenW, 1) { SET(ARG(0) ? gwstr(ARG(0)).size() : 0); }
IMP_STD(K, lstrcpyA, 2) { putStr(ARG(0), gstr(ARG(1))); SET(ARG(0)); }
IMP_STD(K, lstrcatA, 2) { putStr(ARG(0), gstr(ARG(0)) + gstr(ARG(1))); SET(ARG(0)); }
IMP_STD(K, MulDiv, 3)
{
	int32_t d = (int32_t)ARG(2);
	if (!d) { SET(0xffffffff); return; }
	int64_t v = (int64_t)(int32_t)ARG(0) * (int32_t)ARG(1);
	v = (v >= 0) == (d > 0) ? (v + d / 2) / d : (v - d / 2) / d;   // rounded
	SET((uint32_t)(int32_t)v);
}
IMP_STD(K, RtlUnwind, 4)
{
	// only reached when an exception is dispatched, which this runtime does not do
	log("RtlUnwind(frame %08x, target %08x) called: SEH unwinding is not supported", ARG(0), ARG(1));
	traceDumpCurrent(32);
}
IMP_STD(K, FlushInstructionCache, 3) { SET(1); }
IMP_STD(K, FormatMessageA, 7) { if (ARG(4)) putStr(ARG(4), "error"); SET(5); }

// ---- time conversions (FILETIME: 100 ns since 1601, SYSTEMTIME: 8 WORDs)
static void toSystemTime(uint64_t ft, uint32_t st, bool local)
{
	time_t t = (time_t)(ft / 10000000ull - 11644473600ull);
	struct tm tm;
	if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
	uint16_t v[8] = {(uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_wday, (uint16_t)tm.tm_mday,
		(uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec, (uint16_t)(ft / 10000 % 1000)};
	for (int i = 0; i < 8; i++) guest::store<uint16_t>(st + 2 * i, v[i]);
}
IMP_STD(K, FileTimeToSystemTime, 2) { toSystemTime(guest::load<uint64_t>(ARG(0)), ARG(1), false); SET(1); }
IMP_STD(K, FileTimeToLocalFileTime, 2)
{
	time_t now = time(nullptr); struct tm tm; localtime_r(&now, &tm);
	guest::store<uint64_t>(ARG(1), guest::load<uint64_t>(ARG(0)) + (int64_t)tm.tm_gmtoff * 10000000ll);
	SET(1);
}
IMP_STD(K, SystemTimeToFileTime, 2)
{
	struct tm tm{};
	uint32_t s = ARG(0);
	tm.tm_year = guest::load<uint16_t>(s) - 1900; tm.tm_mon = guest::load<uint16_t>(s + 2) - 1; tm.tm_mday = guest::load<uint16_t>(s + 6);
	tm.tm_hour = guest::load<uint16_t>(s + 8); tm.tm_min = guest::load<uint16_t>(s + 10); tm.tm_sec = guest::load<uint16_t>(s + 12);
	time_t t = timegm(&tm);
	guest::store<uint64_t>(ARG(1), ((uint64_t)t + 11644473600ull) * 10000000ull + guest::load<uint16_t>(s + 14) * 10000ull);
	SET(1);
}
IMP_STD(K, CompareFileTime, 2)
{
	uint64_t a = guest::load<uint64_t>(ARG(0)), b = guest::load<uint64_t>(ARG(1));
	SET(a < b ? 0xffffffff : a > b ? 1 : 0);
}
IMP_STD(K, GetDateFormatA, 6) { SET(putStr(ARG(4), "01/01/2001") + 1); }

// ---- files, drives, processes
IMP_STD(K, GetFileAttributesA, 1)
{
	std::string hp = hostPath(gstr(ARG(0)));
	struct stat st;
	if (stat(hp.c_str(), &st) != 0) { setLastError(2); SET(0xffffffff); return; }
	SET(S_ISDIR(st.st_mode) ? 0x10 : 0x80);   // DIRECTORY / NORMAL
}
IMP_STD(K, GetWindowsDirectoryA, 2) { SET(putStr(ARG(0), "C:\\Windows")); }
IMP_STD(K, GetLogicalDriveStringsA, 2)
{
	// C:\ only, followed by the empty string
	static const char s[] = "C:\\\0";
	if (ARG(0) < sizeof s) { SET(sizeof s); return; }
	memcpy(guest::host(ARG(1)), s, sizeof s);
	SET(sizeof s - 1);
}
IMP_STD(K, GetDriveTypeA, 1) { SET(3); }   // DRIVE_FIXED
IMP_STD(K, GetVolumeInformationA, 8)
{
	// (root, name, nameSize, serial*, maxComponent*, flags*, fsName, fsNameSize)
	if (ARG(1) && ARG(2)) putStr(ARG(1), "RA2");
	if (ARG(3)) guest::store<uint32_t>(ARG(3), 0x12345678);
	if (ARG(4)) guest::store<uint32_t>(ARG(4), 255);
	if (ARG(5)) guest::store<uint32_t>(ARG(5), 0);
	if (ARG(6) && ARG(7)) putStr(ARG(6), "NTFS");
	SET(1);
}
IMP_STD(K, DeviceIoControl, 8) { SET(0); setLastError(1); }
IMP_STD(K, CreateProcessA, 10) { log("CreateProcessA(%s, %s): not supported", ARG(0) ? gstr(ARG(0)).c_str() : "-", ARG(1) ? gstr(ARG(1)).c_str() : "-"); SET(0); setLastError(2); }
IMP_STD(K, GetExitCodeProcess, 2) { if (ARG(1)) guest::store<uint32_t>(ARG(1), 0); SET(1); }
IMP_STD(K, GetOverlappedResult, 4) { if (ARG(2)) guest::store<uint32_t>(ARG(2), 0); SET(0); }
IMP_STD(K, MapViewOfFileEx, 6) { SET(0); setLastError(5); }
IMP_STD(K, UnmapViewOfFile, 1) { SET(1); }
// serial ports (modem / null-modem play): there are none
IMP_STD(K, EscapeCommFunction, 2) { SET(0); }
IMP_STD(K, ClearCommBreak, 1) { SET(0); }
IMP_STD(K, SetCommBreak, 1) { SET(0); }
IMP_STD(K, ClearCommError, 3) { SET(0); }
IMP_STD(K, GetCommState, 2) { SET(0); }
IMP_STD(K, SetCommState, 2) { SET(0); }
IMP_STD(K, PurgeComm, 2) { SET(0); }
IMP_STD(K, SetupComm, 3) { SET(0); }
IMP_STD(K, GetCommMask, 2) { SET(0); }
IMP_STD(K, GetCommModemStatus, 2) { SET(0); }
IMP_STD(K, SetCommTimeouts, 2) { SET(0); }

// ---- resources: walked in the mapped image (.rsrc)
namespace
{
uint32_t rsrcBase()
{
	uint32_t pe = guest::load<uint32_t>(imageBase + 0x3c);
	uint32_t rva = guest::load<uint32_t>(imageBase + pe + 24 + 96 + 2 * 8);
	return rva ? imageBase + rva : 0;
}
// id: an integer id (< 0x10000) or a guest string ("#123" also means an integer)
uint32_t findEntry(uint32_t dir, uint32_t id, uint32_t root)
{
	std::string name;
	if (id >= 0x10000)
	{
		name = gstr(id);
		if (!name.empty() && name[0] == '#') { id = (uint32_t)atoi(name.c_str() + 1); name.clear(); }
	}
	uint16_t nNamed = guest::load<uint16_t>(dir + 12), nId = guest::load<uint16_t>(dir + 14);
	for (uint32_t i = 0; i < (uint32_t)nNamed + nId; i++)
	{
		uint32_t e = dir + 16 + 8 * i, nm = guest::load<uint32_t>(e), off = guest::load<uint32_t>(e + 4);
		bool match;
		if (nm & 0x80000000)
		{
			if (name.empty()) continue;
			uint32_t s = root + (nm & 0x7fffffff);
			uint16_t n = guest::load<uint16_t>(s);
			std::string t;
			for (uint16_t k = 0; k < n; k++) t += (char)guest::load<uint16_t>(s + 2 + 2 * k);
			match = strcasecmp(t.c_str(), name.c_str()) == 0;
		}
		else match = name.empty() && nm == id;
		if (match) return off;
	}
	return 0xffffffff;
}
}
IMP_STD(K, FindResourceA, 3)
{
	// (module, name, type): type -> name -> first language; returns the data entry's guest address
	uint32_t root = rsrcBase();
	uint32_t res = 0;
	if (root)
	{
		uint32_t t = findEntry(root, ARG(2), root);
		if (t != 0xffffffff && (t & 0x80000000))
		{
			uint32_t n = findEntry(root + (t & 0x7fffffff), ARG(1), root);
			if (n != 0xffffffff && (n & 0x80000000))
			{
				uint32_t langDir = root + (n & 0x7fffffff);
				uint32_t first = guest::load<uint32_t>(langDir + 16 + 4);
				if (!(first & 0x80000000)) res = root + first;
			}
		}
	}
	FIRST(40, "FindResourceA(%s, type %s) -> %08x", ARG(1) >= 0x10000 ? gstr(ARG(1)).c_str() : std::to_string(ARG(1)).c_str(),
		ARG(2) >= 0x10000 ? gstr(ARG(2)).c_str() : std::to_string(ARG(2)).c_str(), res);
	SET(res);
}
IMP_STD(K, LoadResource, 2) { SET(ARG(1) ? imageBase + guest::load<uint32_t>(ARG(1)) : 0); }
IMP_STD(K, LockResource, 1) { SET(ARG(0)); }
IMP_STD(K, SizeofResource, 2) { SET(ARG(1) ? guest::load<uint32_t>(ARG(1) + 4) : 0); }

namespace rt { void uiUnmap(int&, int&) {} }   // the interface is not enlarged (yet)

// ================= USER32 (ANSI windows; one real window: the game's)
extern uint32_t wndProc;   // input.cpp
IMP_ID(U, "RegisterClassA", RegisterClassA, 4)
{
	uint32_t wc = ARG(0);
	if (wc) { wndProc = guest::load<uint32_t>(wc + 4); log("RegisterClassA: wndproc %x class %s", wndProc, gstr(guest::load<uint32_t>(wc + 36)).c_str()); }
	SET(0xc001);
}
IMP_ID(U, "CreateWindowExA", CreateWindowExA, 48)
{
	log("CreateWindowExA(class %s, title %s, style %x, %d,%d %dx%d)", ARG(1) >= 0x10000 ? gstr(ARG(1)).c_str() : "#", ARG(2) ? gstr(ARG(2)).c_str() : "", ARG(3),
		(int)ARG(4), (int)ARG(5), (int)ARG(6), (int)ARG(7));
	// the window procedure sees WM_NCCREATE and WM_CREATE like on Windows (the game creates objects there)
	if (wndProc)
	{
		uint32_t cs = gmalloc(48);   // CREATESTRUCTA
		const uint32_t v[12] = {ARG(11), ARG(10), ARG(9), ARG(8), ARG(7), ARG(6), ARG(5), ARG(4), ARG(3), ARG(2), ARG(1), ARG(0)};
		for (int i = 0; i < 12; i++) guest::store<uint32_t>(cs + 4 * i, v[i]);
		callGuestRet(c, wndProc, {0x30001u, 0x81u, 0u, cs}, 16);   // WM_NCCREATE
		uint32_t r = callGuestRet(c, wndProc, {0x30001u, 0x01u, 0u, cs}, 16);   // WM_CREATE
		log("CreateWindowExA: WM_CREATE -> %d", (int)r);
	}
	SET(0x30001);
}
IMP_ID(U, "DestroyWindow", DestroyWindow, 4) { SET(1); }
IMP_ID(U, "CloseWindow", CloseWindow, 4) { SET(1); }
IMP_ID(U, "MoveWindow", MoveWindow, 24) { SET(1); }
IMP_ID(U, "GetActiveWindow", GetActiveWindow, 0) { SET(0x30001); }
IMP_ID(U, "SetActiveWindow", SetActiveWindow, 4) { SET(0x30001); }
IMP_ID(U, "BringWindowToTop", BringWindowToTop, 4) { SET(1); }
IMP_ID(U, "GetTopWindow", GetTopWindow, 4) { SET(0); }
IMP_ID(U, "GetWindow", GetWindow, 8) { SET(0); }
IMP_ID(U, "GetParent", GetParent, 4) { SET(0); }
IMP_ID(U, "IsWindowVisible", IsWindowVisible, 4) { SET(1); }
IMP_ID(U, "IsWindowEnabled", IsWindowEnabled, 4) { SET(1); }
IMP_ID(U, "EnableWindow", EnableWindow, 8) { SET(0); }
IMP_ID(U, "EnumChildWindows", EnumChildWindows, 12) { SET(1); }
IMP_ID(U, "WindowFromPoint", WindowFromPoint, 8) { SET(0x30001); }
IMP_ID(U, "ChildWindowFromPoint", ChildWindowFromPoint, 12) { SET(0x30001); }
IMP_ID(U, "ChildWindowFromPointEx", ChildWindowFromPointEx, 16) { SET(0x30001); }
IMP_ID(U, "GetClassNameA", GetClassNameA, 12) { SET(putStr(ARG(1), "Yuri's Revenge")); }
IMP_ID(U, "GetWindowTextA", GetWindowTextA, 12) { if (ARG(2)) guest::store<uint8_t>(ARG(1), 0); SET(0); }
IMP_ID(U, "SetWindowLongA", SetWindowLongA, 12) { SET(0); }
IMP_ID(U, "CallWindowProcA", CallWindowProcA, 20) { SET(callGuestRet(c, ARG(0), {ARG(1), ARG(2), ARG(3), ARG(4)}, 16)); }
IMP_ID(U, "GetMenu", GetMenu, 4) { SET(0); }
IMP_ID(U, "GetWindowContextHelpId", GetWindowContextHelpId, 4) { SET(0); }
IMP_ID(U, "WinHelpA", WinHelpA, 16) { SET(0); }
IMP_ID(U, "AdjustWindowRectEx", AdjustWindowRectEx, 16) { SET(1); }
IMP_ID(U, "GetUpdateRect", GetUpdateRect, 12) { SET(0); }
IMP_ID(U, "InvalidateRect", InvalidateRect, 12) { SET(1); }
IMP_ID(U, "ValidateRect", ValidateRect, 8) { SET(1); }
IMP_ID(U, "RedrawWindow", RedrawWindow, 16) { SET(1); }
IMP_ID(U, "LockWindowUpdate", LockWindowUpdate, 4) { SET(1); }
IMP_ID(U, "BeginPaint", BeginPaint, 8) { if (ARG(1)) memset(guest::host(ARG(1)), 0, 64); SET(0x60001); }
IMP_ID(U, "EndPaint", EndPaint, 8) { SET(1); }
IMP_ID(U, "GetDC", GetDC, 4) { SET(0x60001); }
IMP_ID(U, "ReleaseDC", ReleaseDC, 8) { SET(1); }
IMP_ID(U, "SendMessageA", SendMessageA, 16)
{
	if (wndProc && ARG(0) == 0x30001) { SET(callGuestRet(c, wndProc, {ARG(0), ARG(1), ARG(2), ARG(3)}, 16)); return; }
	SET(0);
}
IMP_ID(U, "PostMessageA", PostMessageA, 16) { FIRST(20, "PostMessageA(hwnd %x, msg %x, %x, %x) dropped", ARG(0), ARG(1), ARG(2), ARG(3)); SET(1); }
IMP_ID(U, "GetCapture", GetCapture, 0) { SET(0); }
IMP_ID(U, "SetCapture", SetCapture, 4) { SET(0); }
IMP_ID(U, "ReleaseCapture", ReleaseCapture, 0) { SET(1); }
IMP_ID(U, "GetCursorPos", GetCursorPos, 4)
{
	// the touch layer keeps the guest cursor in the window messages; the client area starts at the screen origin
	float x = 0, y = 0, sz; bool pr;
	input::cursor(x, y, pr, sz);
	guest::store<int32_t>(ARG(0), (int32_t)x); guest::store<int32_t>(ARG(0) + 4, (int32_t)y);
	SET(1);
}
IMP_ID(U, "SetCursorPos", SetCursorPos, 8) { SET(1); }
IMP_ID(U, "ShowCursor", ShowCursor, 4) { static int n = 0; n += ARG(0) ? 1 : -1; SET((uint32_t)n); }
IMP_ID(U, "LoadCursorA", LoadCursorA, 8) { SET(0x40002); }
IMP_ID(U, "ToAscii", ToAscii, 20)
{
	uint32_t vk = ARG(0);
	char ch = 0;
	if (vk >= 'A' && vk <= 'Z') ch = (char)(vk + 32);
	else if ((vk >= '0' && vk <= '9') || vk == ' ' || vk == 13 || vk == 8 || vk == 27) ch = (char)vk;
	if (!ch) { SET(0); return; }
	guest::store<uint16_t>(ARG(3), (uint8_t)ch);
	SET(1);
}
IMP_ID(U, "MapVirtualKeyA", MapVirtualKeyA, 8) { SET(ARG(0)); }
IMP_ID(U, "GetKeyNameTextA", GetKeyNameTextA, 12) { uint32_t sc = (ARG(0) >> 16) & 0xff; SET(putStr(ARG(1), sc ? std::string(1, (char)sc) : "")); }
IMP_ID(U, "GetSysColor", GetSysColor, 4) { SET(0x00c0c0c0); }
IMP_ID(U, "SetRect", SetRect, 20) { for (int i = 0; i < 4; i++) guest::store<uint32_t>(ARG(0) + 4 * i, ARG(1 + i)); SET(1); }
IMP_ID(U, "IntersectRect", IntersectRect, 12)
{
	int32_t a[4], b[4], r[4];
	for (int i = 0; i < 4; i++) { a[i] = (int32_t)guest::load<uint32_t>(ARG(1) + 4 * i); b[i] = (int32_t)guest::load<uint32_t>(ARG(2) + 4 * i); }
	r[0] = std::max(a[0], b[0]); r[1] = std::max(a[1], b[1]); r[2] = std::min(a[2], b[2]); r[3] = std::min(a[3], b[3]);
	bool ok = r[0] < r[2] && r[1] < r[3];
	for (int i = 0; i < 4; i++) guest::store<int32_t>(ARG(0) + 4 * i, ok ? r[i] : 0);
	SET(ok);
}
IMP_ID(U, "RegisterHotKey", RegisterHotKey, 16) { SET(1); }
IMP_ID(U, "TranslateAcceleratorA", TranslateAcceleratorA, 12) { SET(0); }
IMP_ID(U, "IsDialogMessageA", IsDialogMessageA, 8) { SET(0); }
IMP_ID(U, "CharToOemBuffA", CharToOemBuffA, 12) { if (ARG(0) != ARG(1)) memmove(guest::host(ARG(1)), guest::host(ARG(0)), ARG(2)); SET(1); }
IMP_ID(U, "WaitForInputIdle", WaitForInputIdle, 8) { SET(0); }
// dialogs (error boxes, the old launcher's options): not shown, logged
IMP_ID(U, "DialogBoxParamA", DialogBoxParamA, 20) { log("DialogBoxParamA(template %x) ignored", ARG(1)); SET(1); }
IMP_ID(U, "CreateDialogParamA", CreateDialogParamA, 20) { log("CreateDialogParamA(template %x) ignored", ARG(1)); SET(0); }
IMP_ID(U, "CreateDialogIndirectParamA", CreateDialogIndirectParamA, 20) { log("CreateDialogIndirectParamA ignored"); SET(0); }
IMP_ID(U, "MessageBoxIndirectA", MessageBoxIndirectA, 4) { log("MessageBoxIndirectA: %s", gstr(guest::load<uint32_t>(ARG(0) + 12)).c_str()); SET(1); }
IMP_ID(U, "SetDlgItemTextA", SetDlgItemTextA, 12) { SET(1); }
IMP_ID(U, "GetDlgCtrlID", GetDlgCtrlID, 4) { SET(0); }
IMP_ID(U, "IsDlgButtonChecked", IsDlgButtonChecked, 8) { SET(0); }
IMP_ID(U, "CheckDlgButton", CheckDlgButton, 12) { SET(1); }
IMP_ID(U, "GetNextDlgTabItem", GetNextDlgTabItem, 12) { SET(0); }

// ================= GDI32: device contexts are fake; DIB sections get real guest memory
IMP_ID(G, "CreateDIBSection", CreateDIBSection, 24)
{
	// (dc, BITMAPINFO*, usage, bits**, section, offset)
	uint32_t bi = ARG(1);
	int32_t w = (int32_t)guest::load<uint32_t>(bi + 4), h = (int32_t)guest::load<uint32_t>(bi + 8);
	uint16_t bpp = guest::load<uint16_t>(bi + 14);
	uint32_t stride = ((uint32_t)std::abs(w) * bpp + 31) / 32 * 4, size = stride * (uint32_t)std::abs(h);
	uint32_t bits = gmalloc(std::max<uint32_t>(size, 16));
	memset(guest::host(bits), 0, size);
	if (ARG(3)) guest::store<uint32_t>(ARG(3), bits);
	log("CreateDIBSection %dx%d %u bpp -> %08x", w, h, bpp, bits);
	SET(0x70000 + (bits >> 8));
}
IMP_ID(G, "SelectObject", SelectObject, 8) { SET(0x50001); }
IMP_ID(G, "DeleteObject", DeleteObject, 4) { SET(1); }
IMP_ID(G, "CreateSolidBrush", CreateSolidBrush, 4) { SET(0x50002); }
IMP_ID(G, "CreateFontIndirectA", CreateFontIndirectA, 4) { SET(0x50003); }
IMP_ID(G, "GetTextMetricsA", GetTextMetricsA, 8)
{
	memset(guest::host(ARG(1)), 0, 56);
	guest::store<uint32_t>(ARG(1), 16); guest::store<uint32_t>(ARG(1) + 4, 13); guest::store<uint32_t>(ARG(1) + 8, 3);   // height, ascent, descent
	guest::store<uint32_t>(ARG(1) + 20, 8); guest::store<uint32_t>(ARG(1) + 24, 16);                                     // avg / max width
	SET(1);
}
IMP_ID(G, "TextOutA", TextOutA, 20) { FIRST(10, "TextOutA(%d,%d '%s') not drawn", (int)ARG(1), (int)ARG(2), gstrn(ARG(3), ARG(4)).c_str()); SET(1); }
IMP_ID(G, "GetDeviceCaps", GetDeviceCaps, 8)
{
	int w, h; input::backSize(w, h);
	switch (ARG(1))
	{
	case 8: SET(w ? w : 800); break;    // HORZRES
	case 10: SET(h ? h : 600); break;   // VERTRES
	case 12: SET(16); break;            // BITSPIXEL
	case 14: SET(1); break;             // PLANES
	case 88: case 90: SET(96); break;   // LOGPIXELSX/Y
	default: SET(0);
	}
}
IMP_ID(G, "SetTextColor", SetTextColor, 8) { SET(0); }
IMP_ID(G, "GetTextColor", GetTextColor, 4) { SET(0); }
IMP_ID(G, "SetBkColor", SetBkColor, 8) { SET(0); }
IMP_ID(G, "GetBkColor", GetBkColor, 4) { SET(0); }
IMP_ID(G, "SetBkMode", SetBkMode, 8) { SET(1); }
IMP_ID(G, "GetBkMode", GetBkMode, 4) { SET(1); }
IMP_ID(G, "SaveDC", SaveDC, 4) { SET(1); }
IMP_ID(G, "RestoreDC", RestoreDC, 8) { SET(1); }
IMP_ID(G, "DPtoLP", DPtoLP, 12) { SET(1); }
IMP_ID(G, "SetViewportOrgEx", SetViewportOrgEx, 16) { SET(1); }
IMP_ID(G, "SetWindowOrgEx", SetWindowOrgEx, 16) { SET(1); }
IMP_ID(G, "SetGraphicsMode", SetGraphicsMode, 8) { SET(1); }
IMP_ID(G, "ModifyWorldTransform", ModifyWorldTransform, 12) { SET(1); }

// ================= OLE / OLEAUT32 (the game registers a COM automation object; nothing uses it here)
IMP_ID(OLE, "OleInitialize", OleInitialize, 4) { SET(0); }
IMP_ID(OLE, "OleUninitialize", OleUninitialize, 0) {}
IMP_ID(OLE, "CoRegisterClassObject", CoRegisterClassObject, 20) { if (ARG(4)) guest::store<uint32_t>(ARG(4), 1); SET(0); }
IMP_ID(OLE, "CoRevokeClassObject", CoRevokeClassObject, 4) { SET(0); }
IMP_ID(OLE, "CoDisconnectObject", CoDisconnectObject, 8) { SET(0); }
IMP_ID(OLE, "CoFileTimeNow", CoFileTimeNow, 4) { guest::store<uint64_t>(ARG(0), ((uint64_t)time(nullptr) + 11644473600ull) * 10000000ull); SET(0); }
IMP_ID(OLE, "StringFromGUID2", StringFromGUID2, 12) { SET(putWStr(ARG(1), u"{00000000-0000-0000-0000-000000000000}") + 1); }
IMP_ID(OLE, "StringFromCLSID", StringFromCLSID, 8) { uint32_t p = gmalloc(80); putWStr(p, u"{00000000-0000-0000-0000-000000000000}"); guest::store<uint32_t>(ARG(1), p); SET(0); }
IMP_ID(OLE, "CLSIDFromString", CLSIDFromString, 8) { memset(guest::host(ARG(1)), 0, 16); SET(0); }
IMP_ID(OLE, "StgCreateDocfile", StgCreateDocfile, 16) { if (ARG(3)) guest::store<uint32_t>(ARG(3), 0); SET(0x80004005); }
IMP_ID(OLE, "StgOpenStorage", StgOpenStorage, 24) { if (ARG(5)) guest::store<uint32_t>(ARG(5), 0); SET(0x80004005); }
IMP_ID(OLE, "OleSaveToStream", OleSaveToStream, 8) { SET(0x80004005); }
IMP_ID(OLE, "OleLoadFromStream", OleLoadFromStream, 12) { SET(0x80004005); }
IMP_ID(OA, "#2", SysAllocString, 4) { auto s = gwstr(ARG(0)); uint32_t p = gmalloc(2 * s.size() + 6); guest::store<uint32_t>(p, 2 * s.size()); putWStr(p + 4, s); SET(p + 4); }
IMP_ID(OA, "#6", SysFreeString, 4) { if (ARG(0)) gfree(ARG(0) - 4); }
IMP_ID(OA, "#8", VariantInit, 4) { memset(guest::host(ARG(0)), 0, 16); }
IMP_ID(OA, "#9", VariantClear, 4) { memset(guest::host(ARG(0)), 0, 16); SET(0); }
IMP_ID(OA, "#12", VariantChangeType, 16) { SET(0x80020005); }
IMP_ID(OA, "#33", RegisterActiveObject, 16) { if (ARG(3)) guest::store<uint32_t>(ARG(3), 1); SET(0); }
IMP_ID(OA, "#34", RevokeActiveObject, 8) { SET(0); }
IMP_ID(OA, "#161", LoadTypeLib, 8) { if (ARG(1)) guest::store<uint32_t>(ARG(1), 0); SET(0x80029c4a); }
IMP_ID(OA, "#200", GetErrorInfo, 8) { if (ARG(1)) guest::store<uint32_t>(ARG(1), 0); SET(1); }
IMP_ID(OA, "#201", SetErrorInfo, 8) { SET(0); }
IMP_ID(OA, "#202", CreateErrorInfo, 4) { if (ARG(0)) guest::store<uint32_t>(ARG(0), 0); SET(0x80004005); }

// ================= COMCTL32 (drag images), VERSION, IMM32, SHELL32
IMP_ID(CC, "ImageList_BeginDrag", ImageList_BeginDrag, 16) { SET(0); }
IMP_ID(CC, "ImageList_EndDrag", ImageList_EndDrag, 0) {}
IMP_ID(CC, "ImageList_DragEnter", ImageList_DragEnter, 12) { SET(0); }
IMP_ID(CC, "ImageList_DragMove", ImageList_DragMove, 8) { SET(0); }
IMP_ID(CC, "ImageList_DragShowNolock", ImageList_DragShowNolock, 4) { SET(0); }
IMP_ID(CC, "ImageList_Destroy", ImageList_Destroy, 4) { SET(1); }
IMP_ID(CC, "#17", InitCommonControls, 0) {}
IMP_ID(CC, "DllGetVersion", ComctlDllGetVersion, 4)
{
	// DLLVERSIONINFO {cbSize, major, minor, build, platform}: version 5.81
	guest::store<uint32_t>(ARG(0) + 4, 5); guest::store<uint32_t>(ARG(0) + 8, 81);
	guest::store<uint32_t>(ARG(0) + 12, 4704); guest::store<uint32_t>(ARG(0) + 16, 2);
	SET(0);
}
IMP_ID(VER, "GetFileVersionInfoSizeA", GetFileVersionInfoSizeA, 8) { log("GetFileVersionInfoSizeA(%s)", gstr(ARG(0)).c_str()); if (ARG(1)) guest::store<uint32_t>(ARG(1), 0); SET(0); }
IMP_ID(VER, "GetFileVersionInfoA", GetFileVersionInfoA, 16) { SET(0); }
IMP_ID(VER, "VerQueryValueA", VerQueryValueA, 16) { SET(0); }
IMP_ID(IMM, "ImmGetCompositionStringA", ImmGetCompositionStringA, 16) { SET(0); }
IMP_ID(IMM, "ImmGetCandidateListA", ImmGetCandidateListA, 16) { SET(0); }
IMP_ID(SHE, "FindExecutableA", FindExecutableA, 12) { if (ARG(2)) guest::store<uint8_t>(ARG(2), 0); SET(2); }

// ================= WSOCK32 extras (the rest maps onto ws2.cpp through the same ordinals)
IMP_ID(WS, "#101", WSAAsyncSelect, 16) { log("WSAAsyncSelect(socket %u, hwnd %x, msg %x, events %x): events not delivered yet", ARG(0), ARG(1), ARG(2), ARG(3)); SET(0); }
IMP_ID(WS, "#1111", EnumProtocolsA, 12)
{
	// no IPX/SPX: report no protocols (the game then offers TCP/IP only)
	if (ARG(2)) guest::store<uint32_t>(ARG(2), 0);
	SET(0);
}

// ================= binkw32: videos are not decoded yet; BinkOpen fails and the game skips the movie
// Videos are skipped: BinkOpen fails (the game checks it). With BINKFILEHANDLE (0x800000) the first argument is a
// file handle, not a name.
IMP_ID(BINK, "_BinkOpen@8", BinkOpen, 8)
{
	if (ARG(1) & 0x800000) FIRST(20, "BinkOpen(file handle %x): videos are not supported yet, skipped", ARG(0));
	else FIRST(20, "BinkOpen(%s): videos are not supported yet, skipped", gstr(ARG(0)).c_str());
	SET(0);
}
IMP_ID(BINK, "_BinkGetError@0", BinkGetError, 0) { static uint32_t s = newStr("video playback is not supported"); SET(s); }
IMP_ID(BINK, "_BinkSetSoundSystem@8", BinkSetSoundSystem, 8) { SET(1); }
IMP_ID(BINK, "_BinkOpenDirectSound@4", BinkOpenDirectSound, 4) { SET(0); }
IMP_ID(BINK, "_BinkSetVolume@8", BinkSetVolume, 8) {}
IMP_ID(BINK, "_BinkClose@4", BinkClose, 4) {}
IMP_ID(BINK, "_BinkDDSurfaceType@4", BinkDDSurfaceType, 4) { SET(0xffffffff); }
IMP_ID(BINK, "_BinkGoto@12", BinkGoto, 12) {}
IMP_ID(BINK, "_BinkPause@8", BinkPause, 8) { SET(0); }
IMP_ID(BINK, "_BinkNextFrame@4", BinkNextFrame, 4) { if (ARG(0)) guest::store<uint32_t>(ARG(0) + 12, guest::load<uint32_t>(ARG(0) + 12) + 1); }
IMP_ID(BINK, "_BinkCopyToBuffer@28", BinkCopyToBuffer, 28) { SET(0); }
IMP_ID(BINK, "_BinkDoFrame@4", BinkDoFrame, 4) { SET(0); }
IMP_ID(BINK, "_BinkWait@4", BinkWait, 4) { SET(0); }
