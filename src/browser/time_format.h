#pragma once

#include "model/directory_options.h"

#include <cstdint>
#include <optional>
#include <string>

namespace luciole {
  // Exact ISO date and local clock (for tooltips, properties, preview, and conflict dialogs).
  std::string formatExactTimestamp(
      std::optional<std::uint64_t> seconds, TimeFormat timeFormat = TimeFormat::Hour24, bool includeSeconds = false
  );

  // Full timestamp for file lists and archives, following date and clock preferences.
  std::string formatFileTimestamp(
      std::optional<std::uint64_t> seconds, DateFormat dateFormat = DateFormat::Iso,
      TimeFormat timeFormat = TimeFormat::Hour24, std::optional<std::int64_t> now = std::nullopt
  );

  // Compact date or relative age for narrow surfaces such as Grid view captions.
  std::string formatCompactDate(
      std::optional<std::uint64_t> seconds, DateFormat dateFormat = DateFormat::Iso,
      std::optional<std::int64_t> now = std::nullopt
  );
} // namespace luciole
