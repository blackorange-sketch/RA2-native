#pragma once
#include <cstdint>

namespace ddraw
{
// The primary surface changed (RGB565, pitch in bytes): show it. Called on the game thread.
void present(const uint16_t* pixels, int w, int h, int pitch);
uint64_t frames();
// The display mode the game set (the size of its window and "desktop"); 800x600 before any.
void mode(int& w, int& h);
// The pixels of one of the game's own surface objects, 16 bits each (nullptr: not found).
const uint16_t* pixelsOf(uint32_t gameSurface, int& w, int& h, int& pitch);
}
