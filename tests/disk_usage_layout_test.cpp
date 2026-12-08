#include "test_check.h"
#include "ui/controls/disk_usage_layout.h"

#include <cmath>
#include <numbers>
#include <print>

namespace {
  luciole::DiskUsageTree makeFixtureTree() {
    luciole::DiskUsageTree tree;
    tree.root = luciole::Location::fromPath("/fixture");
    // 0: root (1000)
    //   1: dirA (600, dir) -> 4: a1 (400), 5: a2 (200)
    //   2: dirB (300, dir) -> 6: b1 (300)
    //   3: fileC (100, file)
    luciole::DiskUsageNames names;
    const auto node = [&names](const char* name, std::uint64_t bytes, std::uint32_t parent, std::uint32_t folder) {
      return luciole::DiskUsageNode{.text = names.keep(name), .bytes = bytes, .parent = parent, .folder = folder};
    };
    constexpr auto kFile = luciole::kDiskUsageNoFolder;
    tree.nodes = {
        node("fixture", 1000, luciole::kDiskUsageNoParent, 0),
        node("dirA", 600, 0, 1),
        node("dirB", 300, 0, 2),
        node("fileC", 100, 0, kFile),
        node("a1", 400, 1, kFile),
        node("a2", 200, 1, kFile),
        node("b1", 300, 2, kFile),
    };
    tree.folders = {
        {.files = 4, .folders = 2, .firstChild = 0, .childCount = 3, .unreadable = false},
        {.files = 2, .folders = 0, .firstChild = 3, .childCount = 2, .unreadable = false},
        {.files = 1, .folders = 0, .firstChild = 5, .childCount = 1, .unreadable = false},
    };
    names.moveInto(tree.names);
    tree.children = {1, 2, 3, 4, 5, 6};
    return tree;
  }

  void testTreemapLayout() {
    const auto tree = makeFixtureTree();
    const auto rects = luciole::computeTreemapLayout(tree, 0, 400.0F, 300.0F, 2);
    TEST_CHECK(rects.size() >= 3);

    std::vector<luciole::TreemapRect> topLevel;
    for (const auto& r : rects) {
      TEST_CHECK(r.x >= 0.0F && r.y >= 0.0F);
      TEST_CHECK(r.x + r.width <= 400.5F && r.y + r.height <= 300.5F);
      TEST_CHECK(r.width > 0.0F && r.height > 0.0F);
      if (r.depth == 0) {
        topLevel.push_back(r);
      }
    }
    TEST_CHECK(topLevel.size() == 3);

    // Top-level tiles must not overlap.
    for (std::size_t i = 0; i < topLevel.size(); ++i) {
      for (std::size_t j = i + 1; j < topLevel.size(); ++j) {
        const auto& a = topLevel[i];
        const auto& b = topLevel[j];
        const bool separated = (a.x + a.width <= b.x + 0.01F)
            || (b.x + b.width <= a.x + 0.01F)
            || (a.y + a.height <= b.y + 0.01F)
            || (b.y + b.height <= a.y + 0.01F);
        TEST_CHECK(separated);
      }
    }

    // Hit-testing a depth-1 child returns the child rather than its parent.
    bool sawDepth1 = false;
    for (const auto& r : rects) {
      if (r.depth == 1) {
        sawDepth1 = true;
        const auto hit = luciole::hitTestTreemap(rects, r.x + r.width * 0.5F, r.y + r.height * 0.5F);
        TEST_CHECK(hit.has_value());
        TEST_CHECK(rects[*hit].nodeIndex == r.nodeIndex);
      }
    }
    TEST_CHECK(sawDepth1);
  }

  void testSunburstLayout() {
    const auto tree = makeFixtureTree();
    const auto layout = luciole::computeSunburstLayout(tree, 0, 400.0F, 400.0F, 4);
    TEST_CHECK(layout.hubRadius > 0.0F);
    TEST_CHECK(layout.maxRadius > layout.hubRadius);
    TEST_CHECK(layout.sectors.size() == 6);

    // Center hub hit-test.
    const auto hubHit = luciole::hitTestSunburst(layout, layout.centerX, layout.centerY);
    TEST_CHECK(hubHit.inHub);
    TEST_CHECK(!hubHit.sectorIndex.has_value());

    // Outside max radius returns no hit.
    const auto outsideHit = luciole::hitTestSunburst(layout, 1.0F, 1.0F);
    TEST_CHECK(!outsideHit.inHub && !outsideHit.sectorIndex.has_value());

    // Midpoint of each sector hits that sector.
    for (std::size_t i = 0; i < layout.sectors.size(); ++i) {
      const auto& s = layout.sectors[i];
      TEST_CHECK(s.innerRadius >= layout.hubRadius);
      TEST_CHECK(s.outerRadius <= layout.maxRadius + 0.01F);
      TEST_CHECK(s.startAngle >= 0.0F && s.startAngle + s.sweepAngle <= 2.0F * std::numbers::pi_v<float> + 0.01F);
      const float midR = (s.innerRadius + s.outerRadius) * 0.5F;
      const float midA = s.startAngle + s.sweepAngle * 0.5F;
      const float px = layout.centerX + std::sin(midA) * midR;
      const float py = layout.centerY - std::cos(midA) * midR;
      const auto hit = luciole::hitTestSunburst(layout, px, py);
      TEST_CHECK(!hit.inHub);
      TEST_CHECK(hit.sectorIndex.has_value());
      TEST_CHECK(*hit.sectorIndex == i);
    }
  }

  // Issue #380: a primary just below the black/white luminance threshold must keep its black on_primary label
  // instead of switching to the accent, which is the fill itself.
  void testTileTextColor() {
    Palette pal{};
    pal.primary = hex("#8661c1");
    pal.onPrimary = hex("#000000");
    pal.surface = hex("#0f0f0f");
    TEST_CHECK(luciole::diskUsageTileTextColor(pal, 0, pal.primary) == pal.onPrimary);
    // A container tile darkened toward the surface reads better in the accent.
    TEST_CHECK(luciole::diskUsageTileTextColor(pal, 0, lerpColor(pal.primary, pal.surface, 0.55F)) == pal.primary);
  }
} // namespace

int main() {
  testTreemapLayout();
  testSunburstLayout();
  testTileTextColor();
  std::println("disk_usage_layout_test passed");
  return 0;
}
