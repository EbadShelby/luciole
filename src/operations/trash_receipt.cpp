#include "operations/trash_receipt.h"

#include "fs/file_error.h"
#include "fs/gio_ptr.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"
#include "operations/history_mount.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace {
  constexpr std::string_view kInfoSuffix = ".trashinfo";
  // A record holds one percent-encoded path and a date.
  constexpr std::size_t kInfoLimit = std::size_t{4} * PATH_MAX;

  [[noreturn]] void changed() {
    luciole::throwFileError(
        luciole::FileErrorKind::Changed, i18n::tr("operations.trash-receipt.item-changed-history-is-unavailable")
    );
  }
  [[noreturn]] void unrecorded() {
    luciole::throwFileError(
        luciole::FileErrorKind::Unsupported, i18n::tr("operations.trash-receipt.could-not-find-item-in-trash")
    );
  }
  luciole::Fd openFolder(const std::filesystem::path& path) {
    return luciole::checkedFd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  }
  struct stat named(int parent, const std::string& name) {
    struct stat value{};
    if (::fstatat(parent, name.c_str(), &value, AT_SYMLINK_NOFOLLOW) != 0) {
      luciole::throwErrno(errno);
    }
    return value;
  }
  // Ignores ctime and the link count: moving one hard link changes them for its other names.
  bool sameItem(const struct stat& a, const struct stat& b) {
    return luciole::sameIdentity(a, b)
        && a.st_mode == b.st_mode
        && a.st_uid == b.st_uid
        && a.st_gid == b.st_gid
        // Directory index allocation can change without a namespace edit (for example on NTFS-3G).
        && (S_ISDIR(a.st_mode) || a.st_size == b.st_size)
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec
        && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
  }
  std::string readInfo(const std::string& path) {
    const auto file = luciole::checkedFd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!S_ISREG(luciole::statFd(file.get()).st_mode)) {
      unrecorded();
    }
    std::string result;
    std::array<char, 4096> buffer{};
    for (;;) {
      const auto count = ::read(file.get(), buffer.data(), buffer.size());
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        luciole::throwErrno(errno);
      }
      if (count == 0) {
        return result;
      }
      result.append(buffer.data(), static_cast<std::size_t>(count));
      if (result.size() > kInfoLimit) {
        unrecorded();
      }
    }
  }
  // The original name a Trash record gives; its folder may be relative to the drive's top folder.
  std::string recordedName(const std::string& info) {
    const std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> key(g_key_file_new(), &g_key_file_unref);
    if (!g_key_file_load_from_data(key.get(), info.data(), info.size(), G_KEY_FILE_NONE, nullptr)) {
      unrecorded();
    }
    const luciole::GString encoded(g_key_file_get_string(key.get(), "Trash Info", "Path", nullptr));
    const luciole::GString decoded(encoded ? g_uri_unescape_string(encoded.get(), nullptr) : nullptr);
    if (!decoded) {
      unrecorded();
    }
    return std::filesystem::path(decoded.get()).filename().native();
  }
  std::string descriptorTarget(int fd) {
    std::array<char, PATH_MAX> target{};
    const auto length = ::readlink(std::format("/proc/self/fd/{}", fd).c_str(), target.data(), target.size());
    if (length < 0) {
      luciole::throwErrno(errno);
    }
    if (static_cast<std::size_t>(length) == target.size()) {
      unrecorded();
    }
    return {target.data(), static_cast<std::size_t>(length)};
  }

  struct RestorePaths {
    luciole::Fd trash, parent;
    std::string trashedName, originalName;
  };
  RestorePaths openRestorePaths(const luciole::TrashRecord& record) {
    const std::filesystem::path original(*record.original.nativePath());
    const std::filesystem::path trashed(record.trashedPath);
    RestorePaths paths{
        .trash = openFolder(trashed.parent_path()),
        .parent = openFolder(original.parent_path()),
        .trashedName = trashed.filename().native(),
        .originalName = original.filename().native()
    };
    if (!luciole::sameIdentity(record.parent, luciole::statFd(paths.parent.get()))
        || !sameItem(record.item, named(paths.trash.get(), paths.trashedName))
        || readInfo(record.infoPath) != record.info) {
      changed();
    }
    struct stat occupant{};
    if (::fstatat(paths.parent.get(), paths.originalName.c_str(), &occupant, AT_SYMLINK_NOFOLLOW) == 0) {
      luciole::throwFileError(
          luciole::FileErrorKind::Exists,
          i18n::tr(
              "operations.trash-receipt.name-is-taken", "name",
              record.original.displayName().value_or(paths.originalName)
          )
      );
    }
    if (errno != ENOENT) {
      luciole::throwErrno(errno);
    }
    return paths;
  }
} // namespace

bool luciole::TrashReceipt::undoable() const { return std::ranges::any_of(m_records, &TrashRecord::trashed); }

bool luciole::TrashReceipt::usesMount(const HistoryMount& mount) const {
  return std::ranges::any_of(m_records, [&](const TrashRecord& record) {
    return mount.contains(record.original)
        || (record.trashed() && mount.contains(Location::fromPath(record.trashedPath)));
  });
}

luciole::TrashRecord luciole::TrashReceipt::capture(const Location& original, int parent, int item) {
  const auto trashedPath = descriptorTarget(item);
  const std::filesystem::path path(trashedPath);
  if (!path.is_absolute() || path.parent_path().filename() != "files") {
    unrecorded();
  }
  const auto folder = openFolder(path.parent_path());
  const auto current = statFd(item);
  if (!sameItem(current, named(folder.get(), path.filename().native()))) {
    unrecorded();
  }
  const auto infoPath =
      (path.parent_path().parent_path() / "info" / (path.filename().native() + std::string(kInfoSuffix))).native();
  auto info = readInfo(infoPath);
  if (recordedName(info) != std::filesystem::path(*original.nativePath()).filename().native()) {
    unrecorded();
  }
  return {
      .original = original,
      .parent = statFd(parent),
      .item = current,
      .trashedPath = trashedPath,
      .infoPath = infoPath,
      .info = std::move(info)
  };
}

void luciole::TrashReceipt::checkRestorable(const TrashRecord& record) { (void)openRestorePaths(record); }

luciole::TrashRecord luciole::TrashReceipt::restore(const TrashRecord& record, bool& cleanupFailed) {
  const auto paths = openRestorePaths(record);
  if (renameNoReplace(paths.trash.get(), paths.trashedName.c_str(), paths.parent.get(), paths.originalName.c_str())
      != 0) {
    throwErrno(errno);
  }
  cleanupFailed = ::unlink(record.infoPath.c_str()) != 0 && errno != ENOENT;
  auto restored = record;
  restored.trashedPath.clear();
  restored.infoPath.clear();
  restored.info.clear();
  return restored;
}

void luciole::TrashReceipt::checkRestored(const TrashRecord& record, int parent, int item) {
  if (!sameIdentity(record.parent, statFd(parent)) || !sameItem(record.item, statFd(item))) {
    changed();
  }
}
