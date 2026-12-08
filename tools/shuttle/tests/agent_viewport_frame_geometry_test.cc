// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Standalone unit test. See docs/AGENT-VIEWPORT-FRAME.md for the compile
// command.
#include "chrome/browser/ui/views/frame/agent_viewport_frame_geometry.h"

#include <cstdio>
#include <limits>

int main() {
  int failures = 0;
  int checks = 0;
  auto expect = [&failures, &checks](bool condition, const char* message) {
    ++checks;
    if (!condition) {
      std::fprintf(stderr, "FAIL: %s\n", message);
      ++failures;
    }
  };
  const gfx::Rect area(2000, 1000);
  const gfx::Size requested(1113, 900);
  expect(AgentViewportFrameBounds(gfx::Size(2000, 1000), area, area).IsEmpty(),
         "an equal override has no unused area to frame");
  expect(AgentViewportFrameBounds(requested, area, area, 0.5f) ==
             gfx::Rect(557, 450),
         "a scaled metrics override frames the painted page");
  expect(AgentViewportFrameBounds(requested, area, area, 2).IsEmpty(),
         "a scaled page filling the area has no frame");
  expect(AgentViewportFrameBounds(gfx::Size(1113, 0), area, area) ==
             gfx::Rect(1113, 1000),
         "a width-only metrics override follows the native height");
  expect(AgentViewportFrameBounds(gfx::Size(0, 900), area, area, 0.5f) ==
             gfx::Rect(2000, 450),
         "a scaled height-only override follows the native width");
  expect(AgentViewportFrameBounds({}, area, area, 0.5f).IsEmpty(),
         "scale alone compensates unspecified dimensions to fill the view");
  expect(AgentViewportLogicalSize(gfx::Size(0, 900), area.size(), 0.5f) ==
             gfx::Size(4000, 900),
         "the label shows logical dimensions before the paint scale");
  expect(AgentViewportFrameBounds(requested, area, area, 0).IsEmpty(),
         "invalid zero scale does not produce a frame");
  expect(AgentViewportFrameBounds(requested, area, area,
                                  std::numeric_limits<float>::infinity())
             .IsEmpty(),
         "invalid infinite scale does not produce a frame");
  expect(AgentViewportFrameBounds({}, area, gfx::Rect(requested)).IsEmpty(),
         "a smaller native view without an override has no frame");
  expect(
      AgentViewportFrameBounds(requested, {}, gfx::Rect(requested)).IsEmpty(),
      "an unlaid-out content area has no frame");
  expect(AgentViewportFrameBounds(requested, area, {}).IsEmpty(),
         "a crashed or absent native view has no frame");
  expect(
      AgentViewportFrameBounds(requested, area, area) == gfx::Rect(requested),
      "window resize preserves the frame when the native view expands");
  expect(AgentViewportFrameBounds(gfx::Size(2500, 1500), area,
                                  gfx::Rect(2500, 1500))
             .IsEmpty(),
         "a larger override filling the content area has no frame");
  expect(AgentViewportFrameBounds(requested, area, gfx::Rect(requested)) ==
             gfx::Rect(requested),
         "the reported narrow-page case frames the actual page bounds");
  expect(
      AgentViewportFrameBounds(gfx::Size(1113, 1200), area,
                               gfx::Rect(1113, 1200)) == gfx::Rect(1113, 1000),
      "a width-only gutter still shows a frame when height is clipped");
  expect(AgentViewportFrameBounds(gfx::Size(2500, 900), area,
                                  gfx::Rect(2500, 900)) == gfx::Rect(2000, 900),
         "a height-only gutter still shows a frame when width is clipped");
  expect(
      AgentViewportFrameBounds(requested, area, gfx::Rect(10, 20, 800, 600)) ==
          gfx::Rect(10, 20, 800, 600),
      "offset native bounds are preserved");
  expect(AgentViewportFrameBounds(requested, area,
                                  gfx::Rect(-10, -20, 800, 600)) ==
             gfx::Rect(790, 580),
         "negative native origins are clipped to the content area");
  expect(
      AgentViewportFrameBounds(requested, area, gfx::Rect(2100, 1100, 800, 600))
          .IsEmpty(),
      "an offscreen native view does not shade the entire content area");
  const gfx::Size badge(350, 28);
  expect(AgentViewportLabelBounds(area, gfx::Rect(requested), badge) ==
             gfx::Rect(1119, 6, 350, 28),
         "a wide right gutter holds the label");
  expect(AgentViewportLabelBounds(area, gfx::Rect(1999, 900), badge) ==
             gfx::Rect(6, 906, 350, 28),
         "a bottom gutter holds the label when the right gutter is too thin");
  expect(AgentViewportLabelBounds(area, gfx::Rect(1999, 999), badge) ==
             gfx::Rect(6, 6, 350, 28),
         "a narrow gutter uses a chrome badge over the page");
  expect(AgentViewportLabelBounds(gfx::Rect(100, 20), gfx::Rect(90, 20),
                                  badge) == gfx::Rect(6, 6, 88, 8),
         "tiny content areas clip the badge");
  std::printf("%s: %d viewport frame geometry checks\n",
              failures ? "FAIL" : "PASS", checks);
  return failures ? 1 : 0;
}
