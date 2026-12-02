#pragma once

#include "fs/cancel_token.h"
#include "fs/directory_entries.h"

#include <cstdint>

namespace luciole {
  // The names a folder's listing shows, so a count matches what opening the folder lists.
  struct FolderItemRules {
    bool hidden = true;  // Dot names, names in the folder's .hidden file and a mount root's lost+found.
    bool backups = true; // Editor backups such as notes.txt~.
    bool operator==(const FolderItemRules&) const = default;
  };
  struct FolderItemCount {
    std::uint64_t items = 0;
    // The folder changed while it was read, so the count may be off.
    bool changed = false;
  };
  // Worker entry point: counts what a local folder directly holds from its names alone, without reading anything
  // about each item. Throws a FileError when the folder can't be read, is no longer the listed folder, or `token` is
  // cancelled.
  FolderItemCount countFolderItems(const DirectoryEntry& folder, FolderItemRules rules, const CancelToken& token);
} // namespace luciole
