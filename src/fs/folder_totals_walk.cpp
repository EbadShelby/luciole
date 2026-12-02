#include "fs/folder_totals_walk.h"

#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "fs/parallel_tree_walk.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {
  // Callers see one snapshot per this many items, from whichever thread counted them.
  constexpr std::uint64_t kProgressInterval = 64;

  // Native path of `name` inside `parent`, the same text Location::child() would resolve to.
  void appendChild(std::string& path, std::string_view name) {
    if (!path.ends_with('/')) {
      path += '/';
    }
    path += name;
  }
  // Counts one thread gathered since it last reported; merged into the shared snapshot under the report lock.
  struct Tally {
    std::uint64_t bytes = 0, files = 0, folders = 0, links = 0, other = 0;
    std::uint64_t unavailable = 0, unsupported = 0, changed = 0, sinceReport = 0;
    bool overflow = false;
    std::string error;
  };
  struct Worker : luciole::WalkThread {
    Tally tally;
    // Reused for every entry's path, so naming entries allocates only when a path outgrows it.
    std::string childPath;
  };

  // Counts what the shared traversal lists. Paths are plain strings built only while another selected root can lie
  // below, so a single-root walk never names entries.
  class Walker final : public luciole::TreeWalkVisitor {
  public:
    Walker(
        std::vector<luciole::DirectoryEntry> roots, const luciole::CancelToken& token,
        const std::function<void(const luciole::FolderTotalsSnapshot&)>& progress, luciole::FolderTotalsLimits limits
    )
        : m_roots(std::move(roots)), m_token(token), m_progress(progress), m_limits(limits),
          m_walk(
              *this, token,
              {.items = limits.items,
               .depth = limits.depth,
               .deadline = limits.deadline,
               .threads = limits.parallel ? luciole::WalkThreads::PerCore : luciole::WalkThreads::One}
          ) {
      std::ranges::stable_sort(m_roots, {}, [](const auto& entry) { return entry.location().uri().size(); });
      for (const auto& root : m_roots) {
        if (const auto path = root.location().nativePath()) {
          m_selected.emplace(*path, &root);
        }
      }
      m_result.phase = luciole::FolderTotalsPhase::Running;
    }
    Walker(const Walker&) = delete;
    Walker& operator=(const Walker&) = delete;
    luciole::FolderTotalsSnapshot run() {
      m_progress(m_result);
      Worker worker;
      for (const auto& root : m_roots) {
        if (m_walk.stopped()) {
          break;
        }
        walkRoot(root, worker);
        report(worker.tally);
      }
      m_walk.finish();
      const std::scoped_lock lock(m_reportMutex);
      m_result.limited |= m_walk.limited();
      m_result.changed += m_walk.takeChanges();
      m_result.phase =
          m_token.cancelled() ? luciole::FolderTotalsPhase::Cancelled : luciole::FolderTotalsPhase::Complete;
      m_progress(m_result);
      return m_result;
    }

    std::unique_ptr<luciole::WalkThread> startThread() override { return std::make_unique<Worker>(); }
    void visit(
        luciole::WalkThread& thread, const luciole::FolderTask& listed,
        const std::shared_ptr<const luciole::OpenFolder>& folder, std::string_view name, const struct stat& value
    ) override {
      auto& worker = static_cast<Worker&>(thread);
      if (tracksPaths(listed.depth + 1)) {
        worker.childPath = listed.path;
        appendChild(worker.childPath, name);
      }
      visit(worker, folder, name, value, worker.childPath, listed.depth + 1);
    }
    void failed(luciole::WalkThread& thread, const luciole::FolderTask*, const luciole::FileError& error) override {
      failed(static_cast<Worker&>(thread).tally, error);
    }
    void idle(luciole::WalkThread& thread) override { report(static_cast<Worker&>(thread).tally); }

  private:
    void walkRoot(const luciole::DirectoryEntry& root, Worker& worker) {
      const auto location = root.location();
      try {
        if (!location.isNative() || location.isTrash()) {
          ++worker.tally.unsupported;
          return;
        }
        auto path = *location.nativePath();
        if (seenRoot(path)) {
          return;
        }
        auto pinned = luciole::checkedFd(::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        const auto value = luciole::statFd(pinned.get());
        auto fd = std::make_shared<const luciole::OpenFolder>(std::move(pinned), value, nullptr);
        m_scopeDevice = value.st_dev;
        // Helpers only read these per-root values while this root's stack drains below.
        visit(worker, fd, ".", value, path, 0);
        fd.reset();
        m_walk.drain(worker);
        struct stat current{};
        if (::lstat(path.c_str(), &current) != 0 || !luciole::sameFolderStamp(value, current)) {
          ++worker.tally.changed;
        }
      } catch (const luciole::FileErrorException& error) {
        failed(worker.tally, error.error());
      }
    }
    bool seenRoot(const std::string& path) {
      const std::scoped_lock lock(m_rootsMutex);
      return m_seenRoots.contains(path);
    }
    static void failed(Tally& tally, const luciole::FileError& error) {
      if (error.kind == luciole::FileErrorKind::Cancelled) {
        return;
      }
      if (error.kind == luciole::FileErrorKind::Changed) {
        ++tally.changed;
      } else {
        ++tally.unavailable;
      }
      // Retain only one bounded error regardless of the tree size.
      tally.error = error.message.substr(0, 256);
    }
    static void addBytes(std::uint64_t& total, std::uint64_t delta, bool& overflow) {
      if (delta > std::numeric_limits<std::uint64_t>::max() - total) {
        overflow = true;
      } else {
        total += delta;
      }
    }
    void report(Tally& tally) {
      const std::scoped_lock lock(m_reportMutex);
      addBytes(m_result.bytes, tally.bytes, m_result.overflow);
      m_result.files += tally.files;
      m_result.folders += tally.folders;
      m_result.links += tally.links;
      m_result.other += tally.other;
      m_result.unavailable += tally.unavailable;
      m_result.unsupported += tally.unsupported;
      m_result.changed += tally.changed + m_walk.takeChanges();
      m_result.overflow |= tally.overflow;
      m_result.limited |= m_walk.limited();
      if (!tally.error.empty()) {
        m_result.error = std::move(tally.error);
      }
      tally = {};
      // Inside the lock so snapshots stay monotonic and callers never see two threads at once; a paused
      // transfer parks here and every other thread waits behind it.
      m_progress(m_result);
    }
    void counted(Tally& tally) {
      if (++tally.sinceReport >= kProgressInterval) {
        report(tally);
      }
    }
    void validateRoot(const luciole::DirectoryEntry& root, const struct stat& value) const {
      const auto location = root.location();
      const auto details = luciole::readFileDetails(location, m_token);
      const luciole::GioPtr<GFileInfo> info(g_file_query_info(
          luciole::gioFile(location).get(), "unix::device,unix::inode", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
          luciole::gioCancellable(m_token), nullptr
      ));
      if (m_token.cancelled()) {
        luciole::throwFileError(luciole::FileErrorKind::Cancelled, i18n::tr("common.cancelled-message"));
      }
      if (!info
          || !g_file_info_has_attribute(info.get(), "unix::device")
          || !g_file_info_has_attribute(info.get(), "unix::inode")
          || g_file_info_get_attribute_uint32(info.get(), "unix::device") != value.st_dev
          || g_file_info_get_attribute_uint64(info.get(), "unix::inode") != value.st_ino
          || (root.identity() && root.identity() != details.identity)
          || (root.etag() && root.etag() != details.etag)
          || (root.contentRevision && root.contentRevision != details.contentRevision)) {
        luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("properties.error.source-changed"));
      }
    }
    // Only the first root needs no path below it: every other selected root is longer, so it can only be nested.
    bool tracksPaths(std::size_t depth) const { return depth == 0 || m_selected.size() > 1; }
    // Returns false when `path` is a selected root another walk already counted.
    bool claimSelected(const std::string& path, const struct stat& value) {
      const luciole::DirectoryEntry* root = nullptr;
      {
        const std::scoped_lock lock(m_rootsMutex);
        const auto found = m_selected.find(path);
        if (found == m_selected.end()) {
          return true;
        }
        if (!m_seenRoots.insert(path).second) {
          return false;
        }
        root = found->second;
      }
      validateRoot(*root, value);
      return true;
    }
    // `value` describes `name` inside `parent`; a folder is opened through that pair only when it is listed.
    void visit(
        Worker& worker, const std::shared_ptr<const luciole::OpenFolder>& parent, std::string_view name,
        const struct stat& value, const std::string& path, std::size_t depth
    ) {
      auto& tally = worker.tally;
      if (m_walk.stopped()) {
        return;
      }
      // Another filesystem mounted inside the tree (a drive, a phone, a container layer): count the
      // mountpoint, never descend. Like du -x, so a stray mount can't blow up the total. This returns
      // before the selected-roots bookkeeping below, so an explicitly selected nested mount is still
      // fully walked when its own depth-0 root is processed.
      if (depth != 0 && S_ISDIR(value.st_mode) && value.st_dev != m_rootDev) {
        if (m_walk.reserveItem()) {
          ++tally.folders;
          counted(tally);
        }
        return;
      }
      if (tracksPaths(depth) && !claimSelected(path, value)) {
        return;
      }
      if (m_limits.sameDevice && S_ISDIR(value.st_mode) && value.st_dev != m_scopeDevice) {
        ++tally.unsupported; // Nested filesystem: its contents are never traversed or counted.
        return;
      }
      if (!m_walk.reserveItem()) {
        return;
      }
      if (S_ISDIR(value.st_mode)) {
        if (depth == 0) {
          m_rootDev = value.st_dev;
        }
        if (!m_walk.firstVisit(value)) {
          ++tally.unavailable; // Directory alias/cycle: no duplicate subtree totals.
        } else {
          tally.folders += depth != 0; // Contents exclude the selected root folders.
          m_walk.schedule(
              worker,
              {.parent = parent, .name = std::string(name), .baseline = value, .depth = depth, .path = path, .node = 0}
          );
        }
      } else {
        if (S_ISLNK(value.st_mode)) {
          ++tally.links;
        } else if (S_ISREG(value.st_mode)) {
          ++tally.files;
        } else {
          ++tally.other;
        }
        // Special files have no meaningful content length and are never opened; link target lengths count only
        // when the caller asks, since a transfer recreates a link without writing them.
        if (S_ISREG(value.st_mode) || (S_ISLNK(value.st_mode) && m_limits.linkBytes)) {
          if (value.st_size < 0) {
            ++tally.unavailable;
          } else {
            addBytes(tally.bytes, static_cast<std::uint64_t>(value.st_size), tally.overflow);
          }
        }
      }
      counted(tally);
    }

    std::vector<luciole::DirectoryEntry> m_roots;
    const luciole::CancelToken& m_token;
    const std::function<void(const luciole::FolderTotalsSnapshot&)>& m_progress;
    luciole::FolderTotalsLimits m_limits;
    dev_t m_rootDev = 0;
    dev_t m_scopeDevice = 0;

    std::mutex m_reportMutex;
    luciole::FolderTotalsSnapshot m_result;

    std::mutex m_rootsMutex;
    std::unordered_map<std::string, const luciole::DirectoryEntry*> m_selected;
    std::unordered_set<std::string> m_seenRoots;
    // Last member: its helpers are joined before anything they use is destroyed.
    luciole::ParallelTreeWalk m_walk;
  };
} // namespace

luciole::FolderTotalsSnapshot luciole::walkFolderTotals(
    std::vector<DirectoryEntry> roots, const CancelToken& token,
    const std::function<void(const FolderTotalsSnapshot&)>& progress, FolderTotalsLimits limits
) {
  return Walker(std::move(roots), token, progress, limits).run();
}
