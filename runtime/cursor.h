#pragma once
// The game's own mouse cursors (data\cursors\*.ani / *.cur, as on Windows): LoadCursorFromFileA / SetCursor keep them,
// the HUD draws the current one over the picture (as rectangles of equal colour: no texture needed in either renderer).
#include <cstdint>
#include <string>
#include <vector>

namespace cursor
{
uint32_t load(const std::string& winPath);   // a handle (also for a file that could not be read: drawn as the plain arrow)
uint32_t set(uint32_t handle);               // SetCursor: returns the previous one
void noteBig(const std::string& hostPath);   // a .big archive the game opened (cursors may live inside)

struct Run { int16_t x, y, w, h; uint8_t r, g, b, a; };
enum State { kNone, kHidden, kPicture };
// kNone: no game cursor (draw the plain arrow); kHidden: the game hid it (SetCursor(NULL)); kPicture: runs in cursor pixels,
// hot spot (hx, hy) inside the w x h picture
State current(std::vector<Run>& runs, int& hx, int& hy, int& w, int& h);
}
