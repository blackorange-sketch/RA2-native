#pragma once
#include <cstdint>

namespace ddraw
{
// The primary surface changed (RGB565, pitch in bytes): show it. Called on the game thread.
void present(const uint16_t* pixels, int w, int h, int pitch);
uint64_t frames();
}
