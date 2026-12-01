#pragma once

#include "browser/job_routing.h"
#include "fs/cancel_token.h"
#include "fs/disk_usage.h"
#include "fs/location.h"
#include "render/scene/node.h"
#include "ui/controls/disk_usage_chart.h"

#include <memory>
#include <optional>
#include <string>

namespace luciole {
  class DiskUsageView;
  class FileIconCache;
} // namespace luciole

struct KeyboardEvent;
class PageContext;
class Renderer;
class TrashController;

// Full-page Disk Usage Analyzer overlay: scans a native folder, displays treemap/sunburst + ranked list,
// navigates into folders, and delegates deletions to TrashController with automatic rescan.
class DiskUsageController {
public:
  DiskUsageController(PageContext& page, luciole::FileIconCache& icons, TrashController& trash);
  ~DiskUsageController();

  void open(const luciole::Location& location);
  void onFrame();
  void close();
  bool open() const { return m_view != nullptr; }
  bool key(const KeyboardEvent& event);
  void layout(Renderer& renderer, LayoutRect bounds);
  void onTrashFinished(luciole::JobId jobId);
  // A page job changed: refresh whether removal is allowed.
  void jobsChanged();
  // Shows a status message inside the overlay, which hides the page's status bar.
  void notice(std::string message);
  // Mouse Back and Forward buttons while the overlay is open.
  void navigateHistory(bool back);

private:
  void startScan(const luciole::Location& location);
  void rescan();
  void openInTab(const luciole::Location& location);
  // Opens the file's folder in the tab with the file selected, then closes the overlay.
  void revealFile(const luciole::Location& location);
  void copyPath(const luciole::Location& location);
  void removeItem(const luciole::Location& location, bool permanent);
  void showContextMenu(const luciole::Location& location, bool directory, float sceneX, float sceneY);
  void deferClose();
  void sync();

  PageContext& m_page;
  luciole::FileIconCache& m_icons;
  TrashController& m_trash;
  luciole::DiskUsageService m_service;
  std::optional<luciole::Location> m_root;
  luciole::DiskUsageView* m_view = nullptr;
  luciole::DiskUsageChartMode m_chartMode = luciole::DiskUsageChartMode::Sunburst;
  bool m_wanted = false;
  bool m_dirty = false;
  std::optional<luciole::JobId> m_pendingRemoveJob;
  // Identity lookup in front of a permanent deletion.
  luciole::CancelToken m_removalQuery;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
};
