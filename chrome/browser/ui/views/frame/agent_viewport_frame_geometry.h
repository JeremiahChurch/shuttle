// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_GEOMETRY_H_
#define CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_GEOMETRY_H_

#include <algorithm>
#include <cmath>

#include "base/numerics/safe_conversions.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/geometry/size_conversions.h"

inline gfx::Size AgentViewportLogicalSize(const gfx::Size& override_size,
                                          const gfx::Size& native_size,
                                          float scale) {
  if (!std::isfinite(scale) || scale <= 0) {
    return {};
  }
  return gfx::Size(override_size.width() > 0
                       ? override_size.width()
                       : base::ClampRound(native_size.width() / scale),
                   override_size.height() > 0
                       ? override_size.height()
                       : base::ClampRound(native_size.height() / scale));
}

// The renderer keeps the emulated size even when attaching or resizing the
// window expands its native view. Anchor the override at that view's origin,
// then clip to both the native view and the browser's content area.
inline gfx::Rect AgentViewportFrameBounds(const gfx::Size& override_size,
                                          const gfx::Rect& content,
                                          const gfx::Rect& native_view,
                                          float scale = 1) {
  if ((override_size.width() == 0 && override_size.height() == 0 &&
       scale == 1) ||
      content.IsEmpty() || native_view.IsEmpty() || !std::isfinite(scale) ||
      scale <= 0) {
    return {};
  }
  const gfx::Size logical =
      AgentViewportLogicalSize(override_size, native_view.size(), scale);
  gfx::Rect viewport(native_view.origin(),
                     gfx::ScaleToRoundedSize(logical, scale));
  viewport.Intersect(native_view);
  viewport.Intersect(content);
  return viewport.IsEmpty() || viewport == content ? gfx::Rect() : viewport;
}

// Prefer unused space for the label. A very narrow gutter needs a small badge
// over the page instead; it is still chrome and cannot appear in page captures.
inline gfx::Rect AgentViewportLabelBounds(const gfx::Rect& content,
                                          const gfx::Rect& viewport,
                                          const gfx::Size& label_size) {
  constexpr int kGap = 6;
  gfx::Rect available = content;
  if (content.right() - viewport.right() >= label_size.width() + 2 * kGap) {
    available.set_x(viewport.right());
    available.set_width(content.right() - viewport.right());
  } else if (content.bottom() - viewport.bottom() >=
             label_size.height() + 2 * kGap) {
    available.set_y(viewport.bottom());
    available.set_height(content.bottom() - viewport.bottom());
  }
  available.Inset(kGap);
  available.set_size(
      gfx::Size(std::min(available.width(), label_size.width()),
                std::min(available.height(), label_size.height())));
  return available;
}

#endif  // CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_GEOMETRY_H_
