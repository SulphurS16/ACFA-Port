// The menu cursor's picture, shared by the window implementations.
#pragma once
#include <vector>

#include "common/bytes.h"

namespace rt::gpu {

// n x n pixels, top row first, premultiplied ARGB (0xAARRGGBB); the hotspot is at about n / 32.
std::vector<u32> menu_cursor_image(int n);

}  // namespace rt::gpu
