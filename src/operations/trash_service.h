#pragma once

#include "fs/directory_entries.h"
#include "fs/file_error.h"
#include "fs/location.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace luciole {
  class TrashReceipt;
  enum class TrashStatus { Idle, Preparing, Ready, Trashing, Restoring, Finished, Error, Cancelled };
  enum class TrashOutcome { Trashed, Restored, Failed, Cancelled };
  struct TrashResult {
    Location source;
    TrashOutcome outcome = TrashOutcome::Cancelled;
    std::optional<FileError> error;
    // Only an unsupported native Trash move whose original item can still be identified safely.
    std::optional<DirectoryEntry> deletionCandidate = std::nullopt;
  };
  struct TrashSnapshot {
    TrashStatus status = TrashStatus::Idle;
    std::vector<TrashResult> results;
    std::optional<FileError> error;
  };

  // Preparation pins native entries and their containing folders before any move.
  class TrashService {
  public:
    TrashService();
    ~TrashService();
    TrashService(const TrashService&) = delete;
    TrashService& operator=(const TrashService&) = delete;
    bool prepare(const Location& parent, std::vector<Location> sources);
    // Native drag payloads can span containing folders; preparation pins each one before any move.
    bool prepare(std::vector<Location> sources);
    bool trash();
    // Undo restores the items still in Trash; once all are restored, Redo moves them back to Trash. Every item is
    // checked before the first one moves.
    bool replay(std::shared_ptr<const TrashReceipt> receipt);
    // What the finished run can undo or redo: only items confirmed in Trash. Null when one of them could not be found
    // there, so Undo never quietly misses an item.
    std::shared_ptr<const TrashReceipt> takeReceipt();
    void cancel();
    bool busy() const;
    bool canTrash() const;
    std::size_t completed() const;
    const TrashSnapshot& snapshot() const;
    void setChangedCallback(std::function<void()> callback);

  private:
    bool restore(std::shared_ptr<const TrashReceipt> receipt);
    bool trashAgain(std::shared_ptr<const TrashReceipt> receipt);
    bool prepareSources(const std::optional<Location>& parent, std::vector<Location> sources);
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
