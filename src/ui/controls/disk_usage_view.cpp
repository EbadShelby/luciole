#include "ui/controls/disk_usage_view.h"

#include "config/keybinds.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "render/scene/rect_node.h"
#include "ui/browser/file_icon.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/disk_usage_layout.h"
#include "ui/controls/label.h"
#include "ui/controls/progress_bar.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/segmented.h"
#include "ui/controls/spinner.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <utility>

namespace {
  constexpr float kRowHeight = 34.0F;
  constexpr float kSwatchSize = 8.0F;
  constexpr float kIconSize = 18.0F;
  constexpr float kProgressHeight = 3.0F;
  constexpr float kFooterButtonHeight = 28.0F;
  // List pane width: a share of the view, within readable bounds.
  constexpr float kListShare = 0.28F;
  constexpr float kListMinWidth = 240.0F;
  constexpr float kListMaxWidth = 360.0F;
  constexpr std::uint32_t kDoubleClickMs = 400;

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
} // namespace

class luciole::DiskUsageView::Adapter final : public VirtualListAdapter {
public:
  struct RowWidgets {
    Flex* root = nullptr;
    InputArea* hit = nullptr;
    RectNode* swatch = nullptr;
    FileIcon* icon = nullptr;
    Label* name = nullptr;
    Label* size = nullptr;
    Label* percent = nullptr;
    ProgressBar* bar = nullptr;
    std::size_t boundIndex = 0;
    std::uint32_t lastClickTime = 0;
  };

  class RowNode final : public Flex {
  public:
    std::shared_ptr<RowWidgets> widgets = std::make_shared<RowWidgets>();
  };

  Adapter(DiskUsageView& view, FileIconCache& icons) : m_view(view), m_icons(icons) {}

  std::size_t itemCount() const override { return m_view.m_rows.size(); }

  std::uint64_t itemKey(std::size_t index) const override {
    return index < m_view.m_rows.size() ? static_cast<std::uint64_t>(m_view.m_rows[index]) : 0ULL;
  }

  std::uint64_t itemRevision(std::size_t /*index*/) const override { return m_view.m_listRevision; }

  bool itemInteractive(std::size_t /*index*/) const override { return false; }

  float measureItem(Renderer& /*renderer*/, std::size_t /*index*/, float /*width*/) override { return kRowHeight; }

  std::unique_ptr<Node> createItem() override {
    auto row = std::make_unique<RowNode>();
    auto state = row->widgets;
    state->root = row.get();
    row->setDirection(FlexDirection::Vertical);
    row->setAlign(FlexAlign::Stretch);
    row->setJustify(FlexJustify::Center);
    row->setGap(3.0F);
    row->setPadding(4.0F, Style::spaceSm);
    row->setStyleRadius(Style::radiusMd);
    row->setFrameSize(0.0F, kRowHeight);

    auto hit = std::make_unique<InputArea>();
    hit->setParticipatesInLayout(false);
    hit->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
    hit->setOnEnter([this, state](const InputArea::PointerData&) {
      if (state->boundIndex < m_view.m_rows.size()) {
        const auto nodeIdx = m_view.m_rows[state->boundIndex];
        m_view.m_hoveredNode = nodeIdx;
        m_view.m_chart->setHoveredNode(nodeIdx);
        m_view.syncStatus();
      }
    });
    hit->setOnLeave([this, state] {
      if (state->boundIndex < m_view.m_rows.size() && m_view.m_hoveredNode == m_view.m_rows[state->boundIndex]) {
        m_view.m_hoveredNode.reset();
        m_view.m_chart->setHoveredNode(std::nullopt);
        m_view.syncStatus();
      }
    });
    hit->setOnClick([this, state](const InputArea::PointerData& data) {
      if (state->boundIndex >= m_view.m_rows.size()) {
        return;
      }
      if (data.button == BTN_RIGHT) {
        m_view.selectRow(state->boundIndex);
        m_view.showNodeContextMenu(m_view.m_rows[state->boundIndex], data.sceneX, data.sceneY);
        return;
      }
      const bool isDouble = state->lastClickTime != 0 && (data.time - state->lastClickTime) <= kDoubleClickMs;
      state->lastClickTime = data.time;
      m_view.selectRow(state->boundIndex);
      if (isDouble) {
        m_view.activateRow(state->boundIndex);
      }
    });
    state->hit = hit.get();
    row->addChild(std::move(hit));

    auto swatch = std::make_unique<RectNode>();
    swatch->setFrameSize(kSwatchSize, kSwatchSize);
    swatch->setHitTestVisible(false);
    state->swatch = swatch.get();

    auto icon = std::make_unique<FileIcon>(m_icons, kIconSize);
    icon->setHitTestVisible(false);
    state->icon = icon.get();

    auto topRow = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
    topRow->setHitTestVisible(false);
    topRow->addChild(std::move(swatch));
    topRow->addChild(std::move(icon));
    topRow->addChild(
        ui::label(
            {.out = &state->name,
             .fontSize = Style::fontSizeBody,
             .maxLines = 1,
             .flexGrow = 1.0F,
             .configure = [](Label& label) {
               label.setUseMarkup(false);
               label.setHitTestVisible(false);
             }}
        )
    );
    topRow->addChild(
        ui::label(
            {.out = &state->size,
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurface),
             .maxLines = 1,
             .configure = [](Label& label) {
               label.setUseMarkup(false);
               label.setHitTestVisible(false);
             }}
        )
    );
    topRow->addChild(
        ui::label(
            {.out = &state->percent,
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .minWidth = 38.0F,
             .maxLines = 1,
             .textAlign = TextAlign::End,
             .configure = [](Label& label) {
               label.setUseMarkup(false);
               label.setHitTestVisible(false);
             }}
        )
    );
    row->addChild(std::move(topRow));

    auto bar = std::make_unique<ProgressBar>();
    bar->setFrameSize(0.0F, kProgressHeight);
    bar->setTrack(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
    bar->setRadius(kProgressHeight * 0.5F);
    bar->setHitTestVisible(false);
    state->bar = bar.get();
    row->addChild(std::move(bar));
    return row;
  }

  void bindItem(Renderer& renderer, Node& item, std::size_t index, float width, bool hovered) override {
    auto* rowNode = dynamic_cast<RowNode*>(&item);
    if (rowNode == nullptr || !rowNode->widgets || !m_view.m_tree || index >= m_view.m_rows.size()) {
      return;
    }
    auto& w = *rowNode->widgets;
    w.boundIndex = index;
    const auto nodeIdx = m_view.m_rows[index];
    const auto& node = m_view.m_tree->nodes[nodeIdx];
    const std::uint64_t parentBytes = m_view.m_tree->nodes[m_view.m_currentNode].bytes;
    const auto directChildOf = [&](std::optional<std::uint32_t> target) -> std::optional<std::uint32_t> {
      if (!target || *target >= m_view.m_tree->nodes.size()) {
        return std::nullopt;
      }
      std::uint32_t cur = *target;
      while (cur != m_view.m_currentNode && cur != kDiskUsageNoParent) {
        const auto parent = m_view.m_tree->nodes[cur].parent;
        if (parent == m_view.m_currentNode) {
          return cur;
        }
        cur = parent;
      }
      return std::nullopt;
    };
    const bool selected = directChildOf(m_view.m_selectedNode) == nodeIdx;
    const bool chartHovered = directChildOf(m_view.m_hoveredNode) == nodeIdx;
    const Color slotColor = diskUsageSlotColor(palette, static_cast<std::uint8_t>(index % kDiskUsageSlotCount), 0);
    RoundedRectStyle swatchStyle;
    swatchStyle.fill = slotColor;
    swatchStyle.radius = kSwatchSize * 0.5F;
    w.swatch->setStyle(swatchStyle);

    const auto* folder = m_view.m_tree->folderOf(nodeIdx);
    w.icon->bind(
        iconSource(folder != nullptr ? localFolderIcon() : localFileIcon()),
        colorSpecFromRole(selected ? ColorRole::OnPrimaryContainer : ColorRole::OnSurface)
    );
    w.name->setText(
        folder != nullptr && folder->unreadable
            ? std::format("{} ({})", node.name(), i18n::tr("ui.disk-usage-view.unreadable"))
            : std::string(node.name())
    );
    w.name->setFontWeight(folder != nullptr ? FontWeight::Medium : FontWeight::Normal);
    w.size->setText(formatBytes(node.bytes));
    w.percent->setText(formatPercent(node.bytes, parentBytes));

    const float ratio = parentBytes > 0
        ? std::clamp(static_cast<float>(static_cast<double>(node.bytes) / static_cast<double>(parentBytes)), 0.0F, 1.0F)
        : 0.0F;
    w.bar->setFill(slotColor);
    w.bar->setProgress(ratio);
    w.bar->setSize(std::max(0.0F, width - Style::spaceSm * 2.0F), kProgressHeight);

    if (selected) {
      w.root->setFill(colorSpecFromRole(ColorRole::PrimaryContainer));
    } else if (hovered || chartHovered) {
      w.root->setFill(colorSpecFromRole(ColorRole::Hover));
    } else {
      w.root->setFill(clearColorSpec());
    }
    w.name->setColor(colorSpecFromRole(selected ? ColorRole::OnPrimaryContainer : ColorRole::OnSurface));
    w.size->setColor(colorSpecFromRole(selected ? ColorRole::OnPrimaryContainer : ColorRole::OnSurface));
    w.percent->setColor(colorSpecFromRole(selected ? ColorRole::OnPrimaryContainer : ColorRole::OnSurfaceVariant));
    w.hit->arrange(renderer, {0.0F, 0.0F, width, kRowHeight});
  }

private:
  DiskUsageView& m_view;
  FileIconCache& m_icons;
};

luciole::DiskUsageView::DiskUsageView(FileIconCache& icons, DiskUsageChartMode initialMode, Callbacks callbacks)
    : m_callbacks(std::move(callbacks)), m_adapter(std::make_unique<Adapter>(*this, icons)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  setFill(colorSpecFromRole(ColorRole::Surface));

  auto shield = std::make_unique<InputArea>();
  shield->setParticipatesInLayout(false);
  shield->setZIndex(-1);
  m_shield = shield.get();
  addChild(std::move(shield));

  auto focusArea = std::make_unique<InputArea>();
  focusArea->setParticipatesInLayout(false);
  focusArea->setHitTestVisible(false);
  focusArea->setFocusable(true);
  m_focusArea = focusArea.get();
  addChild(std::move(focusArea));

  auto modeSwitch = std::make_unique<Segmented>();
  modeSwitch->addOption(i18n::tr("ui.disk-usage-view.sunburst"), "chart-donut");
  modeSwitch->addOption(i18n::tr("ui.disk-usage-view.treemap"), "chart-treemap");
  modeSwitch->setSelectedIndex(initialMode == DiskUsageChartMode::Treemap ? 1U : 0U);
  modeSwitch->setOnChange([this](std::size_t idx) {
    const auto mode = idx == 1U ? DiskUsageChartMode::Treemap : DiskUsageChartMode::Sunburst;
    m_chart->setMode(mode);
    if (m_callbacks.chartModeChanged) {
      m_callbacks.chartModeChanged(mode);
    }
  });
  m_modeSwitch = modeSwitch.get();

  auto header = ui::row(
      {.align = FlexAlign::Center, .gap = Style::spaceSm, .padding = Style::spaceMd},
      ui::column(
          {.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F},
          ui::label(
              {.out = &m_title,
               .text = i18n::tr("ui.disk-usage-view.disk-usage"),
               .fontSize = Style::fontSizeHeader,
               .fontWeight = FontWeight::SemiBold,
               .maxLines = 1,
               .configure = [](Label& text) { text.setUseMarkup(false); }}
          ),
          ui::label(
              {.out = &m_info,
               .fontSize = Style::fontSizeCaption,
               .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
               .maxLines = 1,
               .configure = [](Label& text) { text.setUseMarkup(false); }}
          )
      )
  );
  header->addChild(std::move(modeSwitch));
  header->addChild(
      ui::button(
          {.out = &m_cancel,
           .text = i18n::tr("common.cancel"),
           .variant = ButtonVariant::Outline,
           .visible = false,
           .onClick = [this] {
             if (m_callbacks.cancel) {
               m_callbacks.cancel();
             }
           }}
      )
  );
  header->addChild(
      ui::button(
          {.out = &m_rescan,
           .glyph = "refresh",
           .glyphSize = Style::baseGlyphSize,
           .controlHeight = 24.0F,
           .variant = ButtonVariant::Ghost,
           .tooltip = i18n::tr("ui.disk-usage-view.rescan"),
           .padding = Style::spaceXs,
           .width = 24.0F,
           .onClick = [this] {
             if (m_callbacks.rescan) {
               m_callbacks.rescan();
             }
           }}
      )
  );
  header->addChild(
      ui::button(
          {.glyph = "x",
           .glyphSize = Style::baseGlyphSize,
           .controlHeight = 24.0F,
           .variant = ButtonVariant::Ghost,
           .tooltip = i18n::tr("ui.disk-usage-view.close"),
           .followsCloseButtons = true,
           .padding = Style::spaceXs,
           .width = 24.0F,
           .onClick = [this] {
             if (m_callbacks.close) {
               m_callbacks.close();
             }
           }}
      )
  );
  addChild(std::move(header));

  addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm, .paddingV = Style::spaceSm, .paddingH = Style::spaceMd},
          ui::button(
              {.out = &m_up,
               .glyph = "arrow-up",
               .variant = ButtonVariant::Ghost,
               .tooltip = i18n::tr("ui.disk-usage-view.parent-folder"),
               .onClick = [this] { navigateUp(); }}
          ),
          ui::row(
              {.align = FlexAlign::Center,
               .paddingH = Style::spaceXs,
               .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
               .styleRadius = Style::radiusMd,
               .minWidth = 80.0F,
               .clipChildren = true,
               .height = Style::controlHeight,
               .flexGrow = 1.0F},
              ui::row({.out = &m_crumbs, .align = FlexAlign::Center})
          ),
          ui::button(
              {.out = &m_openFolder,
               .text = i18n::tr("ui.disk-usage-view.open-folder"),
               .glyph = "folder-open",
               .variant = ButtonVariant::Primary,
               .onClick = [this] {
                 if (!m_tree || !m_callbacks.openFolder) {
                   return;
                 }
                 m_callbacks.openFolder(m_tree->locationOf(m_currentNode));
               }}
          )
      )
  );

  auto list = std::make_unique<VirtualListView>();
  list->setAdapter(m_adapter.get());
  list->setItemGap(2.0F);
  list->setFlexGrow(1.0F);
  m_list = list.get();

  auto listPane = ui::column(
      {.out = &m_listPane,
       .align = FlexAlign::Stretch,
       .padding = Style::spaceXs,
       .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
       .styleRadius = Style::radiusMd,
       .border = colorSpecFromRole(ColorRole::OutlineVariant),
       .borderWidth = Style::borderWidth,
       .width = 320.0F}
  );
  listPane->addChild(std::move(list));

  auto chart = std::make_unique<DiskUsageChart>(DiskUsageChart::Callbacks{
      .onHover =
          [this](std::optional<std::uint32_t> nodeIdx) {
            m_hoveredNode = nodeIdx;
            ++m_listRevision;
            m_list->notifyDataChanged();
            syncStatus();
          },
      .onSelect = [this](std::uint32_t nodeIdx) { selectNode(nodeIdx); },
      .onDrillDown =
          [this](std::uint32_t nodeIdx) {
            if (m_tree && nodeIdx < m_tree->nodes.size() && m_tree->nodes[nodeIdx].directory()) {
              visit(nodeIdx);
            }
          },
      .onNavigateUp = [this] { navigateUp(); },
      .onContextMenu =
          [this](std::uint32_t nodeIdx, float sceneX, float sceneY) { showNodeContextMenu(nodeIdx, sceneX, sceneY); },
      .onClearSelection = [this] { (void)clearSelection(); },
  });
  chart->setMode(initialMode);
  chart->setFlexGrow(1.0F);
  m_chart = chart.get();

  auto bodyRow = ui::row(
      {.out = &m_bodyRow,
       .align = FlexAlign::Stretch,
       .gap = Style::spaceMd,
       .paddingH = Style::spaceMd,
       .flexGrow = 1.0F}
  );
  bodyRow->addChild(std::move(listPane));
  bodyRow->addChild(std::move(chart));
  addChild(std::move(bodyRow));

  buildFooter();
  syncButtons();
}

void luciole::DiskUsageView::buildFooter() {
  auto spinner = std::make_unique<Spinner>();
  spinner->setSpinnerSize(20.0F);
  m_spinner = spinner.get();

  auto emptyPane = ui::column(
      {.out = &m_emptyPane,
       .align = FlexAlign::Center,
       .justify = FlexJustify::Center,
       .gap = Style::spaceSm,
       .padding = Style::spaceLg,
       .flexGrow = 1.0F,
       .visible = false},
      ui::label(
          {.out = &m_emptyTitle,
           .fontSize = Style::fontSizeTitle,
           .fontWeight = FontWeight::SemiBold,
           .maxLines = 2,
           .textAlign = TextAlign::Center,
           .configure = [](Label& text) { text.setUseMarkup(false); }}
      ),
      ui::label(
          {.out = &m_emptyDetail,
           .fontSize = Style::fontSizeBody,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 3,
           .textAlign = TextAlign::Center,
           .configure = [](Label& text) { text.setUseMarkup(false); }}
      )
  );
  addChild(std::move(emptyPane));

  auto statusBar = ui::row(
      {.out = &m_statusBar,
       .align = FlexAlign::Center,
       .gap = Style::spaceSm,
       .paddingV = Style::spaceSm,
       .paddingH = Style::spaceMd}
  );
  // Constant height whether or not Move to Trash shows, so selecting never resizes and reflows the chart.
  statusBar->setMinHeight(kFooterButtonHeight + Style::spaceSm * 2.0F);
  statusBar->addChild(std::move(spinner));
  statusBar->addChild(
      ui::label(
          {.out = &m_statusText,
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 1,
           .flexGrow = 1.0F,
           .configure = [](Label& text) { text.setUseMarkup(false); }}
      )
  );
  statusBar->addChild(
      ui::row(
          {.out = &m_selectionActions,
           .align = FlexAlign::Center,
           .gap = Style::spaceSm,
           .visible = false,
           .participatesInLayout = false},
          ui::label(
              {.out = &m_selectionLabel,
               .fontSize = Style::fontSizeCaption,
               .fontWeight = FontWeight::Medium,
               .color = colorSpecFromRole(ColorRole::OnSurface),
               .maxWidth = 220.0F,
               .maxLines = 1,
               .configure =
                   [](Label& text) {
                     text.setUseMarkup(false);
                     text.setEllipsize(TextEllipsize::Middle);
                   }}
          ),
          ui::button(
              {.out = &m_trashButton,
               .text = i18n::tr("ui.disk-usage-view.move-to-trash"),
               .glyph = "trash",
               .controlHeight = kFooterButtonHeight,
               .variant = ButtonVariant::Destructive,
               .onClick = [this] {
                 if (!m_tree
                     || !m_selectedNode
                     || *m_selectedNode == 0
                     || *m_selectedNode >= m_tree->nodes.size()
                     || !m_callbacks.removeItem) {
                   return;
                 }
                 m_callbacks.removeItem(m_tree->locationOf(*m_selectedNode), false);
               }}
          )
      )
  );
  addChild(std::move(statusBar));
}

luciole::DiskUsageView::~DiskUsageView() {
  if (m_list != nullptr) {
    m_list->setAdapter(nullptr);
  }
}

void luciole::DiskUsageView::reanchorTo(const Location& preferredFolder) { m_pendingAnchor = preferredFolder; }

void luciole::DiskUsageView::setNotice(std::string text) {
  m_notice = std::move(text);
  syncStatus();
}

void luciole::DiskUsageView::setRemovalEnabled(bool enabled) {
  if (std::exchange(m_removalEnabled, enabled) != enabled) {
    syncButtons();
  }
}

bool luciole::DiskUsageView::clearSelection() {
  if (!m_selectedNode) {
    return false;
  }
  m_selectedNode.reset();
  m_chart->setSelectedNode(std::nullopt);
  ++m_listRevision;
  m_list->notifyDataChanged();
  syncStatus();
  syncButtons();
  return true;
}

std::optional<luciole::Location> luciole::DiskUsageView::currentLocation() const {
  if (!m_tree || m_currentNode >= m_tree->nodes.size()) {
    return m_snapshot.root;
  }
  return m_tree->locationOf(m_currentNode);
}

void luciole::DiskUsageView::sync(const DiskUsageSnapshot& snapshot) {
  const bool treeChanged = m_tree != snapshot.tree;
  m_snapshot = snapshot;
  const bool running = snapshot.phase == DiskUsagePhase::Running;

  if (running) {
    m_spinner->setVisible(true);
    m_spinner->start();
  } else {
    m_spinner->stop();
    m_spinner->setVisible(false);
  }
  m_cancel->setVisible(running);
  m_rescan->setEnabled(!running);

  if (treeChanged) {
    m_tree = snapshot.tree;
    if (m_tree && !m_tree->nodes.empty()) {
      std::uint32_t anchor = 0;
      if (m_pendingAnchor) {
        anchor = nearestFolder(*m_pendingAnchor);
        m_pendingAnchor.reset();
      }
      setCurrentNode(anchor);
    } else {
      m_currentNode = 0;
      m_rows.clear();
      m_selectedNode.reset();
      m_hoveredNode.reset();
      m_chart->setTree(nullptr, 0);
      ++m_listRevision;
      m_list->notifyDataChanged();
      rebuildCrumbs();
    }
  }

  const bool hasTree = m_tree != nullptr && !m_tree->nodes.empty();
  m_bodyRow->setVisible(hasTree);
  m_emptyPane->setVisible(!hasTree);
  if (!hasTree) {
    if (running) {
      m_emptyTitle->setText(i18n::tr("ui.disk-usage-view.scanning-folder"));
      m_emptyDetail->setText(
          i18n::tr(
              "ui.disk-usage-view.scanning-progress", "size", formatBytes(snapshot.bytes), "files", snapshot.files,
              "folders", snapshot.folders
          )
      );
    } else if (snapshot.phase == DiskUsagePhase::Unsupported || snapshot.phase == DiskUsagePhase::Error) {
      m_emptyTitle->setText(i18n::tr("ui.disk-usage-view.unable-to-analyze"));
      m_emptyDetail->setText(snapshot.error);
    } else if (snapshot.phase == DiskUsagePhase::Cancelled) {
      m_emptyTitle->setText(i18n::tr("ui.disk-usage-view.scan-cancelled"));
      m_emptyDetail->setText({});
    } else {
      m_emptyTitle->setText(i18n::tr("ui.disk-usage-view.empty-folder"));
      m_emptyDetail->setText({});
    }
  }

  syncInfo();
  syncButtons();
  markLayoutDirty();
}

void luciole::DiskUsageView::setCurrentNode(std::uint32_t nodeIndex) {
  if (!m_tree || nodeIndex >= m_tree->nodes.size()) {
    return;
  }
  m_currentNode = nodeIndex;
  m_rows.clear();
  const auto children = m_tree->childrenOf(nodeIndex);
  m_rows.assign(children.begin(), children.end());
  m_selectedNode.reset();
  m_hoveredNode.reset();
  ++m_listRevision;
  m_list->notifyDataChanged();
  m_list->scrollView().requestScrollToOffset(0.0F);
  m_chart->setTree(m_tree, m_currentNode);
  m_chart->setSelectedNode(m_selectedNode);
  m_chart->setHoveredNode(std::nullopt);
  rebuildCrumbs();
  syncInfo();
  syncButtons();
  markLayoutDirty();
}

void luciole::DiskUsageView::navigateUp() {
  if (!m_tree || m_currentNode == 0 || m_currentNode >= m_tree->nodes.size()) {
    return;
  }
  const auto from = m_currentNode;
  const auto parent = m_tree->nodes[from].parent;
  if (parent != kDiskUsageNoParent) {
    visit(parent);
    selectNode(from);
  }
}

std::uint32_t luciole::DiskUsageView::nearestFolder(const Location& location) const {
  Location probe = location;
  while (true) {
    if (const auto found = m_tree->findLocation(probe); found && m_tree->nodes[*found].directory()) {
      return *found;
    }
    const auto parent = probe.parent();
    if (!parent || *parent == probe) {
      return 0;
    }
    probe = *parent;
  }
}

void luciole::DiskUsageView::visit(std::uint32_t nodeIndex) {
  if (!m_tree || nodeIndex >= m_tree->nodes.size() || nodeIndex == m_currentNode) {
    return;
  }
  m_back.push_back(m_tree->locationOf(m_currentNode));
  m_forward.clear();
  setCurrentNode(nodeIndex);
}

bool luciole::DiskUsageView::navigateHistory(bool back) {
  auto& from = back ? m_back : m_forward;
  auto& to = back ? m_forward : m_back;
  if (!m_tree || m_tree->nodes.empty() || from.empty()) {
    return false;
  }
  // Locations, not node indices, so history survives the rescan after a removal.
  const auto target = nearestFolder(from.back());
  from.pop_back();
  const auto left = m_currentNode;
  to.push_back(m_tree->locationOf(left));
  setCurrentNode(target);
  if (left != target && rowOf(left)) {
    selectNode(left);
  }
  return true;
}

void luciole::DiskUsageView::ensureRowVisible(std::size_t row) {
  const float stride = kRowHeight + 2.0F;
  const float rowTop = static_cast<float>(row) * stride;
  const float rowBottom = rowTop + kRowHeight;
  auto& scroll = m_list->scrollView();
  const float scrollY = scroll.scrollOffset();
  const float viewH = scroll.contentViewportHeight();
  if (viewH <= 0.0F) {
    return;
  }
  if (rowTop < scrollY) {
    scroll.requestScrollToOffset(rowTop);
  } else if (rowBottom > scrollY + viewH) {
    scroll.requestScrollToOffset(std::max(0.0F, rowBottom - viewH));
  }
}

void luciole::DiskUsageView::selectRow(std::size_t row, bool ensureVisible) {
  if (row >= m_rows.size()) {
    return;
  }
  m_selectedNode = m_rows[row];
  m_chart->setSelectedNode(m_selectedNode);
  ++m_listRevision;
  m_list->notifyDataChanged();
  if (ensureVisible) {
    ensureRowVisible(row);
  }
  syncStatus();
  syncButtons();
}

void luciole::DiskUsageView::selectNode(std::uint32_t nodeIndex) {
  if (!m_tree || nodeIndex >= m_tree->nodes.size()) {
    return;
  }
  m_selectedNode = nodeIndex;
  m_chart->setSelectedNode(nodeIndex);
  if (const auto row = rowOf(nodeIndex)) {
    ensureRowVisible(*row);
  }
  ++m_listRevision;
  m_list->notifyDataChanged();
  syncStatus();
  syncButtons();
}

void luciole::DiskUsageView::activateRow(std::size_t row) {
  if (row < m_rows.size()) {
    activateNode(m_rows[row]);
  }
}

void luciole::DiskUsageView::activateNode(std::uint32_t nodeIndex) {
  if (!m_tree || nodeIndex >= m_tree->nodes.size()) {
    return;
  }
  if (!m_tree->nodes[nodeIndex].directory()) {
    if (m_callbacks.revealFile) {
      m_callbacks.revealFile(m_tree->locationOf(nodeIndex));
    }
    return;
  }
  visit(nodeIndex);
  if (m_currentNode == nodeIndex && !m_rows.empty()) {
    selectRow(0, true);
  }
}

std::optional<std::size_t> luciole::DiskUsageView::rowOf(std::uint32_t nodeIndex) const {
  if (!m_tree || nodeIndex >= m_tree->nodes.size()) {
    return std::nullopt;
  }
  std::uint32_t rowNode = nodeIndex;
  while (rowNode != kDiskUsageNoParent && m_tree->nodes[rowNode].parent != m_currentNode) {
    rowNode = m_tree->nodes[rowNode].parent;
  }
  const auto found = std::ranges::find(m_rows, rowNode);
  if (rowNode == kDiskUsageNoParent || found == m_rows.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(found - m_rows.begin());
}

void luciole::DiskUsageView::showSelectionContextMenu() {
  if (!m_tree) {
    return;
  }
  const auto row = m_selectedNode ? rowOf(*m_selectedNode) : std::nullopt;
  float localY = m_list->height() * 0.5F;
  if (row) {
    localY = std::clamp(
        static_cast<float>(*row) * (kRowHeight + 2.0F) - m_list->scrollView().scrollOffset() + kRowHeight * 0.5F, 0.0F,
        m_list->height()
    );
  }
  float sceneX = 0.0F;
  float sceneY = 0.0F;
  Node::mapToScene(m_list, m_list->width() * 0.5F, localY, sceneX, sceneY);
  showNodeContextMenu(m_selectedNode.value_or(m_currentNode), sceneX, sceneY);
}

void luciole::DiskUsageView::showNodeContextMenu(std::uint32_t nodeIndex, float sceneX, float sceneY) {
  if (!m_tree
      || m_snapshot.phase == DiskUsagePhase::Running
      || nodeIndex >= m_tree->nodes.size()
      || !m_callbacks.contextMenu) {
    return;
  }
  const auto& node = m_tree->nodes[nodeIndex];
  m_callbacks.contextMenu(m_tree->locationOf(nodeIndex), node.directory(), sceneX, sceneY);
}

void luciole::DiskUsageView::rebuildCrumbs() {
  while (!m_crumbs->children().empty()) {
    (void)m_crumbs->removeChild(m_crumbs->children().back().get());
  }
  if (!m_tree || m_tree->nodes.empty()) {
    return;
  }
  const auto chain = m_tree->pathIndices(m_currentNode);
  for (std::size_t i = 0; i < chain.size(); ++i) {
    if (i > 0) {
      m_crumbs->addChild(
          ui::label(
              {.text = "/",
               .fontSize = Style::fontSizeCaption,
               .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
               .maxLines = 1,
               .configure = [](Label& l) { l.setUseMarkup(false); }}
          )
      );
    }
    const auto idx = chain[i];
    const bool last = i + 1 == chain.size();
    m_crumbs->addChild(
        ui::button(
            {.text = std::string(m_tree->nodes[idx].name()),
             .controlHeight = 28.0F,
             .variant = last ? ButtonVariant::Secondary : ButtonVariant::Ghost,
             .padding = Style::spaceXs,
             .onClick = [this, idx] { visit(idx); }}
        )
    );
  }
}

void luciole::DiskUsageView::syncInfo() {
  if (m_tree && m_currentNode < m_tree->nodes.size()) {
    const auto& node = m_tree->nodes[m_currentNode];
    const auto* folder = m_tree->folderOf(m_currentNode);
    m_title->setText(i18n::tr("ui.disk-usage-view.title-with-folder", "folder", node.name()));
    std::string info = std::format(
        "{} · {} · {}", formatBytes(node.bytes),
        i18n::trp("ui.disk-usage-view.files-count", static_cast<std::int64_t>(folder ? folder->files : 0)),
        i18n::trp("ui.disk-usage-view.folders-count", static_cast<std::int64_t>(folder ? folder->folders : 0))
    );
    if (m_tree->filesystemTotalBytes && m_tree->filesystemFreeBytes) {
      info += " · "
          + i18n::tr(
                  "ui.disk-usage-view.free-of-total", "free", formatBytes(*m_tree->filesystemFreeBytes), "total",
                  formatBytes(*m_tree->filesystemTotalBytes)
          );
    }
    m_info->setText(std::move(info));
  } else if (m_snapshot.root) {
    m_title->setText(
        i18n::tr(
            "ui.disk-usage-view.title-with-folder", "folder",
            m_snapshot.root->displayName().value_or(m_snapshot.root->uri())
        )
    );
    m_info->setText({});
  }
  syncStatus();
}

void luciole::DiskUsageView::syncStatus() {
  if (m_snapshot.phase == DiskUsagePhase::Running) {
    m_statusText->setText(
        i18n::tr(
            "ui.disk-usage-view.scanning-progress", "size", formatBytes(m_snapshot.bytes), "files", m_snapshot.files,
            "folders", m_snapshot.folders
        )
    );
    return;
  }

  const auto activeNode = m_hoveredNode;
  if (m_tree && activeNode && *activeNode < m_tree->nodes.size() && m_currentNode < m_tree->nodes.size()) {
    const auto& node = m_tree->nodes[*activeNode];
    const std::uint64_t parentBytes = m_tree->nodes[m_currentNode].bytes;
    std::string detail =
        std::format("{} · {} ({})", node.name(), formatBytes(node.bytes), formatPercent(node.bytes, parentBytes));
    if (const auto* folder = m_tree->folderOf(*activeNode)) {
      detail += std::format(
          " · {} · {}", i18n::trp("ui.disk-usage-view.files-count", static_cast<std::int64_t>(folder->files)),
          i18n::trp("ui.disk-usage-view.folders-count", static_cast<std::int64_t>(folder->folders))
      );
    }
    m_statusText->setText(std::move(detail));
    return;
  }

  if (!m_notice.empty()) {
    m_statusText->setText(m_notice);
  } else if (m_snapshot.partial()) {
    std::vector<std::string> notes;
    if (m_snapshot.phase == DiskUsagePhase::Cancelled) {
      notes.push_back(i18n::tr("ui.disk-usage-view.scan-cancelled"));
    }
    if (m_snapshot.unavailable > 0) {
      notes.push_back(
          i18n::trp("ui.disk-usage-view.unavailable-count", static_cast<std::int64_t>(m_snapshot.unavailable))
      );
    }
    if (m_snapshot.skippedMounts > 0) {
      notes.push_back(
          i18n::trp("ui.disk-usage-view.skipped-mounts-count", static_cast<std::int64_t>(m_snapshot.skippedMounts))
      );
    }
    if (m_snapshot.limited) {
      notes.push_back(i18n::tr("ui.disk-usage-view.item-limit-reached"));
    }
    if (m_snapshot.changed > 0) {
      notes.push_back(i18n::tr("ui.disk-usage-view.items-changed-during-scan"));
    }
    std::string combined;
    for (const auto& note : notes) {
      combined += combined.empty() ? note : " · " + note;
    }
    m_statusText->setText(std::move(combined));
  } else if (m_tree) {
    m_statusText->setText(i18n::tr("ui.disk-usage-view.allocated-space-note"));
  } else {
    m_statusText->setText({});
  }
}
void luciole::DiskUsageView::syncButtons() {
  const bool busy = m_snapshot.phase == DiskUsagePhase::Running;
  const bool hasTree = m_tree != nullptr && !m_tree->nodes.empty();
  m_up->setEnabled(hasTree && m_currentNode != 0);
  m_openFolder->setEnabled(hasTree && !busy);
  const bool hasSelection =
      hasTree && !busy && m_selectedNode.has_value() && *m_selectedNode != 0 && *m_selectedNode < m_tree->nodes.size();
  m_selectionActions->setVisible(hasSelection);
  m_selectionActions->setParticipatesInLayout(hasSelection);
  m_trashButton->setEnabled(hasSelection && m_removalEnabled);
  if (hasSelection) {
    const auto& node = m_tree->nodes[*m_selectedNode];
    m_selectionLabel->setText(
        i18n::tr("ui.disk-usage-view.selected-item", "name", node.name(), "size", formatBytes(node.bytes))
    );
    m_trashButton->setTooltip(i18n::tr("ui.disk-usage-view.move-item-to-trash", "name", node.name()));
  } else {
    m_selectionLabel->setText({});
    m_trashButton->setTooltip({});
  }
}

bool luciole::DiskUsageView::key(std::uint32_t symbol, std::uint32_t modifiers) {
  using K = KeybindCommand;
  if (keybindMatches(K::Refresh, symbol, modifiers)) {
    if (m_snapshot.phase != DiskUsagePhase::Running && m_callbacks.rescan) {
      m_callbacks.rescan();
    }
    return true;
  }
  if (keybindMatches(K::Back, symbol, modifiers) || keybindMatches(K::Forward, symbol, modifiers)) {
    (void)navigateHistory(keybindMatches(K::Back, symbol, modifiers));
    return true;
  }
  if (keybindMatches(K::ParentFolder, symbol, modifiers) || keybindMatches(K::Up, symbol, modifiers)) {
    navigateUp();
    return true;
  }
  if (keybindMatches(K::Open, symbol, modifiers)) {
    if (m_selectedNode) {
      activateNode(*m_selectedNode);
    }
    return true;
  }
  if (keybindMatches(K::Trash, symbol, modifiers) || keybindMatches(K::DeletePermanently, symbol, modifiers)) {
    const bool permanent = keybindMatches(K::DeletePermanently, symbol, modifiers);
    if (m_tree
        && m_removalEnabled
        && m_snapshot.phase != DiskUsagePhase::Running
        && m_selectedNode
        && *m_selectedNode != 0
        && *m_selectedNode < m_tree->nodes.size()
        && m_callbacks.removeItem) {
      m_callbacks.removeItem(m_tree->locationOf(*m_selectedNode), permanent);
    }
    return true;
  }
  if (keybindMatches(K::ContextMenu, symbol, modifiers)) {
    showSelectionContextMenu();
    return true;
  }
  if (keybindMatches(K::CopyTargetPath, symbol, modifiers)) {
    if (m_tree && m_callbacks.copyPath) {
      const auto node = m_selectedNode && *m_selectedNode < m_tree->nodes.size() ? *m_selectedNode : m_currentNode;
      m_callbacks.copyPath(m_tree->locationOf(node));
    }
    return true;
  }
  constexpr std::array sideCommands{K::MoveLeft, K::MoveRight};
  if (const auto match = keybindBestMatch(sideCommands, symbol, modifiers)) {
    if ((match->command == K::MoveRight) != Style::rtl()) {
      if (m_selectedNode
          && m_tree
          && *m_selectedNode < m_tree->nodes.size()
          && m_tree->nodes[*m_selectedNode].directory()) {
        activateNode(*m_selectedNode);
      }
    } else {
      navigateUp();
    }
    return true;
  }
  constexpr std::array navCommands{K::MoveUp, K::MoveDown, K::MoveFirst, K::MoveLast, K::MovePageUp, K::MovePageDown};
  if (const auto match = keybindBestMatch(navCommands, symbol, modifiers); match && !m_rows.empty()) {
    const auto selected = m_selectedNode ? rowOf(*m_selectedNode) : std::nullopt;
    if (!selected) {
      selectRow(match->command == K::MoveLast ? m_rows.size() - 1 : 0, true);
      return true;
    }
    std::size_t current = *selected;
    const auto page = std::max<std::size_t>(
        1, static_cast<std::size_t>(m_list->scrollView().contentViewportHeight() / (kRowHeight + 2.0F))
    );
    switch (match->command) {
    case K::MoveFirst:
      current = 0;
      break;
    case K::MoveLast:
      current = m_rows.size() - 1;
      break;
    case K::MovePageUp:
      current = current > page ? current - page : 0;
      break;
    case K::MovePageDown:
      current = std::min(current + page, m_rows.size() - 1);
      break;
    case K::MoveUp:
      if (current > 0) {
        --current;
      }
      break;
    default:
      current = std::min(current + 1, m_rows.size() - 1);
      break;
    }
    selectRow(current, true);
    return true;
  }
  return false;
}

void luciole::DiskUsageView::doArrange(Renderer& renderer, const LayoutRect& rect) {
  const float paneWidth = std::clamp(rect.width * kListShare, kListMinWidth, kListMaxWidth);
  m_listPane->setFrameSize(paneWidth, 0.0F);
  Flex::doArrange(renderer, rect);
  m_shield->arrange(renderer, {0.0F, 0.0F, width(), height()});
}

void luciole::DiskUsageView::doLayout(Renderer& renderer) {
  const float paneWidth = std::clamp(width() * kListShare, kListMinWidth, kListMaxWidth);
  m_listPane->setFrameSize(paneWidth, 0.0F);
  Flex::doLayout(renderer);
  m_shield->arrange(renderer, {0.0F, 0.0F, width(), height()});
}
