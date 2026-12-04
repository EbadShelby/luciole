#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace luciole {
  inline constexpr std::array<int, 9> kGridIconSizes{32, 48, 64, 80, 96, 128, 160, 192, 256};
  inline constexpr int kDefaultGridIconSize = 96;
  inline constexpr std::array<int, 8> kRowIconSizes{16, 20, 24, 28, 32, 40, 48, 64};
  inline constexpr int kDefaultListIconSize = 32;
  inline constexpr int kMinSidebarWidth = 160;
  inline constexpr int kMaxSidebarWidth = 400;
  inline constexpr int kDefaultSidebarWidth = 206;
  // Items the Size column and preview count per folder before showing a partial total; 0 counts every item.
  inline constexpr std::array<int, 5> kFolderSizeLimits{10000, 100000, 1000000, 10000000, 0};
  inline constexpr int kDefaultFolderSizeLimit = 1000000;
  constexpr std::size_t folderSizeItemLimit(int setting) {
    return setting > 0 ? static_cast<std::size_t>(setting) : std::numeric_limits<std::size_t>::max();
  }
  // Items Disk Usage scans before showing a partial result; 0 scans every item. Each item stays in memory while
  // the view is open, so the default keeps a scan to a few hundred megabytes.
  inline constexpr std::array<int, 6> kDiskUsageLimits{10000, 100000, 1000000, 2000000, 10000000, 0};
  inline constexpr int kDefaultDiskUsageLimit = 2000000;
  constexpr std::size_t diskUsageItemLimit(int setting) { return folderSizeItemLimit(setting); }
  enum class ViewMode : std::uint8_t { List, Grid, Miller };
  enum class ViewDensity : std::uint8_t { Compact, Comfortable };
  enum class FilenameTruncation : std::uint8_t { Middle, End };
  enum class DateFormat : std::uint8_t { Iso, Friendly, Relative };
  enum class TimeFormat : std::uint8_t { Hour24, Hour12 };
  struct IconCaptions {
    bool size = false;
    bool type = false;
    bool modified = false;
    int count() const { return static_cast<int>(size) + static_cast<int>(type) + static_cast<int>(modified); }
    bool operator==(const IconCaptions&) const = default;
  };
  struct BrowsePresentation {
    ViewDensity density = ViewDensity::Compact;
    IconCaptions captions;
    bool showEmblems = true;
    bool selectionGutters = true; // Visible gaps between adjacent selected tiles.
    FilenameTruncation filenameTruncation = FilenameTruncation::Middle;
    DateFormat dateFormat = DateFormat::Iso;
    TimeFormat timeFormat = TimeFormat::Hour24;
    bool operator==(const BrowsePresentation&) const = default;
  };
  enum class ActivationMode : std::uint8_t { SingleClick, DoubleClick };
  enum class TypingMode : std::uint8_t { Search, Typeahead, Filter };
  enum class DropAction : std::uint8_t { Menu, Copy, Move };
  // Where a file picker opens when the requesting application suggests no folder.
  enum class ChooserStartFolder : std::uint8_t { Home, Last };
  // Which colors.toml table the palette comes from; Auto follows Noctalia's current mode.
  enum class ColorScheme : std::uint8_t { Auto, Dark, Light };
  // When the toolbar shows the File Operations button; Busy keeps it while a job runs or a failed one is listed.
  enum class OperationsButton : std::uint8_t { Always, Busy, Never };
  // Complete column allocations, including the gap after their contents. Zero
  // is the automatic Name width; metadata always has an explicit allocation.
  inline constexpr std::size_t kDetailsColumnCount = 10;
  using DetailsColumnWidths = std::array<int, kDetailsColumnCount + 1>;
  inline constexpr DetailsColumnWidths kDefaultDetailsColumnWidths{0, 152, 118, 156, 156, 156, 128, 128, 112, 260, 96};
  inline constexpr std::array<std::string_view, kDetailsColumnCount + 1> kDetailsColumnWidthKeys{
      "name_column_width",        "type_column_width",     "size_column_width",  "modified_column_width",
      "accessed_column_width",    "created_column_width",  "owner_column_width", "group_column_width",
      "permissions_column_width", "location_column_width", "items_column_width"
  };
  inline int minimumDetailsColumnWidth(std::size_t index) { return index == 0 ? 160 : 64; }
  inline int maximumDetailsColumnWidth(std::size_t index) { return index == 0 ? 16384 : 2048; }
  inline bool validDetailsColumnWidth(std::size_t index, int width) {
    return index < kDefaultDetailsColumnWidths.size()
        && ((index == 0 && width == 0)
            || (width >= minimumDetailsColumnWidth(index) && width <= maximumDetailsColumnWidth(index)));
  }
  struct DetailsColumnVisibility {
    bool type = true;
    bool size = true;
    bool modified = true;
    bool accessed = false, created = false, owner = false, group = false, permissions = false, location = false;
    bool items = false;
    bool operator==(const DetailsColumnVisibility&) const = default;
  };
  enum class DetailsColumn : std::uint8_t {
    Type,
    Size,
    Modified,
    Accessed,
    Created,
    Owner,
    Group,
    Permissions,
    Location,
    // How many items a folder directly holds; blank for files.
    Items
  };
  using DetailsColumnOrder = std::array<DetailsColumn, kDetailsColumnCount>;
  inline constexpr DetailsColumnOrder kDefaultDetailsColumnOrder{DetailsColumn::Type,     DetailsColumn::Size,
                                                                 DetailsColumn::Modified, DetailsColumn::Accessed,
                                                                 DetailsColumn::Created,  DetailsColumn::Owner,
                                                                 DetailsColumn::Group,    DetailsColumn::Permissions,
                                                                 DetailsColumn::Location, DetailsColumn::Items};
  inline bool validDetailsColumnOrder(DetailsColumnOrder order) {
    std::ranges::sort(order);
    return order == kDefaultDetailsColumnOrder;
  }
  inline constexpr std::array<std::string_view, kDetailsColumnCount> kDetailsColumnNames{
      "type", "size", "modified", "accessed", "created", "owner", "group", "permissions", "location", "items"
  };
  inline constexpr std::array<std::string_view, kDetailsColumnCount> kDetailsColumnLabelKeys{
      "common.type",  "common.size",  "common.modified",    "common.accessed", "common.created",
      "common.owner", "common.group", "common.permissions", "common.location", "common.items"
  };
  inline constexpr std::array<std::string_view, kDetailsColumnCount> kDetailsColumnGlyphs{
      "category", "scale", "pencil", "eye", "calendar-plus", "user", "users", "lock", "map-pin", "files"
  };
  inline std::string_view detailsColumnName(DetailsColumn column) {
    const auto index = static_cast<std::size_t>(column);
    return index < kDetailsColumnNames.size() ? kDetailsColumnNames[index] : std::string_view{};
  }
  inline std::string_view detailsColumnLabelKey(DetailsColumn column) {
    const auto index = static_cast<std::size_t>(column);
    return index < kDetailsColumnLabelKeys.size() ? kDetailsColumnLabelKeys[index] : std::string_view{};
  }
  constexpr std::string_view detailsColumnGlyph(DetailsColumn column) {
    const auto index = static_cast<std::size_t>(column);
    return index < kDetailsColumnGlyphs.size() ? kDetailsColumnGlyphs[index] : std::string_view{};
  }
  inline std::optional<DetailsColumn> detailsColumnFromName(std::string_view name) {
    for (const auto column : kDefaultDetailsColumnOrder) {
      if (detailsColumnName(column) == name) {
        return column;
      }
    }
    return std::nullopt;
  }
  inline bool& detailsColumnFlag(DetailsColumnVisibility& visibility, DetailsColumn column) {
    switch (column) {
    case DetailsColumn::Type:
      return visibility.type;
    case DetailsColumn::Size:
      return visibility.size;
    case DetailsColumn::Modified:
      return visibility.modified;
    case DetailsColumn::Accessed:
      return visibility.accessed;
    case DetailsColumn::Created:
      return visibility.created;
    case DetailsColumn::Owner:
      return visibility.owner;
    case DetailsColumn::Group:
      return visibility.group;
    case DetailsColumn::Permissions:
      return visibility.permissions;
    case DetailsColumn::Location:
      return visibility.location;
    case DetailsColumn::Items:
      return visibility.items;
    }
    std::unreachable();
  }
  inline bool detailsColumnVisible(DetailsColumnVisibility visibility, DetailsColumn column) {
    return detailsColumnFlag(visibility, column);
  }
  inline DetailsColumnVisibility allDetailsColumns() {
    DetailsColumnVisibility result;
    for (const auto column : kDefaultDetailsColumnOrder) {
      detailsColumnFlag(result, column) = true;
    }
    return result;
  }
  inline std::optional<DetailsColumnOrder>
  moveDetailsColumn(DetailsColumnOrder order, DetailsColumn column, int direction, DetailsColumnVisibility visible) {
    if (!validDetailsColumnOrder(order)
        || (direction != -1 && direction != 1)
        || !detailsColumnVisible(visible, column)) {
      return std::nullopt;
    }
    auto* const found = std::ranges::find(order, column);
    if (found == order.end()) {
      return std::nullopt;
    }
    const auto source = found - order.begin();
    for (auto target = source + direction; target >= 0 && target < static_cast<std::ptrdiff_t>(order.size());
         target += direction) {
      if (detailsColumnVisible(visible, order[static_cast<std::size_t>(target)])) {
        std::swap(order[static_cast<std::size_t>(source)], order[static_cast<std::size_t>(target)]);
        return order;
      }
    }
    return std::nullopt;
  }
  inline std::optional<DetailsColumnOrder>
  insertDetailsColumnBefore(DetailsColumnOrder order, DetailsColumn column, std::optional<DetailsColumn> before) {
    if (!validDetailsColumnOrder(order)
        || !std::ranges::contains(order, column)
        || (before && !std::ranges::contains(order, *before))) {
      return std::nullopt;
    }
    if (before == column) {
      return order;
    }
    DetailsColumnOrder result{};
    std::size_t index = 0;
    for (const auto candidate : order) {
      if (candidate == column) {
        continue;
      }
      if (before == candidate) {
        result[index++] = column;
      }
      result[index++] = candidate;
    }
    if (!before) {
      result[index] = column;
    }
    return result;
  }
  enum class SortField : std::uint8_t {
    Name,
    Size,
    Modified,
    Type,
    Accessed,
    Created,
    Owner,
    Group,
    Permissions,
    Location,
    Items
  };
  enum class Grouping : std::uint8_t { None, Type, Modified };
  inline constexpr std::array<SortField, kDetailsColumnCount> kColumnSortFields{
      SortField::Type,  SortField::Size,  SortField::Modified,    SortField::Accessed, SortField::Created,
      SortField::Owner, SortField::Group, SortField::Permissions, SortField::Location, SortField::Items
  };
  inline SortField detailsColumnSort(DetailsColumn column) {
    return kColumnSortFields[static_cast<std::size_t>(column)];
  }
  inline std::string_view sortFieldLabelKey(SortField field) {
    if (field == SortField::Name) {
      return "common.name";
    }
    const auto* const found = std::ranges::find(kColumnSortFields, field);
    return found == kColumnSortFields.end() ? "common.unknown"
                                            : kDetailsColumnLabelKeys[found - kColumnSortFields.begin()];
  }
  constexpr std::string_view sortFieldGlyph(SortField field) {
    if (field == SortField::Name) {
      return "text-caption";
    }
    const auto* const found = std::ranges::find(kColumnSortFields, field);
    return found == kColumnSortFields.end() ? std::string_view{}
                                            : kDetailsColumnGlyphs[found - kColumnSortFields.begin()];
  }
  struct SortOptions {
    SortField field = SortField::Name;
    bool descending = false;
    bool directoriesFirst = true;
    bool hiddenLast = false;
    Grouping grouping = Grouping::None;
    bool operator==(const SortOptions&) const = default;
  };

  // A folder's own sort and view mode; an unset field follows the global default. The mode is List or Grid:
  // column view is a window-wide mode.
  struct FolderView {
    std::optional<SortOptions> sort;
    std::optional<ViewMode> mode;
    bool empty() const { return !sort && !mode; }
    bool operator==(const FolderView&) const = default;
  };

  struct FilterOptions {
    bool showHidden = false;
    std::string text; // Literal substring of the display name, folded and normalized.
    bool showBackups = true;
    bool operator==(const FilterOptions&) const = default;
  };
} // namespace luciole
