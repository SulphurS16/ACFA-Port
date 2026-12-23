#include "runtime/gpu/menu_cursor.h"

#include <algorithm>

namespace rt::gpu {

// Drawn in the style of the game's interface (pale blue-white arrow, dark blue outline).
std::vector<u32> menu_cursor_image(int n) {
  // The arrow outline in a 32-unit box (tip at the top left), scaled to n pixels.
  static const float kShape[][2] = {{1, 1}, {1, 23}, {6.5f, 18}, {10.5f, 27}, {14.5f, 25.5f}, {10.5f, 16.5f}, {18, 16.5f}};
  constexpr int kPoints = int(sizeof kShape / sizeof kShape[0]);
  auto inside = [&](float x, float y) {  // even-odd rule
    bool in = false;
    for (int i = 0, j = kPoints - 1; i < kPoints; j = i++) {
      float xi = kShape[i][0], yi = kShape[i][1], xj = kShape[j][0], yj = kShape[j][1];
      if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
    }
    return in;
  };
  std::vector<u32> px(size_t(n) * size_t(n));
  const float unit = 32.0f / float(n), edge = 1.6f;  // outline width in box units
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      int fill = 0, line = 0;  // 4x4 samples: fill (inside the arrow shrunk by the outline) and outline
      for (int sy = 0; sy < 4; ++sy)
        for (int sx = 0; sx < 4; ++sx) {
          float fx = (float(x) + (float(sx) + 0.5f) / 4) * unit, fy = (float(y) + (float(sy) + 0.5f) / 4) * unit;
          if (!inside(fx, fy)) continue;
          bool core = inside(fx - edge, fy) && inside(fx + edge, fy) && inside(fx, fy - edge) && inside(fx, fy + edge);
          ++(core ? fill : line);
        }
      float a = float(fill + line) / 16.0f;
      if (a <= 0) {
        px[y * n + x] = 0;
        continue;
      }
      // fill: pale blue-white, a little darker toward the tail; outline: dark blue
      float t = std::min(1.0f, float(y) / float(n));
      float fr = 232 - 30 * t, fg = 240 - 24 * t, fb = 250 - 10 * t;
      float k = float(fill) / float(fill + line);
      float r = fr * k + 22 * (1 - k), g = fg * k + 34 * (1 - k), b = fb * k + 52 * (1 - k);
      u32 A = u32(a * 255 + 0.5f);
      auto pm = [&](float c) { return u32(c * a + 0.5f); };  // premultiplied
      px[y * n + x] = (A << 24) | (pm(r) << 16) | (pm(g) << 8) | pm(b);
    }
  return px;
}

}  // namespace rt::gpu
