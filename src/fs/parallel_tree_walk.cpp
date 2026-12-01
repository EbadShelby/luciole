#include "fs/parallel_tree_walk.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <dirent.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace {
  // Small folders finish before a helper thread could start, so only trees past this size are shared.
  constexpr std::size_t kParallelAfterItems = 4096;
  // Each queued folder pins its parent's descriptor; past this a thread walks the next folder itself, depth first.
  constexpr std::size_t kMaxQueuedFolders = 256;
  // Warm trees are bound by kernel CPU time. One thread per physical core (half the SMT siblings) keeps the total
  // CPU time of a single-threaded walk; more threads mostly add lock contention in the kernel.
  constexpr unsigned kMaxPerCoreThreads = 8;
  // On a cold cache most threads wait for metadata reads; past two per logical CPU, solid-state storage gains little.
  constexpr unsigned kMaxOverlapThreads = 32;
  // Same size glibc's readdir() uses, but reused per depth instead of allocated per folder.
  constexpr std::size_t kListingBufferBytes = 32 * 1024;
  // With 64-bit file offsets, both supported libcs use the Linux getdents64 record layout.
  static_assert(offsetof(dirent, d_reclen) == 16 && offsetof(dirent, d_name) == 19);

  unsigned walkThreads(luciole::WalkThreads threads) {
    const auto logical = std::max(std::thread::hardware_concurrency(), 1U);
    switch (threads) {
    case luciole::WalkThreads::One:
      return 1;
    case luciole::WalkThreads::PerCore:
      return std::clamp(logical / 2, 1U, kMaxPerCoreThreads);
    case luciole::WalkThreads::OverlapDiskReads:
      return std::min(logical * 2, kMaxOverlapThreads);
    }
    return 1;
  }
} // namespace

bool luciole::sameFolderStamp(const struct stat& a, const struct stat& b) {
  return sameIdentity(a, b)
      && a.st_mtim.tv_sec == b.st_mtim.tv_sec
      && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
      && a.st_ctim.tv_sec == b.st_ctim.tv_sec
      && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec
      && a.st_size == b.st_size;
}

luciole::OpenFolder::~OpenFolder() {
  struct stat current{};
  if (m_changes && (::fstat(m_fd.get(), &current) != 0 || !sameFolderStamp(m_baseline, current))) {
    m_changes->fetch_add(1, std::memory_order_relaxed);
  }
}

std::size_t luciole::ParallelTreeWalk::DirectoryKeyHash::operator()(const std::pair<dev_t, ino_t>& key) const noexcept {
  return std::hash<std::uint64_t>{}(key.second ^ (static_cast<std::uint64_t>(key.first) << 32U));
}

luciole::ParallelTreeWalk::ParallelTreeWalk(
    TreeWalkVisitor& visitor, const CancelToken& token, ParallelTreeWalkLimits limits
)
    : m_visitor(visitor), m_token(token), m_limits(limits), m_maxHelpers(walkThreads(limits.threads) - 1) {}

luciole::ParallelTreeWalk::~ParallelTreeWalk() {
  m_failed.store(true);
  stopHelpers();
}

void luciole::ParallelTreeWalk::finish() {
  stopHelpers();
  // Only listing needs these; the caller may still build large results after this returns. The calling thread's
  // buffers belong to the caller and stay until it goes away.
  m_directories = {};
  for (const auto& thread : m_helperThreads) {
    thread->m_buffers.clear();
  }
  if (m_failure) {
    std::rethrow_exception(m_failure);
  }
}

bool luciole::ParallelTreeWalk::interrupted() {
  if (m_token.cancelled() || m_failed.load(std::memory_order_relaxed)) {
    return true;
  }
  if (m_limits.deadline && std::chrono::steady_clock::now() >= *m_limits.deadline) {
    markLimited();
    return true;
  }
  return false;
}

bool luciole::ParallelTreeWalk::stopped() {
  if (interrupted()) {
    return true;
  }
  if (m_items.load(std::memory_order_relaxed) >= m_limits.items) {
    markLimited();
    return true;
  }
  return false;
}

std::optional<std::size_t> luciole::ParallelTreeWalk::reserveItem() {
  const auto item = m_items.fetch_add(1, std::memory_order_relaxed);
  if (item < m_limits.items) {
    return item;
  }
  markLimited();
  return std::nullopt;
}

bool luciole::ParallelTreeWalk::firstVisit(const struct stat& value) {
  const std::scoped_lock lock(m_directoriesMutex);
  return m_directories.emplace(value.st_dev, value.st_ino).second;
}

void luciole::ParallelTreeWalk::schedule(WalkThread& thread, FolderTask task) {
  if (task.depth >= m_limits.depth) {
    markLimited();
    return;
  }
  if (task.depth != 0 && m_items.load(std::memory_order_relaxed) >= kParallelAfterItems) {
    std::unique_lock lock(m_queueMutex);
    if (m_queue.size() < kMaxQueuedFolders) {
      m_queue.push_back(std::move(task));
      addHelper(lock);
      lock.unlock();
      m_queueChanged.notify_one();
      return;
    }
  }
  list(thread, task);
}

void luciole::ParallelTreeWalk::addHelper(const std::unique_lock<std::mutex>&) {
  if (m_finished || m_helpers.size() >= m_maxHelpers || m_queue.size() <= m_idleHelpers) {
    return;
  }
  auto& thread = *m_helperThreads.emplace_back(m_visitor.startThread());
  try {
    m_helpers.emplace_back([this, &thread] { help(thread); });
  } catch (const std::system_error&) {
    m_helperThreads.pop_back();
    m_maxHelpers = m_helpers.size(); // No more threads available: the existing ones finish the walk.
  }
}

void luciole::ParallelTreeWalk::list(WalkThread& thread, const FolderTask& task) {
  try {
    listChildren(thread, task);
  } catch (const FileErrorException& error) {
    m_visitor.failed(thread, &task, error.error());
  }
}

// Only an entry found past the item limit marks the walk limited, so a folder at the limit is still listed.
void luciole::ParallelTreeWalk::listChildren(WalkThread& thread, const FolderTask& task) {
  if (interrupted()) {
    return;
  }
  auto opened =
      checkedFd(::openat(task.parent->get(), task.name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  // The folder was stat'ed by name before opening; refuse to count whatever replaced it in between, which could even
  // be another filesystem.
  if (!sameIdentity(task.baseline, statFd(opened.get()))) {
    m_changes.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const auto folder = std::make_shared<const OpenFolder>(std::move(opened), task.baseline, &m_changes);
  if (thread.m_buffers.size() <= thread.m_level) {
    thread.m_buffers.push_back(std::make_unique<std::byte[]>(kListingBufferBytes));
  }
  std::byte* buffer = thread.m_buffers[thread.m_level].get();
  ++thread.m_level;
  const struct LevelGuard {
    std::size_t& level;
    ~LevelGuard() { --level; }
  } guard{thread.m_level};
  while (!interrupted()) {
    const auto filled = ::syscall(SYS_getdents64, folder->get(), buffer, kListingBufferBytes);
    if (filled <= 0) {
      if (filled < 0) {
        m_visitor.failed(thread, &task, errnoError(errno));
      }
      break;
    }
    for (ssize_t offset = 0; offset < filled;) {
      const auto* item = reinterpret_cast<const struct dirent*>(buffer + offset);
      offset += item->d_reclen;
      const std::string_view name(item->d_name);
      if (name == "." || name == "..") {
        continue;
      }
      if (stopped()) {
        return;
      }
      struct stat value{};
      if (::fstatat(folder->get(), item->d_name, &value, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) != 0) {
        m_visitor.failed(thread, nullptr, errnoError(errno));
        continue;
      }
      try {
        m_visitor.visit(thread, task, folder, name, value);
      } catch (const FileErrorException& error) {
        m_visitor.failed(thread, nullptr, error.error());
      }
    }
  }
}

void luciole::ParallelTreeWalk::drain(WalkThread& thread) {
  std::unique_lock lock(m_queueMutex);
  while (true) {
    if (m_queue.empty()) {
      if (m_active == 0) {
        m_queueChanged.notify_all();
        return;
      }
      ++m_idleHelpers;
      m_queueChanged.wait(lock, [this] { return !m_queue.empty() || m_active == 0; });
      --m_idleHelpers;
      continue;
    }
    auto task = std::move(m_queue.back());
    m_queue.pop_back();
    ++m_active;
    lock.unlock();
    list(thread, task);
    lock.lock();
    --m_active;
  }
}

// A helper drains each root's stack and then waits for the next root, until the walk ends.
void luciole::ParallelTreeWalk::help(WalkThread& thread) {
  try {
    std::unique_lock lock(m_queueMutex);
    while (!m_finished) {
      if (m_queue.empty()) {
        ++m_idleHelpers;
        m_queueChanged.wait(lock, [this] { return m_finished || !m_queue.empty(); });
        --m_idleHelpers;
        continue;
      }
      auto task = std::move(m_queue.back());
      m_queue.pop_back();
      ++m_active;
      lock.unlock();
      list(thread, task);
      lock.lock();
      // Publish before going idle: the walk may end as soon as no thread is active.
      if (m_queue.empty()) {
        lock.unlock();
        m_visitor.idle(thread);
        lock.lock();
      }
      if (--m_active == 0 && m_queue.empty()) {
        m_queueChanged.notify_all();
      }
    }
  } catch (...) {
    // Anything but a file error is a bug or exhaustion; stop the walk and rethrow it on the caller's thread.
    const std::scoped_lock lock(m_queueMutex);
    if (!m_failure) {
      m_failure = std::current_exception();
    }
    m_failed.store(true);
    --m_active;
    m_queueChanged.notify_all();
  }
}

void luciole::ParallelTreeWalk::stopHelpers() {
  std::vector<std::jthread> helpers;
  {
    const std::scoped_lock lock(m_queueMutex);
    m_finished = true;
    helpers = std::move(m_helpers);
  }
  m_queueChanged.notify_all();
  // Joined outside the lock, which the finishing helpers still take.
}
