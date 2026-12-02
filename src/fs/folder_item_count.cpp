#include "fs/folder_item_count.h"

#include "fs/file_error.h"
#include "fs/native_listing.h"
#include "fs/parallel_tree_walk.h"
#include "i18n/i18n.h"

#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
  struct DirCloser {
    void operator()(DIR* dir) const { ::closedir(dir); }
  };

  struct stat statOpen(int fd) {
    struct stat value{};
    if (::fstat(fd, &value) != 0) {
      luciole::throwErrno(errno);
    }
    return value;
  }

  bool isDirectory(int folder, const dirent& item) {
    if (item.d_type != DT_UNKNOWN) {
      return item.d_type == DT_DIR;
    }
    struct stat value{};
    return ::fstatat(folder, item.d_name, &value, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(value.st_mode);
  }

  // listNativeFolder() hides a mount root's lost+found only when root owns that folder.
  bool hiddenLostFound(int folder, const struct stat& info, std::string_view name) {
    if (name != "lost+found") {
      return false;
    }
    struct stat parent{};
    struct stat value{};
    const bool mountRoot = ::fstatat(folder, "..", &parent, 0) == 0 && parent.st_dev != info.st_dev;
    return mountRoot
        && ::fstatat(folder, "lost+found", &value, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISDIR(value.st_mode)
        && value.st_uid == 0
        && value.st_gid == 0;
  }
} // namespace

luciole::FolderItemCount
luciole::countFolderItems(const DirectoryEntry& folder, FolderItemRules rules, const CancelToken& token) {
  const auto path = folder.location().nativePath();
  if (!path) {
    throwFileError(FileErrorKind::Unsupported, i18n::tr("fs.folder-item-count.not-a-local-folder"));
  }
  // O_DIRECTORY: a folder replaced by a FIFO fails here instead of blocking the worker.
  const int fd = ::open(path->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throwErrno(errno);
  }
  const std::unique_ptr<DIR, DirCloser> dir(::fdopendir(fd));
  if (!dir) {
    const int code = errno;
    ::close(fd);
    throwErrno(code);
  }
  const auto before = statOpen(fd);
  if (const auto identity = folder.identity();
      identity && *identity != localFileIdentity(before.st_dev, before.st_ino)) {
    throwFileError(FileErrorKind::Changed, i18n::tr("fs.folder-item-count.folder-was-replaced"));
  }
  const auto hiddenNames = rules.hidden ? std::unordered_set<std::string>{} : readHiddenNames(fd);
  FolderItemCount result;
  for (;;) {
    // An atomic read per name; readdir already fetches names in batches.
    if (token.cancelled()) {
      throwFileError(FileErrorKind::Cancelled, i18n::tr("common.cancelled-sentence"));
    }
    errno = 0;
    const dirent* item = ::readdir(dir.get());
    if (!item) {
      if (errno != 0) {
        throwErrno(errno);
      }
      break;
    }
    const std::string_view name = item->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    if (!rules.hidden
        && (name.starts_with('.') || hiddenNames.contains(item->d_name) || hiddenLostFound(fd, before, name))) {
      continue;
    }
    // Matches isEditorBackup(): a folder named with a trailing tilde is never a backup.
    if (!rules.backups && name.ends_with('~') && !isDirectory(fd, *item)) {
      continue;
    }
    ++result.items;
  }
  result.changed = !sameFolderStamp(before, statOpen(fd));
  return result;
}
