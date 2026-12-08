// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/views/frame/agent_viewport_frame.h"

#include "chrome/browser/ui/views/frame/agent_viewport_frame_geometry.h"
#include "third_party/skia/include/core/SkColor.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/compositor/layer.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/font_list.h"
#include "ui/gfx/geometry/rect_f.h"
#include "ui/views/accessibility/view_accessibility.h"

AgentViewportFrame::AgentViewportFrame() {
  SetPaintToLayer();
  layer()->SetFillsBoundsOpaquely(false);
  SetCanProcessEventsWithinSubtree(false);
  SetVisible(false);
  GetViewAccessibility().SetIsIgnored(true);
}

AgentViewportFrame::~AgentViewportFrame() = default;

void AgentViewportFrame::Update(const gfx::Rect& viewport,
                                const std::u16string& label) {
  viewport_ = viewport;
  label_ = label;
  SetVisible(!viewport.IsEmpty());
  SchedulePaint();
}

void AgentViewportFrame::OnPaint(gfx::Canvas* canvas) {
  // Shade only the unused native content area. Do not change WebContents'
  // background, size, emulation parameters or compositor surface.
  canvas->Save();
  canvas->ClipRect(viewport_, SkClipOp::kDifference);
  canvas->FillRect(GetLocalBounds(), SkColorSetRGB(0xDF, 0xE5, 0xEC));
  canvas->Restore();

  gfx::Rect border = viewport_;
  border.Inset(1);
  canvas->DrawRect(gfx::RectF(border), SkColorSetRGB(0x25, 0x63, 0xEB));

  const gfx::FontList font;
  const gfx::Rect badge = AgentViewportLabelBounds(
      GetLocalBounds(), viewport_,
      gfx::Size(gfx::Canvas::GetStringWidth(label_, font) + 16,
                font.GetHeight() + 10));
  canvas->FillRect(badge, SkColorSetRGB(0x1E, 0x29, 0x3B));
  gfx::Rect text = badge;
  text.Inset(gfx::Insets::VH(5, 8));
  canvas->DrawStringRectWithFlags(
      label_, font, SK_ColorWHITE, text,
      gfx::Canvas::TEXT_ALIGN_LEFT | gfx::Canvas::NO_SUBPIXEL_RENDERING);
}

BEGIN_METADATA(AgentViewportFrame)
END_METADATA
