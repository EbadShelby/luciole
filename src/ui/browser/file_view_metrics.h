#pragma once

#include "model/directory_options.h"
#include "render/core/renderer.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>

namespace luciole {
  inline float treePrefixWidth(std::size_t depth, float nameWidth, float iconSize) {
    return std::min(static_cast<float>(depth) * 16.0F, std::max(0.0F, nameWidth - iconSize - 80.0F)) + 20.0F;
  }
  // Horizontal content inset of a file list or Column view column. It replaces the pane or column side padding,
  // so that space belongs to the list and starts area selection.
  inline float fileListInset(bool miller) { return miller ? 4.0F : 8.0F; }
  struct FileViewMetrics {
    float inset, iconSize, nameTop, captionTop, parentTop, height, minWidth, gap;
    float captionHeight, parentHeight;
  };

  struct GridTextMetrics {
    float nameHeight = 40.0F;
    float captionHeight = 18.0F;
    float parentHeight = 20.0F;
  };

  // Shared by cell layout, viewport allocation and pointer hit testing.
  inline FileViewMetrics
  gridMetrics(float iconSize, BrowsePresentation presentation, bool context, GridTextMetrics text = {}) {
    const bool comfortable = presentation.density == ViewDensity::Comfortable;
    const float inset = comfortable ? 12.0F : 4.0F;
    const float nameTop = inset + iconSize + (comfortable ? 8.0F : 2.0F);
    const float captionTop = nameTop + text.nameHeight;
    const float parentTop = captionTop + text.captionHeight * presentation.captions.count();
    return {
        inset,
        iconSize,
        nameTop,
        captionTop,
        parentTop,
        parentTop + (context ? text.parentHeight : 0.0F) + (comfortable ? 8.0F : inset),
        std::max(comfortable ? 88.0F : 72.0F, iconSize + (comfortable ? 72.0F : 40.0F)),
        comfortable ? 8.0F : 2.0F,
        text.captionHeight,
        text.parentHeight
    };
  }

  inline FileViewMetrics
  gridMetrics(Renderer& renderer, float iconSize, BrowsePresentation presentation, bool context) {
    const auto name = renderer.measureText("M\nM", Style::fontSizeBody, {}, 0.0F, 2);
    const float captionHeight = renderer.fontRowExtent(Style::fontSizeCaption);
    return gridMetrics(
        iconSize, presentation, context,
        {.nameHeight = std::max(40.0F, std::ceil(name.bottom - name.top)),
         .captionHeight = std::max(18.0F, captionHeight),
         .parentHeight = std::max(20.0F, captionHeight)}
    );
  }
  // A millerIconSize of 0 keeps the density's Column view size.
  inline float millerRowIconSize(BrowsePresentation presentation, int millerIconSize) {
    if (millerIconSize > 0) {
      return static_cast<float>(millerIconSize);
    }
    return presentation.density == ViewDensity::Comfortable ? 28.0F : 20.0F;
  }
  // A listIconSize of 0 keeps the default size.
  inline float fileRowIconSize(int listIconSize) {
    return static_cast<float>(listIconSize > 0 ? listIconSize : kDefaultListIconSize);
  }
  inline float fileRowHeight(BrowsePresentation presentation, bool context, float iconSize) {
    return iconSize + (presentation.density == ViewDensity::Comfortable ? 16.0F : 8.0F) + (context ? 16.0F : 0.0F);
  }
} // namespace luciole
