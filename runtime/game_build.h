#pragma once
// The game build a library is recompiled from. The same runtime serves both games of the Ultimate Collection: built
// with RA2_CLASSIC it runs Red Alert 2 1.006 (game.exe), otherwise Yuri's Revenge 1.001 (gamemd.exe).
// Addresses the runtime touches directly go here.
#include <cstdint>

namespace gb {
#ifdef RA2_CLASSIC
constexpr const char* kExe = "game.exe";
constexpr const char* kVer = "1.006";
constexpr const char* kTitle = "Red Alert 2";
constexpr const char* kIni = "ra2.ini";            // its settings file (lower case: matched case-insensitively)
constexpr uint32_t kLogFn = 0x004068f0;            // the game's debug log (printf-style)
constexpr bool kArtHasIcons = true;                // the menu pages' art has the campaign emblems in it
constexpr uint32_t kPagePos = 0x00ac11c0;          // -> the point where it draws it
constexpr uint32_t kPageFn = 0x006f3930;           // draws a menu page's background (surface, rectangle, palette, shape)
constexpr uint32_t kPageFns[] = {kPageFn, 0x006f3bf0, 0x006f3cd0};           // that and the score pages of missions, of skirmishes
constexpr uint32_t kPageMoreFns[] = {0x006f3a60, 0x006f3ac0, 0x006f3b20};    // panel parts drawn over it (map frame, ...)
constexpr uint32_t kBattlePageFn = 0x006f4620;     // draws the background of the menus opened in a battle
constexpr uint32_t kThemeAI = 0x006e7cd0;          // ThemeClass::AI: picks the next song when the current one stops
constexpr uint32_t kSoundPaused = 0x00a7101c;      // set while the game holds all sound (radar videos, lost focus)
#else
constexpr const char* kExe = "gamemd.exe";
constexpr const char* kVer = "1.001";
constexpr const char* kTitle = "Yuri's Revenge";
constexpr const char* kIni = "ra2md.ini";
constexpr uint32_t kLogFn = 0x004068e0;
constexpr bool kArtHasIcons = false;
constexpr uint32_t kPagePos = 0x00b0fc1c;
constexpr uint32_t kPageFn = 0x0072e730;
constexpr uint32_t kPageFns[] = {kPageFn, 0x0072e9f0, 0x0072ead0};
constexpr uint32_t kPageMoreFns[] = {0x0072e860, 0x0072e8c0, 0x0072e920};
constexpr uint32_t kBattlePageFn = 0x0072f540;
constexpr uint32_t kThemeAI = 0x007209d0;
constexpr uint32_t kSoundPaused = 0x00abf35c;
#endif
}
