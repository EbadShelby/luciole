#include "ui/controls/disk_usage_layout.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace {
  constexpr float kTwoPi = 2.0F * std::numbers::pi_v<float>;
  constexpr std::uint8_t kSlotCount = luciole::kDiskUsageSlotCount;
  // Top-level tiles are 3px apart, nested ones 2px; the chart background between them is the only edge.
  constexpr float kTileGap = 3.0F;
  constexpr float kNestedTileGap = 2.0F;
  constexpr float kHeaderStripHeight = 22.0F;
  constexpr float kMinNestedParentWidth = 72.0F;
  constexpr float kMinNestedParentHeight = 56.0F;
  constexpr float kMinSubtileSide = 6.0F;
  constexpr float kMinNestedSubtileSide = 14.0F;
  constexpr float kOtherThreshold = 0.005F;
  constexpr float kRingGap = 1.5F;
  constexpr float kMinSectorArc = 5.0F;
  constexpr float kMinSectorAngle = 0.012F;

  struct LayoutItem {
    std::uint32_t nodeIndex = 0;
    double value = 0.0;
    std::uint64_t bytes = 0;
    std::uint8_t colorSlot = 0;
    bool aggregated = false;
    std::uint32_t aggregatedCount = 0;
  };

  float worstAspect(std::span<const double> areas, float shortSide) {
    if (areas.empty() || shortSide <= 0.0F) {
      return std::numeric_limits<float>::infinity();
    }
    double sum = 0.0;
    double minArea = areas.front();
    double maxArea = areas.front();
    for (double a : areas) {
      sum += a;
      minArea = std::min(minArea, a);
      maxArea = std::max(maxArea, a);
    }
    if (sum <= 0.0 || minArea <= 0.0) {
      return std::numeric_limits<float>::infinity();
    }
    const double s2 = static_cast<double>(shortSide) * static_cast<double>(shortSide);
    const double sum2 = sum * sum;
    return static_cast<float>(std::max((s2 * maxArea) / sum2, sum2 / (s2 * minArea)));
  }

  void squarifyInto(
      const luciole::DiskUsageTree& tree, std::vector<LayoutItem> items, float x, float y, float w, float h,
      std::uint8_t depth, std::uint8_t maxDepth, std::vector<luciole::TreemapRect>& out
  ) {
    if (items.empty() || w <= 0.0F || h <= 0.0F) {
      return;
    }
    double totalValue = 0.0;
    for (const auto& item : items) {
      totalValue += item.value;
    }
    if (totalValue <= 0.0) {
      return;
    }

    const double totalArea = static_cast<double>(w) * static_cast<double>(h);
    std::vector<double> scaledAreas;
    scaledAreas.reserve(items.size());
    for (const auto& item : items) {
      scaledAreas.push_back((item.value / totalValue) * totalArea);
    }

    float rx = x;
    float ry = y;
    float rw = w;
    float rh = h;
    std::size_t index = 0;

    while (index < items.size() && rw > 0.0F && rh > 0.0F) {
      const float shortSide = std::min(rw, rh);
      std::size_t rowEnd = index + 1;
      double rowSum = scaledAreas[index];
      float bestWorst = worstAspect(std::span<const double>(scaledAreas).subspan(index, 1), shortSide);

      while (rowEnd < items.size()) {
        const float candidate =
            worstAspect(std::span<const double>(scaledAreas).subspan(index, rowEnd - index + 1), shortSide);
        if (candidate <= bestWorst) {
          bestWorst = candidate;
          rowSum += scaledAreas[rowEnd];
          ++rowEnd;
        } else {
          break;
        }
      }

      const bool horizontalStrip = rw >= rh;
      const float stripThickness =
          shortSide > 0.0F ? static_cast<float>(rowSum / static_cast<double>(shortSide)) : 0.0F;
      float cursor = horizontalStrip ? ry : rx;

      for (std::size_t i = index; i < rowEnd; ++i) {
        const float frac = rowSum > 0.0 ? static_cast<float>(scaledAreas[i] / rowSum) : 0.0F;
        float tx = 0.0F;
        float ty = 0.0F;
        float tw = 0.0F;
        float th = 0.0F;
        if (horizontalStrip) {
          tx = rx;
          ty = cursor;
          tw = std::min(stripThickness, rw);
          th = frac * rh;
          cursor += th;
        } else {
          tx = cursor;
          ty = ry;
          tw = frac * rw;
          th = std::min(stripThickness, rh);
          cursor += tw;
        }

        const float inset = (depth == 0 ? kTileGap : kNestedTileGap) * 0.5F;
        const float ix = tx + inset;
        const float iy = ty + inset;
        const float iw = tw - inset * 2.0F;
        const float ih = th - inset * 2.0F;
        const float minSide = depth == 0 ? kMinSubtileSide : kMinNestedSubtileSide;
        if (iw >= minSide && ih >= minSide) {
          const auto& item = items[i];
          const std::size_t emitted = out.size();
          out.push_back(
              {.nodeIndex = item.nodeIndex,
               .x = ix,
               .y = iy,
               .width = iw,
               .height = ih,
               .depth = depth,
               .colorSlot = item.colorSlot,
               .aggregated = item.aggregated,
               .bytes = item.bytes,
               .aggregatedCount = item.aggregatedCount}
          );

          if (!item.aggregated && depth + 1 < maxDepth && iw >= kMinNestedParentWidth && ih >= kMinNestedParentHeight) {
            const auto& node = tree.nodes[item.nodeIndex];
            const auto nested = tree.childrenOf(item.nodeIndex);
            if (!nested.empty()) {
              std::vector<LayoutItem> childItems;
              std::uint64_t otherBytes = 0;
              std::uint32_t otherCount = 0;
              std::uint32_t firstOther = 0;
              const auto parentBytes = static_cast<double>(node.bytes);
              for (const auto childIdx : nested) {
                const auto& child = tree.nodes[childIdx];
                if (child.bytes == 0) {
                  continue;
                }
                if (parentBytes > 0.0
                    && static_cast<double>(child.bytes) / parentBytes < kOtherThreshold
                    && childItems.size() >= 6) {
                  if (otherCount == 0) {
                    firstOther = childIdx;
                  }
                  otherBytes += child.bytes;
                  ++otherCount;
                } else {
                  childItems.push_back(
                      {.nodeIndex = childIdx,
                       .value = static_cast<double>(child.bytes),
                       .bytes = child.bytes,
                       .colorSlot = item.colorSlot}
                  );
                }
              }
              if (otherCount > 0 && otherBytes > 0) {
                childItems.push_back(
                    {.nodeIndex = firstOther,
                     .value = static_cast<double>(otherBytes),
                     .bytes = otherBytes,
                     .colorSlot = item.colorSlot,
                     .aggregated = true,
                     .aggregatedCount = otherCount}
                );
              }
              const float innerPad = 3.0F;
              const float innerW = iw - innerPad * 2.0F;
              const float innerH = ih - kHeaderStripHeight - innerPad;
              if (!childItems.empty() && innerW >= kMinSubtileSide * 2.0F && innerH >= kMinSubtileSide * 2.0F) {
                squarifyInto(
                    tree, std::move(childItems), ix + innerPad, iy + kHeaderStripHeight, innerW, innerH,
                    static_cast<std::uint8_t>(depth + 1), maxDepth, out
                );
                out[emitted].container = out.size() > emitted + 1;
              }
            }
          }
        }
      }

      if (horizontalStrip) {
        rx += stripThickness;
        rw = std::max(0.0F, rw - stripThickness);
      } else {
        ry += stripThickness;
        rh = std::max(0.0F, rh - stripThickness);
      }
      index = rowEnd;
    }
  }

  void buildSunburstRing(
      const luciole::DiskUsageTree& tree, std::uint32_t parentIndex, float startAngle, float sweepAngle,
      std::uint8_t depth, std::uint8_t maxDepth, std::uint8_t inheritedSlot, std::uint8_t& maxSeenDepth,
      std::vector<luciole::SunburstSector>& out
  ) {
    if (depth >= maxDepth || parentIndex >= tree.nodes.size() || sweepAngle < kMinSectorAngle) {
      return;
    }
    const auto& parent = tree.nodes[parentIndex];
    const auto children = tree.childrenOf(parentIndex);
    if (children.empty()) {
      return;
    }
    std::uint64_t childrenTotal = 0;
    for (const auto child : children) {
      childrenTotal += tree.nodes[child].bytes;
    }
    if (childrenTotal == 0) {
      return;
    }
    const auto denom = static_cast<double>(std::max(parent.bytes, childrenTotal));

    float angle = startAngle;
    for (std::uint32_t i = 0; i < children.size(); ++i) {
      const auto childIdx = children[i];
      const auto& child = tree.nodes[childIdx];
      if (child.bytes == 0) {
        continue;
      }
      const auto childSweep = static_cast<float>((static_cast<double>(child.bytes) / denom) * sweepAngle);
      if (childSweep < kMinSectorAngle) {
        angle += childSweep;
        continue;
      }
      const std::uint8_t slot = depth == 0 ? static_cast<std::uint8_t>(i % kSlotCount) : inheritedSlot;
      maxSeenDepth = std::max(maxSeenDepth, depth);
      out.push_back(
          {.nodeIndex = childIdx,
           .startAngle = angle,
           .sweepAngle = childSweep,
           .innerRadius = 0.0F,
           .outerRadius = 0.0F,
           .depth = depth,
           .colorSlot = slot}
      );
      if (!tree.childrenOf(childIdx).empty() && depth + 1 < maxDepth) {
        buildSunburstRing(
            tree, childIdx, angle, childSweep, static_cast<std::uint8_t>(depth + 1), maxDepth, slot, maxSeenDepth, out
        );
      }
      angle += childSweep;
    }
  }
} // namespace

Color luciole::diskUsageSlotColor(const Palette& palette, std::uint8_t colorSlot, std::uint8_t depth) {
  const std::array<Color, kSlotCount> bases = {palette.primary, palette.secondary, palette.tertiary};
  const Color base = bases[colorSlot % kSlotCount];
  // Deeper levels step toward the slot's text color, so a branch stays one color family.
  const float step = static_cast<float>(std::min<std::uint8_t>(depth, 4)) * 0.07F;
  return step > 0.0F ? lerpColor(base, diskUsageSlotTextColor(palette, colorSlot), step) : base;
}

Color luciole::diskUsageSlotTextColor(const Palette& palette, std::uint8_t colorSlot) {
  const std::array<Color, kSlotCount> text = {palette.onPrimary, palette.onSecondary, palette.onTertiary};
  return text[colorSlot % kSlotCount];
}

Color luciole::diskUsageTileTextColor(const Palette& palette, std::uint8_t colorSlot, const Color& fill) {
  // WCAG contrast ratio. Comparing both candidates keeps the palette's own on-color whenever it reads at least as well,
  // instead of second-guessing it from a fixed luminance threshold.
  const float fillLuminance = relativeLuminance(fill);
  const auto contrast = [fillLuminance](const Color& text) {
    const float luminance = relativeLuminance(text);
    return (std::max(luminance, fillLuminance) + 0.05F) / (std::min(luminance, fillLuminance) + 0.05F);
  };
  const Color on = diskUsageSlotTextColor(palette, colorSlot);
  const Color accent = diskUsageSlotColor(palette, colorSlot, 0);
  return contrast(on) >= contrast(accent) ? on : accent;
}

std::vector<luciole::TreemapRect> luciole::computeTreemapLayout(
    const DiskUsageTree& tree, std::uint32_t rootIndex, float width, float height, std::uint8_t maxDepth
) {
  std::vector<TreemapRect> result;
  if (tree.nodes.empty() || rootIndex >= tree.nodes.size() || width <= 0.0F || height <= 0.0F || maxDepth == 0) {
    return result;
  }
  const auto& root = tree.nodes[rootIndex];
  const auto children = tree.childrenOf(rootIndex);
  if (children.empty()) {
    return result;
  }

  std::vector<LayoutItem> items;
  std::uint64_t otherBytes = 0;
  std::uint32_t otherCount = 0;
  std::uint32_t firstOther = 0;
  const auto rootBytes = static_cast<double>(root.bytes);

  for (std::uint32_t i = 0; i < children.size(); ++i) {
    const auto childIdx = children[i];
    const auto& child = tree.nodes[childIdx];
    if (child.bytes == 0) {
      continue;
    }
    if (rootBytes > 0.0 && static_cast<double>(child.bytes) / rootBytes < kOtherThreshold && items.size() >= 12) {
      if (otherCount == 0) {
        firstOther = childIdx;
      }
      otherBytes += child.bytes;
      ++otherCount;
    } else {
      items.push_back(
          {.nodeIndex = childIdx,
           .value = static_cast<double>(child.bytes),
           .bytes = child.bytes,
           .colorSlot = static_cast<std::uint8_t>(i % kSlotCount)}
      );
    }
  }
  if (otherCount > 0 && otherBytes > 0) {
    items.push_back(
        {.nodeIndex = firstOther,
         .value = static_cast<double>(otherBytes),
         .bytes = otherBytes,
         .colorSlot = static_cast<std::uint8_t>(items.size() % kSlotCount),
         .aggregated = true,
         .aggregatedCount = otherCount}
    );
  }

  squarifyInto(tree, std::move(items), 0.0F, 0.0F, width, height, 0, maxDepth, result);
  return result;
}

std::optional<std::size_t> luciole::hitTestTreemap(std::span<const TreemapRect> rects, float x, float y) {
  for (std::size_t i = rects.size(); i-- > 0;) {
    const auto& r = rects[i];
    if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) {
      return i;
    }
  }
  return std::nullopt;
}

luciole::SunburstLayout luciole::computeSunburstLayout(
    const DiskUsageTree& tree, std::uint32_t rootIndex, float width, float height, std::uint8_t maxDepth
) {
  SunburstLayout layout;
  layout.centerX = width * 0.5F;
  layout.centerY = height * 0.5F;
  layout.maxRadius = std::max(0.0F, std::min(width, height) * 0.5F - 6.0F);
  layout.hubRadius = layout.maxRadius * 0.20F;
  if (tree.nodes.empty() || rootIndex >= tree.nodes.size() || layout.maxRadius <= 8.0F || maxDepth == 0) {
    return layout;
  }

  std::uint8_t maxSeenDepth = 0;
  buildSunburstRing(tree, rootIndex, 0.0F, kTwoPi, 0, maxDepth, 0, maxSeenDepth, layout.sectors);
  if (layout.sectors.empty()) {
    return layout;
  }

  // Adaptive + weighted rings: divide the radial span only across visible depths. Inner rings get more thickness,
  // and a ring that covers little of the circle (files end at their own depth) gives its room to fuller ones.
  // Dropping slivers can empty or thin out rings, so the radii are recomputed until the kept set settles.
  const float totalSpan = layout.maxRadius - layout.hubRadius;
  std::size_t usedRings = static_cast<std::size_t>(maxSeenDepth) + 1U;
  std::vector<float> innerR;
  std::vector<float> outerR;
  for (int pass = 0; pass < 4 && !layout.sectors.empty(); ++pass) {
    std::vector<float> coverage(usedRings, 0.0F);
    for (const auto& s : layout.sectors) {
      coverage[s.depth] += s.sweepAngle / kTwoPi;
    }
    std::vector<float> weights(usedRings);
    float weightSum = 0.0F;
    float weight = 1.0F;
    for (std::size_t d = 0; d < usedRings; ++d) {
      weights[d] = weight * (0.25F + 0.75F * std::min(coverage[d], 1.0F));
      weightSum += weights[d];
      weight *= 0.78F;
    }
    innerR.assign(usedRings, 0.0F);
    outerR.assign(usedRings, 0.0F);
    float cursor = layout.hubRadius;
    for (std::size_t d = 0; d < usedRings; ++d) {
      const float band = (weights[d] / weightSum) * totalSpan;
      innerR[d] = cursor + kRingGap;
      outerR[d] = cursor + band;
      cursor += band;
    }

    // Sectors are in pre-order, so a dropped sector's descendants follow it with a greater depth.
    std::optional<std::uint8_t> droppedDepth;
    const auto before = layout.sectors.size();
    std::erase_if(layout.sectors, [&](const SunburstSector& s) {
      if (droppedDepth && s.depth > *droppedDepth) {
        return true;
      }
      droppedDepth.reset();
      const std::size_t d = s.depth;
      // A sliver narrower than a few pixels at mid-ring is only border lines: skip it and everything inside it.
      if (outerR[d] <= innerR[d] || s.sweepAngle * (innerR[d] + outerR[d]) * 0.5F < kMinSectorArc) {
        droppedDepth = s.depth;
        return true;
      }
      return false;
    });
    if (layout.sectors.size() == before) {
      break;
    }
    std::uint8_t deepest = 0;
    for (const auto& s : layout.sectors) {
      deepest = std::max(deepest, s.depth);
    }
    usedRings = static_cast<std::size_t>(deepest) + 1U;
  }
  for (auto& s : layout.sectors) {
    s.innerRadius = innerR[s.depth];
    s.outerRadius = outerR[s.depth];
  }
  return layout;
}

luciole::SunburstHit luciole::hitTestSunburst(const SunburstLayout& layout, float x, float y) {
  const float dx = x - layout.centerX;
  const float dy = y - layout.centerY;
  const float r = std::hypot(dx, dy);
  if (r <= layout.hubRadius) {
    return {.inHub = true, .sectorIndex = std::nullopt};
  }
  if (r > layout.maxRadius) {
    return {};
  }
  float angle = std::atan2(dx, -dy);
  if (angle < 0.0F) {
    angle += kTwoPi;
  }
  for (std::size_t i = 0; i < layout.sectors.size(); ++i) {
    const auto& s = layout.sectors[i];
    if (r >= s.innerRadius && r <= s.outerRadius && angle >= s.startAngle && angle < s.startAngle + s.sweepAngle) {
      return {.inHub = false, .sectorIndex = i};
    }
  }
  return {};
}
