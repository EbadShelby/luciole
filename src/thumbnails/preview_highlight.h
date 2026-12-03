#pragma once

#include <cstddef>
#include <gio/gio.h>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  struct PreviewHighlightSpan {
    std::size_t begin, end; // UTF-8 byte offsets in the displayed excerpt.
    unsigned color;         // ANSI foreground index (0 through 7).
  };

  // Worker-only. Empty when the optional helper supplies no colors for the excerpt.
  std::vector<PreviewHighlightSpan>
  highlightPreview(std::string_view text, const std::string& filename, GCancellable* cancellable);
} // namespace luciole
