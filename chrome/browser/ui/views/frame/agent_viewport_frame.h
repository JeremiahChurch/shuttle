// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_H_
#define CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_H_

#include <string>

#include "ui/base/metadata/metadata_header_macros.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/views/view.h"

// Browser chrome above the native page, never part of the renderer's capture
// surface. It neither handles input nor participates in WebView layout.
class AgentViewportFrame : public views::View {
  METADATA_HEADER(AgentViewportFrame, views::View)

 public:
  AgentViewportFrame();
  ~AgentViewportFrame() override;

  void Update(const gfx::Rect& viewport, const std::u16string& label);

 private:
  void OnPaint(gfx::Canvas* canvas) override;

  gfx::Rect viewport_;
  std::u16string label_;
};

#endif  // CHROME_BROWSER_UI_VIEWS_FRAME_AGENT_VIEWPORT_FRAME_H_
