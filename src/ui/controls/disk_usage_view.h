#pragma once

#include "fs/disk_usage.h"
#include "thumbnails/file_icon_cache.h"
#include "ui/controls/disk_usage_chart.h"
#include "ui/controls/flex.h"
#include "ui/controls/virtual_list_view.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class Button;
class InputArea;
class Label;
class Segmented;
class Spinner;

namespace luciole {
  class DiskUsageView final : public Flex {
  public:
    struct Callbacks {
      std::function<void()> close;
      std::function<void()> rescan;
      std::function<void()> cancel;
      std::function<void(const Location&)> openFolder;
      std::function<void(const Location&, bool permanent)> removeItem;
      std::function<void(const Location&, bool directory, float sceneX, float sceneY)> contextMenu;
      std::function<void(DiskUsageChartMode)> chartModeChanged;
      std::function<void(const Location&)> revealFile;
      std::function<void(const Location&)> copyPath;
    };

    DiskUsageView(FileIconCache& icons, DiskUsageChartMode initialMode, Callbacks callbacks);
    ~DiskUsageView() override;

    void sync(const DiskUsageSnapshot& snapshot);
    void reanchorTo(const Location& preferredFolder);
    bool key(std::uint32_t symbol, std::uint32_t modifiers);
    InputArea* focusArea() const noexcept { return m_focusArea; }
    std::optional<Location> currentLocation() const;
    // Message shown in the footer while nothing is hovered, e.g. the outcome of a removal.
    void setNotice(std::string text);
    // Disables Move to Trash and Delete while another file operation runs.
    void setRemovalEnabled(bool enabled);
    // Returns false when nothing was selected.
    bool clearSelection();
    // Back or Forward through the folders visited in this view; false when there is nowhere to go.
    bool navigateHistory(bool back);

  private:
    class Adapter;

    void setCurrentNode(std::uint32_t nodeIndex);
    void navigateUp();
    // Opens `nodeIndex` as a user navigation, recorded for Back and Forward.
    void visit(std::uint32_t nodeIndex);
    // The folder at `location`, or its closest scanned ancestor, or the root.
    std::uint32_t nearestFolder(const Location& location) const;
    void selectRow(std::size_t row, bool ensureVisible = false);
    void selectNode(std::uint32_t nodeIndex);
    void ensureRowVisible(std::size_t row);
    void activateRow(std::size_t row);
    // Enters a folder and selects its first row, or reveals a file in the browser.
    void activateNode(std::uint32_t nodeIndex);
    // Row of the current folder's child that contains `nodeIndex`.
    std::optional<std::size_t> rowOf(std::uint32_t nodeIndex) const;
    void showSelectionContextMenu();
    void rebuildCrumbs();
    void syncInfo();
    void syncStatus();
    void syncButtons();
    void showNodeContextMenu(std::uint32_t nodeIndex, float sceneX, float sceneY);
    void doArrange(Renderer& renderer, const LayoutRect& rect) override;
    void doLayout(Renderer& renderer) override;
    Callbacks m_callbacks;
    std::unique_ptr<Adapter> m_adapter;
    DiskUsageSnapshot m_snapshot;
    std::shared_ptr<const DiskUsageTree> m_tree;
    std::uint32_t m_currentNode = 0;
    std::vector<std::uint32_t> m_rows;
    std::optional<std::uint32_t> m_selectedNode;
    std::optional<std::uint32_t> m_hoveredNode;
    void buildFooter();
    std::optional<Location> m_pendingAnchor;
    std::uint64_t m_listRevision = 0;
    std::string m_notice;
    bool m_removalEnabled = true;
    std::vector<Location> m_back;
    std::vector<Location> m_forward;

    InputArea* m_shield = nullptr;
    InputArea* m_focusArea = nullptr;
    Label* m_title = nullptr;
    Label* m_info = nullptr;
    Label* m_statusText = nullptr;
    Label* m_selectionLabel = nullptr;
    Label* m_emptyTitle = nullptr;
    Label* m_emptyDetail = nullptr;
    Spinner* m_spinner = nullptr;
    Segmented* m_modeSwitch = nullptr;
    Button* m_rescan = nullptr;
    Button* m_cancel = nullptr;
    Button* m_up = nullptr;
    Button* m_openFolder = nullptr;
    Button* m_trashButton = nullptr;
    Flex* m_crumbs = nullptr;
    Flex* m_bodyRow = nullptr;
    Flex* m_listPane = nullptr;
    Flex* m_emptyPane = nullptr;
    Flex* m_selectionActions = nullptr;
    Flex* m_statusBar = nullptr;
    VirtualListView* m_list = nullptr;
    DiskUsageChart* m_chart = nullptr;
  };
} // namespace luciole
