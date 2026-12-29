#pragma once

// Integer rectangle in framebuffer pixels (top-left origin, y down).
struct Recti {
  int x = 0, y = 0, w = 0, h = 0;
  bool operator==(const Recti&) const = default;
};
