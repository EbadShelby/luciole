#pragma once

#include "browser/job_routing.h"
#include "fs/directory_session.h"

#include <map>
#include <memory>
#include <optional>
#include <vector>

class Button;
class Flex;
class Label;
class OperationJob;
class PageContext;
struct KeyboardEvent;

// Trash, permanent deletion and reporting restored items.
class TrashController {
public:
  explicit TrashController(PageContext& page);

  void trashItems(const std::vector<luciole::DirectoryEntry>& targets);
  // Moves arbitrary native locations to Trash without requiring browser-model selection identity (e.g. Disk Usage).
  // Returns the started job's id, or nullopt if validation failed or the job could not start.
  std::optional<luciole::JobId> trashLocations(std::vector<luciole::Location> sources);
  void restore(const std::vector<luciole::DirectoryEntry>& targets);
  // Permanently deletes `targets` (directly or after confirmation). Returns the started job's id when created.
  std::optional<luciole::JobId> deleteItems(const std::vector<luciole::DirectoryEntry>& targets);
  // Empties Trash, or permanently deletes `selection`, after the user confirms. Returns the prepared job's id.
  std::optional<luciole::JobId> openEmptyTrash(
      std::optional<std::vector<luciole::DirectoryEntry>> selection = std::nullopt, bool trashUnavailable = false
  );
  // With no focused control, Enter cancels the confirmation. Left/Right move focus between its buttons.
  bool key(const KeyboardEvent& event);
  // Owned job changes: sync the confirmation dialog, or report a finished job.
  void trashChanged(OperationJob& job);
  void emptyTrashChanged(OperationJob& job);
  void restoreChanged(OperationJob& job);
  // Frame slot in BrowserPage::prepareFrame() and pumpJobs().
  void onFrame();

private:
  bool canTrashItems(const std::vector<luciole::DirectoryEntry>& targets) const;
  void confirmEmptyTrash();
  void syncEmptyTrash();

  PageContext& m_page;
  // The deletion the confirmation dialog shows, until it is confirmed or the dialog closes.
  std::shared_ptr<OperationJob> m_emptyTrash;
  bool m_emptyTrashDirty = false;
  bool m_trashUnavailable = false;
  // Only the originating page offers a fallback, and navigation retires a deferred offer.
  std::map<luciole::JobId, std::optional<luciole::Location>> m_trashOrigins;
  std::optional<luciole::Location> m_unsupportedOrigin;
  std::vector<luciole::DirectoryEntry> m_unsupportedTargets;
  Label* m_emptyTrashMessage = nullptr;
  Label* m_emptyTrashSize = nullptr;
  Button* m_emptyTrashConfirm = nullptr;
  Flex* m_emptyTrashButtonRow = nullptr;
};
