#pragma once

#include "fs/cancel_token.h"
#include "fs/location.h"

#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace luciole {
  class HistoryMount;

  // Where one item was and where Trash keeps it. Holds no descriptors, so history never keeps a drive busy.
  struct TrashRecord {
    Location original;
    struct stat parent;
    // The item as last seen, in Trash or restored.
    struct stat item;
    // Empty while the item is restored.
    std::string trashedPath, infoPath, info;
    bool trashed() const { return !trashedPath.empty(); }
  };

  // Immutable proof of the items one Move to Trash moved. Items leave or enter Trash one at a time, so a stopped Undo
  // leaves a receipt with both kinds.
  class TrashReceipt {
  public:
    explicit TrashReceipt(std::vector<TrashRecord> records) : m_records(std::move(records)) {}
    const std::vector<TrashRecord>& records() const { return m_records; }
    // Undo applies while any item is still in Trash; Redo once every item is restored.
    bool undoable() const;
    bool usesMount(const HistoryMount& mount) const;

    // Worker-only. `item` was opened before the move, so it names the item wherever Trash put it. Throws when that
    // place is not a Trash folder with a record for the item.
    static TrashRecord capture(const Location& original, int parent, int item);
    // Worker-only. Throws unless the item can return to its original name.
    static void checkRestorable(const TrashRecord& record);
    // Worker-only. Rechecks, then moves the item back without replacing anything. Throws when the item did not move.
    // `cleanupFailed` reports a restored item whose Trash record could not be removed.
    static TrashRecord restore(const TrashRecord& record, bool& cleanupFailed);
    // Worker-only. Throws unless the restored item is unchanged in its original folder.
    static void checkRestored(const TrashRecord& record, int parent, int item);

  private:
    std::vector<TrashRecord> m_records;
  };
} // namespace luciole
