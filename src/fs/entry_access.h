#pragma once

#include "fs/directory_entries.h"

namespace luciole {
  // The entry's access facts. Read, write and execute that a local listing deferred are checked now with access(2),
  // the call GIO's local backend makes; a missing native path keeps them unknown.
  FileAccess entryAccess(const DirectoryEntry& entry);
  // The supported Trash path is native; an explicit provider negative also rules it out.
  bool trashAvailable(const DirectoryEntry& entry);
  // Namespace eligibility, independent of a particular listing. Device storage/share roots are not items.
  bool permanentDeletionSupported(const Location& location);
  bool permanentDeletionEligible(const DirectoryEntry& entry);
} // namespace luciole
