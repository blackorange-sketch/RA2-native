#pragma once
#include <cstdint>
#include <vector>

// Wide menus. The game draws its menu pages at 800x600: a page of 632x568 at the left, a status bar under it and the
// button panel (168 wide) at the right. This rebuilds the picture at the shape of the screen: the panel moves to the
// right edge, the page's background is spread over the free space ("panorama": natural in the middle, wider towards
// the sides) and the page's controls stay as they are, in the middle. Movies and battles are left alone.
namespace shellwide
{
struct Rect { int x, y, w, h; };
// width of the rebuilt picture at a height of 600 (up to 800: off)
void setWidth(int w);
// the game has drawn a page's background and frame (before its controls) into this picture, their corner at (ax, ay).
// Yuri's Revenge has 800x600 pictures for its menus; Red Alert 2 has them in the middle of a picture as large as its
// battles, with the art at the top and the controls in the middle: both are put together again here
void pageDrawn(const uint16_t* px, int w, int h, int pitch, int ax, int ay, bool more = false);   // more: parts added to the page just drawn
// the same for the menus opened in a battle: they have the battle's size, the page's art (made for 1024x768) at the left
// and the side bar at the right; on wider screens the space between stays black. The art is spread over it
void battlePageDrawn(const uint16_t* px, int w, int h, int pitch);
// the picture to show instead of the game's (nullptr: show the game's own); valid until the next call
const uint16_t* compose(const uint16_t* px, int w, int h, int pitch, int& outW, int& outH, int& outPitch);
// a point of the shown picture -> the game's picture (unchanged while the menu is not rebuilt)
void toGame(int& x, int& y);
}
// the visible controls of the menu page in front, on the screen: buttons / everything else (user32_wm.cpp)
namespace rt { void shellControls(std::vector<shellwide::Rect>& buttons, std::vector<shellwide::Rect>& others); }
namespace rt { std::vector<shellwide::Rect> shellPopups(); }   // visible dialogs smaller than the menu (user32_wm.cpp)
