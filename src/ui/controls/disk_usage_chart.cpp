#include "ui/controls/disk_usage_chart.h"

#include "i18n/i18n.h"
#include "render/backend/render_backend.h"
#include "render/scene/custom_draw_node.h"
#include "render/scene/input_area.h"
#include "render/scene/rect_node.h"
#include "ui/builders.h"
#include "ui/controls/label.h"
#include "ui/controls/sunburst_program.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <format>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <utility>

namespace {
  std::string formatBytes(std::uint64_t bytes) {
    char* raw = g_format_size_full(bytes, G_FORMAT_SIZE_IEC_UNITS);
    std::string text = raw != nullptr ? raw : "0 B";
    g_free(raw);
    return text;
  }

  std::string formatPercent(std::uint64_t part, std::uint64_t total) {
    if (total == 0) {
      return "0%";
    }
    const double pct = (static_cast<double>(part) * 100.0) / static_cast<double>(total);
    if (pct < 0.1 && part > 0) {
      return "<0.1%";
    }
    return pct >= 10.0 ? std::format("{:.0f}%", pct) : std::format("{:.1f}%", pct);
  }

  // Tiles too small for a label are drawn muted, as texture rather than items.
  bool labelled(const luciole::TreemapRect& r) { return r.width >= 56.0F && r.height >= 22.0F; }

  // One corner radius per level, reduced on small tiles so they never turn into blobs.
  float tileRadius(const luciole::TreemapRect& r) {
    return std::min(r.depth == 0 ? 6.0F : 4.0F, std::min(r.width, r.height) * 0.25F);
  }

  // Palette text instead of pure black or white: lib's readableTextColorForBackground() says whether `fill` wants dark
  // or light text, and the darker or lighter of the slot's text and accent colors provides it.
  Color tileTextColor(const Palette& pal, std::uint8_t slot, const Color& fill) {
    const Color on = luciole::diskUsageSlotTextColor(pal, slot);
    const Color accent = luciole::diskUsageSlotColor(pal, slot, 0);
    const bool wantsDark = relativeLuminance(readableTextColorForBackground(fill)) < 0.5F;
    const bool onIsDarker = relativeLuminance(on) < relativeLuminance(accent);
    return wantsDark == onIsDarker ? on : accent;
  }
} // namespace

class luciole::DiskUsageChart::SunburstNode final : public CustomDrawNode {
public:
  void setData(float centerX, float centerY, std::vector<SunburstSectorDraw> sectors) {
    m_centerX = centerX;
    m_centerY = centerY;
    m_sectors = std::move(sectors);
  }

  void draw(RenderBackend& backend, const CustomDrawContext& context) const override {
    if (m_sectors.empty()) {
      return;
    }
    auto& program = backend.extension<SunburstProgram>();
    program.ensureInitialized();
    program.draw(
        context.surfaceWidth, context.surfaceHeight, context.width, context.height, m_centerX, m_centerY,
        std::min(context.pixelScaleX, context.pixelScaleY), context.opacity, m_sectors, context.transform
    );
  }

private:
  float m_centerX = 0.0F;
  float m_centerY = 0.0F;
  std::vector<SunburstSectorDraw> m_sectors;
};

luciole::DiskUsageChart::DiskUsageChart(Callbacks callbacks) : m_callbacks(std::move(callbacks)) {
  setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
  setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
  setStyleRadius(Style::radiusMd);
  setClipChildren(true);

  auto treemapLayer = std::make_unique<Node>();
  treemapLayer->setParticipatesInLayout(false);
  m_treemapLayer = treemapLayer.get();
  addChild(std::move(treemapLayer));

  auto ring = std::make_unique<RectNode>();
  ring->setHitTestVisible(false);
  ring->setParticipatesInLayout(false);
  ring->setVisible(false);
  ring->setZIndex(5);
  m_selectionRing = ring.get();
  addChild(std::move(ring));

  auto sunburst = std::make_unique<SunburstNode>();
  sunburst->setParticipatesInLayout(false);
  sunburst->setVisible(false);
  m_sunburstNode = sunburst.get();
  addChild(std::move(sunburst));

  auto hub = ui::column(
      {.out = &m_hubOverlay,
       .align = FlexAlign::Center,
       .justify = FlexJustify::Center,
       .gap = 2.0F,
       .visible = false,
       .participatesInLayout = false},
      ui::label(
          {.out = &m_hubSize,
           .fontSize = Style::fontSizeTitle,
           .fontWeight = FontWeight::SemiBold,
           .color = colorSpecFromRole(ColorRole::OnSurface),
           .maxLines = 1,
           .textAlign = TextAlign::Center,
           .configure =
               [](Label& label) {
                 label.setUseMarkup(false);
                 label.setHitTestVisible(false);
               }}
      ),
      ui::label(
          {.out = &m_hubName,
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 1,
           .textAlign = TextAlign::Center,
           .configure = [](Label& label) {
             label.setUseMarkup(false);
             label.setHitTestVisible(false);
           }}
      )
  );
  hub->setHitTestVisible(false);
  addChild(std::move(hub));

  auto input = std::make_unique<InputArea>();
  input->setParticipatesInLayout(false);
  input->setZIndex(10);
  input->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
  input->setOnMotion([this](const InputArea::PointerData& data) { handleMotion(data.localX, data.localY); });
  input->setOnLeave([this] {
    if (m_hoveredNode.has_value() || m_hoveredRect.has_value()) {
      m_hoveredNode.reset();
      m_hoveredRect.reset();
      updateHighlights();
      if (m_callbacks.onHover) {
        m_callbacks.onHover(std::nullopt);
      }
    }
  });
  input->setOnClick([this](const InputArea::PointerData& data) {
    handleClick(data.localX, data.localY, data.sceneX, data.sceneY, data.button);
  });
  m_input = input.get();
  addChild(std::move(input));

  m_paletteConn = paletteChanged().connect([this] {
    updateHighlights();
    markLayoutDirty();
  });
}

luciole::DiskUsageChart::~DiskUsageChart() = default;

void luciole::DiskUsageChart::setMode(DiskUsageChartMode mode) {
  if (m_mode == mode) {
    return;
  }
  m_mode = mode;
  m_treemapLayer->setVisible(mode == DiskUsageChartMode::Treemap);
  m_sunburstNode->setVisible(mode == DiskUsageChartMode::Sunburst);
  m_hubOverlay->setVisible(mode == DiskUsageChartMode::Sunburst && m_tree != nullptr);
  m_geometryDirty = true;
  markLayoutDirty();
}

void luciole::DiskUsageChart::setTree(std::shared_ptr<const DiskUsageTree> tree, std::uint32_t rootIndex) {
  m_tree = std::move(tree);
  m_rootIndex = rootIndex;
  m_hoveredRect.reset();
  m_geometryDirty = true;
  markLayoutDirty();
}

void luciole::DiskUsageChart::setSelectedNode(std::optional<std::uint32_t> nodeIndex) {
  if (m_selectedNode == nodeIndex) {
    return;
  }
  m_selectedNode = nodeIndex;
  updateHighlights();
}

void luciole::DiskUsageChart::setHoveredNode(std::optional<std::uint32_t> nodeIndex) {
  if (m_hoveredNode == nodeIndex) {
    return;
  }
  m_hoveredNode = nodeIndex;
  updateHighlights();
}

void luciole::DiskUsageChart::doArrange(Renderer& renderer, const LayoutRect& rect) {
  Flex::doArrange(renderer, rect);
  layoutContent(renderer);
}

void luciole::DiskUsageChart::doLayout(Renderer& renderer) {
  Flex::doLayout(renderer);
  layoutContent(renderer);
}

void luciole::DiskUsageChart::layoutContent(Renderer& renderer) {
  const float w = width();
  const float h = height();
  const float pad = Style::spaceSm;
  const float innerW = std::max(0.0F, w - pad * 2.0F);
  const float innerH = std::max(0.0F, h - pad * 2.0F);

  m_input->arrange(renderer, {pad, pad, innerW, innerH});
  m_treemapLayer->setPosition(pad, pad);
  m_treemapLayer->setSize(innerW, innerH);
  m_sunburstNode->setPosition(pad, pad);
  m_sunburstNode->setSize(innerW, innerH);

  if (m_geometryDirty || std::abs(innerW - m_laidOutWidth) > 0.5F || std::abs(innerH - m_laidOutHeight) > 0.5F) {
    m_laidOutWidth = innerW;
    m_laidOutHeight = innerH;
    m_geometryDirty = false;
    rebuildGeometry();
  }

  if (m_mode == DiskUsageChartMode::Treemap) {
    constexpr float kTextPad = 6.0F;
    constexpr float kMinTextWidth = 24.0F;
    for (std::size_t i = 0; i < m_tileNodes.size() && i < m_treemapRects.size(); ++i) {
      const auto& r = m_treemapRects[i];
      auto* tile = m_tileNodes[i];
      tile->setPosition(r.x, r.y);
      tile->setSize(r.width, r.height);
      const float textW = std::max(0.0F, r.width - kTextPad * 2.0F);
      const bool showText = textW >= kMinTextWidth;
      // Without a max width a label keeps its natural width and spills to the tile edge instead of ellipsizing.
      if (auto* name = m_tileLabels[i].name) {
        name->setVisible(showText);
        name->setMaxWidth(textW);
        name->arrange(renderer, {kTextPad, 4.0F, textW, 16.0F});
      }
      if (auto* size = m_tileLabels[i].size) {
        size->setVisible(showText);
        size->setMaxWidth(textW);
        size->arrange(renderer, {kTextPad, 20.0F, textW, 14.0F});
      }
    }
    positionSelectionRing();
  } else if (m_tree && m_rootIndex < m_tree->nodes.size()) {
    // The two lines sit near the hub's center, where the circle is almost its full diameter wide.
    const float hubBox = m_sunburstLayout.hubRadius * 1.8F;
    m_hubOverlay->setVisible(hubBox >= 32.0F);
    if (hubBox >= 32.0F) {
      const auto& rootNode = m_tree->nodes[m_rootIndex];
      m_hubSize->setText(formatBytes(rootNode.bytes));
      m_hubName->setText(rootNode.name());
      m_hubSize->setMaxWidth(hubBox);
      m_hubName->setMaxWidth(hubBox);
      m_hubOverlay->arrange(
          renderer,
          {pad + m_sunburstLayout.centerX - hubBox * 0.5F, pad + m_sunburstLayout.centerY - hubBox * 0.5F, hubBox,
           hubBox}
      );
    }
  } else {
    m_hubOverlay->setVisible(false);
  }
}

void luciole::DiskUsageChart::rebuildGeometry() {
  const auto clearLayer = [this] {
    while (!m_treemapLayer->children().empty()) {
      (void)m_treemapLayer->removeChild(m_treemapLayer->children().back().get());
    }
    m_tileNodes.clear();
    m_tileLabels.clear();
  };
  m_treemapRects.clear();
  m_sunburstLayout = {};
  if (!m_tree
      || m_tree->nodes.empty()
      || m_rootIndex >= m_tree->nodes.size()
      || m_laidOutWidth <= 0.0F
      || m_laidOutHeight <= 0.0F) {
    clearLayer();
    m_sunburstNode->setData(0.0F, 0.0F, {});
    m_selectionRing->setVisible(false);
    return;
  }

  if (m_mode == DiskUsageChartMode::Treemap) {
    m_treemapRects = computeTreemapLayout(*m_tree, m_rootIndex, m_laidOutWidth, m_laidOutHeight, 2);
    rebuildTreemapNodes();
  } else {
    clearLayer();
    m_sunburstLayout = computeSunburstLayout(*m_tree, m_rootIndex, m_laidOutWidth, m_laidOutHeight, 5);
  }
  updateHighlights();
}

void luciole::DiskUsageChart::rebuildTreemapNodes() {
  while (!m_treemapLayer->children().empty()) {
    (void)m_treemapLayer->removeChild(m_treemapLayer->children().back().get());
  }
  m_tileNodes.clear();
  m_tileLabels.clear();

  const auto& pal = palette;
  const std::uint64_t rootBytes = m_tree->nodes[m_rootIndex].bytes;

  for (const auto& r : m_treemapRects) {
    auto tile = std::make_unique<RectNode>();
    tile->setHitTestVisible(false);
    tile->setClipChildren(true);
    const Color textColor = tileTextColor(pal, r.colorSlot, diskUsageSlotColor(pal, r.colorSlot, r.depth));
    TileLabels labels;

    if (labelled(r)) {
      const std::string title = r.aggregated
          ? i18n::trp("disk-usage.chart.other", static_cast<std::int64_t>(r.aggregatedCount))
          : std::string(m_tree->nodes[r.nodeIndex].name());
      tile->addChild(
          ui::label(
              {.out = &labels.name,
               .text = title,
               .fontSize = r.depth == 0 ? Style::fontSizeCaption : Style::fontSizeMini,
               .fontWeight = r.depth == 0 ? FontWeight::SemiBold : FontWeight::Normal,
               .color = fixedColorSpec(textColor),
               .maxLines = 1,
               .configure = [](Label& label) {
                 label.setUseMarkup(false);
                 label.setHitTestVisible(false);
               }}
          )
      );

      if (!r.container && r.height >= 40.0F) {
        tile->addChild(
            ui::label(
                {.out = &labels.size,
                 .text = std::format("{} ({})", formatBytes(r.bytes), formatPercent(r.bytes, rootBytes)),
                 .fontSize = Style::fontSizeMini,
                 .color = fixedColorSpec(textColor),
                 .maxLines = 1,
                 .configure = [](Label& label) {
                   label.setUseMarkup(false);
                   label.setHitTestVisible(false);
                 }}
            )
        );
      }
    }

    m_tileNodes.push_back(tile.get());
    m_tileLabels.push_back(labels);
    m_treemapLayer->addChild(std::move(tile));
  }
}

bool luciole::DiskUsageChart::isWithin(std::uint32_t node, std::uint32_t ancestor) const {
  while (node < m_tree->nodes.size()) {
    if (node == ancestor) {
      return true;
    }
    if (node == m_rootIndex) {
      return false;
    }
    node = m_tree->nodes[node].parent;
  }
  return false;
}

void luciole::DiskUsageChart::updateHighlights() {
  if (!m_tree) {
    m_selectionRing->setVisible(false);
    return;
  }
  const auto& pal = palette;
  const bool focus = m_selectedNode.has_value() && *m_selectedNode < m_tree->nodes.size();
  // Unrelated items fade toward the background so the selection stands out whatever its slot color.
  const auto dim = [](Color fill) { return lerpColor(fill, palette.surface, 0.6F); };
  if (m_mode == DiskUsageChartMode::Treemap) {
    for (std::size_t i = 0; i < m_tileNodes.size() && i < m_treemapRects.size(); ++i) {
      const auto& r = m_treemapRects[i];
      const bool hovered =
          (!r.aggregated && m_hoveredNode && *m_hoveredNode == r.nodeIndex) || (m_hoveredRect && *m_hoveredRect == i);
      const bool emphasized = !focus || (!r.aggregated && isWithin(r.nodeIndex, *m_selectedNode));
      Color fill = diskUsageSlotColor(pal, r.colorSlot, r.depth);
      if (r.container) {
        // A deeper tone behind a folder's contents, so the tiles inside read on top of it.
        fill = lerpColor(fill, pal.surface, 0.55F);
      } else if (!labelled(r)) {
        fill = lerpColor(fill, pal.surface, 0.3F);
      }
      const Color text = tileTextColor(pal, r.colorSlot, fill);
      if (hovered) {
        // A wash toward the text color instead of an outline, which could match the fill.
        fill = lerpColor(fill, text, 0.2F);
      } else if (!emphasized) {
        fill = dim(fill);
      }
      RoundedRectStyle style;
      style.fill = fill;
      style.border = fill;
      style.borderWidth = 0.0F;
      style.radius = tileRadius(r);
      m_tileNodes[i]->setStyle(style);
      const Color name = emphasized || hovered ? text : lerpColor(text, fill, 0.45F);
      if (auto* label = m_tileLabels[i].name) {
        label->setColor(fixedColorSpec(name));
      }
      if (auto* label = m_tileLabels[i].size) {
        label->setColor(fixedColorSpec(lerpColor(name, fill, 0.3F)));
      }
    }
    positionSelectionRing();
  } else {
    m_selectionRing->setVisible(false);
    std::vector<SunburstSectorDraw> drawItems;
    drawItems.reserve(m_sunburstLayout.sectors.size() + 1);
    std::optional<SunburstSectorDraw> outline;
    for (const auto& s : m_sunburstLayout.sectors) {
      const bool selected = focus && *m_selectedNode == s.nodeIndex;
      const bool hovered = m_hoveredNode && *m_hoveredNode == s.nodeIndex;
      const bool emphasized = !focus || isWithin(s.nodeIndex, *m_selectedNode);
      Color fill = diskUsageSlotColor(pal, s.colorSlot, s.depth);
      if (hovered) {
        fill = lerpColor(fill, diskUsageSlotTextColor(pal, s.colorSlot), 0.2F);
      } else if (!emphasized) {
        fill = dim(fill);
      }
      SunburstSectorDraw draw{
          .startAngle = s.startAngle,
          .sweepAngle = s.sweepAngle,
          .innerRadius = s.innerRadius,
          .outerRadius = s.outerRadius,
          .fill = fill,
          .border = pal.surface,
          .borderWidth = selected ? 5.0F : 1.0F
      };
      if (selected) {
        // Double ring: an unfilled outline over the outer 3px of the 5px background-colored border.
        outline = draw;
        outline->fill = clearColor();
        outline->border = pal.onSurface;
        outline->borderWidth = 3.0F;
      }
      drawItems.push_back(draw);
    }
    // Drawn last so neighboring sectors never cover the selection.
    if (outline) {
      drawItems.push_back(*outline);
    }
    m_sunburstNode->setData(m_sunburstLayout.centerX, m_sunburstLayout.centerY, std::move(drawItems));
  }
}

void luciole::DiskUsageChart::positionSelectionRing() {
  const auto found = m_mode == DiskUsageChartMode::Treemap && m_selectedNode
      ? std::ranges::find_if(
            m_treemapRects, [this](const TreemapRect& r) { return !r.aggregated && r.nodeIndex == *m_selectedNode; }
        )
      : m_treemapRects.end();
  if (found == m_treemapRects.end()) {
    m_selectionRing->setVisible(false);
    return;
  }
  // A 2px ring in the gap around the tile, leaving a sliver of background between ring and tile.
  const float outset = found->depth == 0 ? 3.0F : 2.5F;
  RoundedRectStyle style;
  style.fill = clearColor();
  style.border = palette.onSurface;
  style.borderWidth = 2.0F;
  style.radius = tileRadius(*found) + outset;
  m_selectionRing->setStyle(style);
  m_selectionRing->setPosition(Style::spaceSm + found->x - outset, Style::spaceSm + found->y - outset);
  m_selectionRing->setSize(found->width + outset * 2.0F, found->height + outset * 2.0F);
  m_selectionRing->setVisible(true);
}

void luciole::DiskUsageChart::handleMotion(float localX, float localY) {
  if (!m_tree || m_tree->nodes.empty()) {
    return;
  }
  std::optional<std::uint32_t> nextNode;
  std::optional<std::size_t> nextRect;
  if (m_mode == DiskUsageChartMode::Treemap) {
    nextRect = hitTestTreemap(m_treemapRects, localX, localY);
    if (nextRect && !m_treemapRects[*nextRect].aggregated) {
      nextNode = m_treemapRects[*nextRect].nodeIndex;
    }
  } else {
    const auto hit = hitTestSunburst(m_sunburstLayout, localX, localY);
    if (hit.sectorIndex) {
      nextNode = m_sunburstLayout.sectors[*hit.sectorIndex].nodeIndex;
    }
  }
  if (nextNode != m_hoveredNode || nextRect != m_hoveredRect) {
    m_hoveredNode = nextNode;
    m_hoveredRect = nextRect;
    updateHighlights();
    if (m_callbacks.onHover) {
      m_callbacks.onHover(nextNode);
    }
  }
}

void luciole::DiskUsageChart::handleClick(
    float localX, float localY, float sceneX, float sceneY, std::uint32_t button
) {
  if (!m_tree || m_tree->nodes.empty()) {
    return;
  }
  std::optional<std::uint32_t> clicked;
  if (m_mode == DiskUsageChartMode::Treemap) {
    const auto hit = hitTestTreemap(m_treemapRects, localX, localY);
    if (hit && !m_treemapRects[*hit].aggregated) {
      clicked = m_treemapRects[*hit].nodeIndex;
    }
  } else {
    const auto hit = hitTestSunburst(m_sunburstLayout, localX, localY);
    if (hit.inHub) {
      if (button == BTN_LEFT && m_callbacks.onNavigateUp) {
        m_callbacks.onNavigateUp();
      }
      return;
    }
    if (hit.sectorIndex) {
      clicked = m_sunburstLayout.sectors[*hit.sectorIndex].nodeIndex;
    }
  }

  if (!clicked || *clicked >= m_tree->nodes.size()) {
    if (button == BTN_LEFT && m_callbacks.onClearSelection) {
      m_callbacks.onClearSelection();
    }
    return;
  }
  if (button == BTN_RIGHT) {
    if (m_callbacks.onSelect) {
      m_callbacks.onSelect(*clicked);
    }
    if (m_callbacks.onContextMenu) {
      m_callbacks.onContextMenu(*clicked, sceneX, sceneY);
    }
    return;
  }
  if (m_tree->nodes[*clicked].directory()) {
    if (m_callbacks.onDrillDown) {
      m_callbacks.onDrillDown(*clicked);
    }
  } else if (m_callbacks.onSelect) {
    m_callbacks.onSelect(*clicked);
  }
}
