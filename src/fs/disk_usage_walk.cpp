#include "fs/disk_usage_walk.h"

#include "fs/file_error.h"
#include "fs/parallel_tree_walk.h"
#include "fs/posix_fd.h"
#include "fs/storage_kind.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <utility>
#include <vector>

namespace {
  // Callers see one snapshot per this many items, from whichever thread counted them.
  constexpr std::uint64_t kProgressInterval = 128;
  // Node numbers are 32-bit, and the highest one means "no parent".
  constexpr std::size_t kMaxNodes = luciole::kDiskUsageNoParent;

  std::uint64_t allocatedBytes(const struct stat& st) {
    if (st.st_blocks <= 0) {
      return 0;
    }
    const auto blocks = static_cast<std::uint64_t>(st.st_blocks);
    constexpr std::uint64_t kBlockSize = 512ULL;
    if (blocks > std::numeric_limits<std::uint64_t>::max() / kBlockSize) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    return blocks * kBlockSize;
  }

  void addSaturating(std::uint64_t& target, std::uint64_t value, bool& overflow) {
    if (value > std::numeric_limits<std::uint64_t>::max() - target) {
      target = std::numeric_limits<std::uint64_t>::max();
      overflow = true;
    } else {
      target += value;
    }
  }

  // One name of a file with several hard links. Which name holds the size is settled after the scan, because threads
  // reach the names in no fixed order. Every node is on the root's filesystem, so the inode alone identifies a file.
  struct LinkedName {
    ino_t inode;
    std::uint32_t node;
  };

  struct SizedChild {
    std::uint64_t bytes;
    std::string_view name;
    std::uint32_t node;
  };
  using Nodes = luciole::DiskUsageBlocks<luciole::DiskUsageNode>;

  // Counts one thread gathered since it last reported; merged into the shared snapshot under the report lock.
  struct Tally {
    std::uint64_t bytes = 0, files = 0, folders = 0, unavailable = 0, skippedMounts = 0, sinceReport = 0;
    bool overflow = false;
    std::string error;
  };

  struct Worker : luciole::WalkThread {
    Tally tally;
    luciole::DiskUsageNames names;
    std::vector<LinkedName> links;
  };

  // Builds the tree from what the shared traversal lists. A node's number is the item number it reserved, so a
  // folder always has a lower number than its contents.
  class Walker final : public luciole::TreeWalkVisitor {
  public:
    Walker(
        luciole::Location root, const luciole::CancelToken& token,
        const std::function<void(const luciole::DiskUsageSnapshot&)>& progress, luciole::DiskUsageLimits limits,
        luciole::WalkThreads threads
    )
        : m_root(std::move(root)), m_token(token), m_progress(progress),
          m_walk(
              *this, token, {.items = std::min(limits.items, kMaxNodes), .depth = limits.depth, .threads = threads}
          ) {
      m_result.root = m_root;
      m_result.phase = luciole::DiskUsagePhase::Running;
    }
    Walker(const Walker&) = delete;
    Walker& operator=(const Walker&) = delete;

    luciole::DiskUsageSnapshot run() {
      if (!m_root.isNative() || m_root.isTrash() || !m_root.nativePath()) {
        m_result.phase = luciole::DiskUsagePhase::Unsupported;
        m_result.error = i18n::tr("disk-usage.error.not-local");
        return m_result;
      }

      m_progress(m_result);
      const std::string rootPath = *m_root.nativePath();

      luciole::Fd rootFd;
      struct stat rootStat{};
      try {
        rootFd = luciole::checkedFd(::open(rootPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        rootStat = luciole::statFd(rootFd.get());
      } catch (const luciole::FileErrorException& error) {
        m_result.phase = m_token.cancelled() ? luciole::DiskUsagePhase::Cancelled : luciole::DiskUsagePhase::Error;
        m_result.error = error.error().message.substr(0, 256);
        return m_result;
      }

      m_rootDev = rootStat.st_dev;
      auto tree = std::make_shared<luciole::DiskUsageTree>();
      tree->root = m_root;
      struct statvfs vfs{};
      if (::fstatvfs(rootFd.get(), &vfs) == 0 && vfs.f_frsize > 0) {
        const auto frsize = static_cast<std::uint64_t>(vfs.f_frsize);
        tree->filesystemTotalBytes = static_cast<std::uint64_t>(vfs.f_blocks) * frsize;
        tree->filesystemFreeBytes = static_cast<std::uint64_t>(vfs.f_bavail) * frsize;
      }

      Worker worker;
      if (m_walk.reserveItem()) {
        m_walk.firstVisit(rootStat);
        const auto bytes = allocatedBytes(rootStat);
        m_nodes.store(
            0,
            {.text = worker.names.keep(m_root.displayName().value_or(rootPath)),
             .bytes = bytes,
             .parent = luciole::kDiskUsageNoParent,
             .folder = m_folderCount++}
        );
        m_folders.store(0, {});
        addSaturating(worker.tally.bytes, bytes, worker.tally.overflow);
        auto pinned = std::make_shared<const luciole::OpenFolder>(std::move(rootFd), rootStat, nullptr);
        m_walk.schedule(
            worker, {.parent = std::move(pinned), .name = ".", .baseline = rootStat, .depth = 0, .path = {}, .node = 0}
        );
        m_walk.drain(worker);
      }
      m_walk.finish();

      collect(worker, *tree);
      for (const auto& helper : m_walk.helperThreads()) {
        collect(static_cast<Worker&>(*helper), *tree);
      }
      m_nodes.setSize(m_walk.reservedItems());
      m_folders.setSize(m_folderCount.load());
      tree->nodes = std::move(m_nodes);
      tree->folders = std::move(m_folders);
      settleHardLinks(tree->nodes);
      rollUp(*tree);
      listChildren(*tree);

      if (!tree->nodes.empty()) {
        m_result.bytes = tree->nodes[0].bytes;
        m_result.files = tree->folders[0].files;
        m_result.folders = tree->folders[0].folders;
      }
      m_result.changed = m_walk.takeChanges();
      m_result.limited = m_walk.limited();
      m_result.tree = std::move(tree);
      m_result.phase = m_token.cancelled() ? luciole::DiskUsagePhase::Cancelled : luciole::DiskUsagePhase::Complete;
      m_progress(m_result);
      return m_result;
    }

    std::unique_ptr<luciole::WalkThread> startThread() override { return std::make_unique<Worker>(); }

    void visit(
        luciole::WalkThread& thread, const luciole::FolderTask& listed,
        const std::shared_ptr<const luciole::OpenFolder>& folder, std::string_view name, const struct stat& value
    ) override {
      auto& worker = static_cast<Worker&>(thread);
      auto& tally = worker.tally;
      if (value.st_dev != m_rootDev) {
        ++tally.skippedMounts;
        return;
      }
      const bool directory = S_ISDIR(value.st_mode);
      if (directory && !m_walk.firstVisit(value)) {
        ++tally.unavailable; // Directory alias or cycle: no duplicate subtree.
        return;
      }
      const auto item = m_walk.reserveItem();
      if (!item) {
        return;
      }
      const auto index = static_cast<std::uint32_t>(*item);
      luciole::DiskUsageNode node{
          .text = worker.names.keep(name), .bytes = allocatedBytes(value), .parent = listed.node
      };
      // Only the thread listing a folder counts into its record, so these direct counts need no lock.
      auto& parent = m_folders[m_nodes[listed.node].folder];
      auto counted = node.bytes;
      if (directory) {
        node.folder = m_folderCount++;
        m_folders.store(node.folder, {});
        ++parent.folders;
        ++tally.folders;
      } else {
        if (S_ISREG(value.st_mode)) {
          ++parent.files;
          ++tally.files;
        }
        if (value.st_nlink > 1) {
          worker.links.push_back({.inode = value.st_ino, .node = index});
          // Until the owner is settled, progress counts a share per name, which adds up once every name is seen.
          counted /= value.st_nlink;
        }
      }
      m_nodes.store(index, node);
      addSaturating(tally.bytes, counted, tally.overflow);
      if (directory) {
        m_walk.schedule(
            worker,
            {.parent = folder,
             .name = std::string(name),
             .baseline = value,
             .depth = listed.depth + 1,
             .path = {},
             .node = index}
        );
      }
      if (++tally.sinceReport >= kProgressInterval) {
        report(tally);
      }
    }

    void
    failed(luciole::WalkThread& thread, const luciole::FolderTask* task, const luciole::FileError& error) override {
      if (error.kind == luciole::FileErrorKind::Cancelled) {
        return;
      }
      auto& tally = static_cast<Worker&>(thread).tally;
      if (task != nullptr) {
        m_folders[m_nodes[task->node].folder].unreadable = true;
      }
      ++tally.unavailable;
      if (tally.error.empty()) {
        tally.error = error.message.substr(0, 256);
      }
    }

    void idle(luciole::WalkThread& thread) override { report(static_cast<Worker&>(thread).tally); }

  private:
    void report(Tally& tally) {
      const std::scoped_lock lock(m_reportMutex);
      addSaturating(m_result.bytes, tally.bytes, m_result.overflow);
      m_result.files += tally.files;
      m_result.folders += tally.folders;
      m_result.unavailable += tally.unavailable;
      m_result.skippedMounts += tally.skippedMounts;
      m_result.overflow |= tally.overflow;
      if (m_result.error.empty()) {
        m_result.error = std::move(tally.error);
      }
      tally = {};
      // Inside the lock so snapshots stay monotonic and callers never see two threads at once.
      m_progress(m_result);
    }

    void collect(Worker& worker, luciole::DiskUsageTree& tree) {
      report(worker.tally);
      worker.names.moveInto(tree.names);
      std::ranges::move(worker.links, std::back_inserter(m_links));
      worker.links = {};
    }

    // Path order of two different non-folders: compares their ancestors just below the deepest folder holding both.
    static bool pathBefore(const Nodes& nodes, std::uint32_t a, std::uint32_t b) {
      const auto depth = [&nodes](std::uint32_t index) {
        std::size_t levels = 0;
        for (; nodes[index].parent != luciole::kDiskUsageNoParent; index = nodes[index].parent) {
          ++levels;
        }
        return levels;
      };
      auto depthA = depth(a);
      auto depthB = depth(b);
      for (; depthA > depthB; --depthA) {
        a = nodes[a].parent;
      }
      for (; depthB > depthA; --depthB) {
        b = nodes[b].parent;
      }
      while (nodes[a].parent != nodes[b].parent) {
        a = nodes[a].parent;
        b = nodes[b].parent;
      }
      return nodes[a].name() < nodes[b].name();
    }

    // Counts each hard-linked file once, under the first of its paths when compared name by name in byte order, so
    // the same tree always puts the size in the same place whichever thread reached a name first.
    void settleHardLinks(Nodes& nodes) {
      std::ranges::sort(m_links, {}, &LinkedName::inode);
      for (auto first = m_links.begin(); first != m_links.end();) {
        const auto last = std::find_if(first, m_links.end(), [inode = first->inode](const auto& link) {
          return link.inode != inode;
        });
        if (last - first > 1) {
          auto owner = first->node;
          for (auto link = first + 1; link != last; ++link) {
            if (pathBefore(nodes, link->node, owner)) {
              owner = link->node;
            }
          }
          for (auto link = first; link != last; ++link) {
            if (link->node != owner) {
              nodes[link->node].bytes = 0;
            }
          }
        }
        first = last;
      }
      m_links = {};
    }

    // Adds every item's size, and every folder's direct counts, to the folders above it. Parents always have lower
    // numbers than their children, so one pass from the highest number down finishes each folder before its parent.
    void rollUp(luciole::DiskUsageTree& tree) {
      auto& nodes = tree.nodes;
      for (std::size_t i = nodes.size(); i-- > 1;) {
        const auto& node = nodes[i];
        auto& parent = nodes[node.parent];
        addSaturating(parent.bytes, node.bytes, m_result.overflow);
        if (node.directory()) {
          const auto& folder = tree.folders[node.folder];
          auto& above = tree.folders[parent.folder];
          above.files += folder.files;
          above.folders += folder.folders;
        }
      }
    }

    // Fills each folder's child list, largest first. Every non-root node is exactly one child reference.
    void listChildren(luciole::DiskUsageTree& tree) {
      auto& nodes = tree.nodes;
      auto& folders = tree.folders;
      const std::size_t count = nodes.size();
      for (std::size_t i = 1; i < count; ++i) {
        ++folders[nodes[nodes[i].parent].folder].childCount;
      }
      // firstChild starts one past each folder's range and counts down while children are placed, which saves a
      // separate cursor per node.
      std::uint32_t offset = 0;
      for (std::size_t f = 0; f < folders.size(); ++f) {
        offset += folders[f].childCount;
        folders[f].firstChild = offset;
      }
      tree.children.resize(count > 0 ? count - 1 : 0);
      for (std::size_t i = count; i-- > 1;) {
        auto& parent = folders[nodes[nodes[i].parent].folder];
        tree.children[--parent.firstChild] = static_cast<std::uint32_t>(i);
      }
      // Sorted through a compact copy of each child's size and name: sizes are whole disk blocks, so ties are
      // common, and comparing through the nodes would jump across the whole tree for every comparison.
      std::vector<SizedChild> sorted;
      for (std::size_t f = 0; f < folders.size(); ++f) {
        const auto first = tree.children.begin() + folders[f].firstChild;
        const auto last = first + folders[f].childCount;
        sorted.clear();
        for (auto child = first; child != last; ++child) {
          sorted.push_back({.bytes = nodes[*child].bytes, .name = nodes[*child].name(), .node = *child});
        }
        std::ranges::sort(sorted, [](const SizedChild& a, const SizedChild& b) {
          return a.bytes != b.bytes ? a.bytes > b.bytes : a.name < b.name;
        });
        std::ranges::transform(sorted, first, &SizedChild::node);
      }
    }

    luciole::Location m_root;
    const luciole::CancelToken& m_token;
    const std::function<void(const luciole::DiskUsageSnapshot&)>& m_progress;
    dev_t m_rootDev = 0;
    Nodes m_nodes;
    luciole::DiskUsageBlocks<luciole::DiskUsageFolder> m_folders;
    std::atomic<std::uint32_t> m_folderCount = 0;
    std::vector<LinkedName> m_links;

    std::mutex m_reportMutex;
    luciole::DiskUsageSnapshot m_result;
    // Last member: its helpers are joined before anything they use is destroyed.
    luciole::ParallelTreeWalk m_walk;
  };
} // namespace

luciole::DiskUsageSnapshot luciole::walkDiskUsage(
    const Location& root, const CancelToken& token, const std::function<void(const DiskUsageSnapshot&)>& progress,
    DiskUsageLimits limits
) {
  // Someone is waiting for this scan, so on solid-state storage it uses enough threads to keep the disk busy on a
  // cold cache. A spinning disk would seek between them instead, and unknown storage keeps the usual count.
  const auto path = root.nativePath();
  const auto threads =
      path && storageKind(*path) == StorageKind::SolidState ? WalkThreads::OverlapDiskReads : WalkThreads::PerCore;
  return Walker(root, token, progress, limits, threads).run();
}
