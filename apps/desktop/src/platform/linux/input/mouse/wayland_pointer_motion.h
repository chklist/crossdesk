#ifndef CROSSDESK_WAYLAND_POINTER_MOTION_H_
#define CROSSDESK_WAYLAND_POINTER_MOTION_H_

#include <algorithm>

namespace crossdesk {

// Absolute motion on older Mutter uses stream pixels, but the portal checks
// logical bounds. Relative motion always uses logical coordinates.
struct WaylandPointerPosition {
  double x = 0;
  double y = 0;

  static WaylandPointerPosition FromNormalized(double x, double y, int width,
                                               int height, double scale) {
    auto logical_coordinate = [scale](double normalized, int extent) {
      return std::clamp(normalized * extent, 0.0,
                        std::max(0.0, extent - 1.0 / scale));
    };
    return {logical_coordinate(x, width), logical_coordinate(y, height)};
  }

  template <typename Absolute, typename Relative>
  bool Send(int width, int height, double scale,
            const WaylandPointerPosition* previous, bool require_absolute,
            bool dragging, Absolute absolute, Relative relative) const {
    const double pixel_x = x * scale;
    const double pixel_y = y * scale;
    const bool outside = pixel_x >= width || pixel_y >= height;
    const bool stationary = previous && previous->x == x && previous->y == y;
    if (stationary && !require_absolute) return true;
    if (outside && previous && (!require_absolute || dragging)) {
      // Avoid jumping back to the anchor during continuous motion and drags.
      return stationary || relative(x - previous->x, y - previous->y);
    }

    // Start a new click from the closest legal pixel, then move to the edge.
    const double anchor_x = pixel_x >= width ? width - 1.0 : pixel_x;
    const double anchor_y = pixel_y >= height ? height - 1.0 : pixel_y;
    if (!absolute(anchor_x, anchor_y)) {
      // Some portals reject even the anchor. Retain the edge-click fallback
      // only when the previous position is still known.
      if (!previous || (require_absolute && !outside)) return false;
      return stationary || relative(x - previous->x, y - previous->y);
    }
    return !outside || relative((pixel_x - anchor_x) / scale,
                                (pixel_y - anchor_y) / scale);
  }
};

}  // namespace crossdesk
#endif
