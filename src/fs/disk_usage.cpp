#include "fs/disk_usage.h"

#include "fs/background_job.h"
#include "fs/disk_usage_walk.h"
#include "fs/heap_trim.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <cstring>
#include <glib.h>
#include <iterator>
#include <limits>
#include <mutex>
#include <utility>

namespace {
  struct Progress {
    std::mutex mutex;
    luciole::DiskUsageSnapshot value;
  };
  constexpr std::size_t kNameBlockBytes = 64 * 1024;
  using NameLength = std::uint16_t;
} // namespace

std::string_view luciole::DiskUsageNode::name() const {
  if (text == nullptr) {
    return {};
  }
  NameLength length = 0;
  std::memcpy(&length, text, sizeof(length));
  return {text + sizeof(length), length};
}

const char* luciole::DiskUsageNames::keep(std::string_view name) {
  // A file name is at most 255 bytes; only a root's display name could ever be longer.
  name = name.substr(0, std::numeric_limits<NameLength>::max());
  const auto needed = sizeof(NameLength) + name.size();
  if (needed > m_free) {
    const auto size = std::max(kNameBlockBytes, needed);
    m_blocks.push_back(std::make_unique_for_overwrite<char[]>(size));
    m_next = m_blocks.back().get();
    m_free = size;
  }
  const auto length = static_cast<NameLength>(name.size());
  char* kept = m_next;
  std::memcpy(kept, &length, sizeof(length));
  std::memcpy(kept + sizeof(length), name.data(), name.size());
  m_next += needed;
  m_free -= needed;
  return kept;
}

void luciole::DiskUsageNames::moveInto(std::vector<std::unique_ptr<char[]>>& blocks) {
  std::ranges::move(m_blocks, std::back_inserter(blocks));
  m_blocks.clear();
  m_next = nullptr;
  m_free = 0;
}

const luciole::DiskUsageFolder* luciole::DiskUsageTree::folderOf(std::uint32_t index) const {
  if (index >= nodes.size() || !nodes[index].directory()) {
    return nullptr;
  }
  return &folders[nodes[index].folder];
}

std::span<const std::uint32_t> luciole::DiskUsageTree::childrenOf(std::uint32_t index) const {
  const auto* folder = folderOf(index);
  if (folder == nullptr) {
    return {};
  }
  return std::span(children).subspan(folder->firstChild, folder->childCount);
}

luciole::Location luciole::DiskUsageTree::locationOf(std::uint32_t index) const {
  if (nodes.empty() || index >= nodes.size()) {
    return root;
  }
  const auto chain = pathIndices(index);
  Location current = root;
  for (std::size_t i = 1; i < chain.size(); ++i) {
    current = current.child(std::string(nodes[chain[i]].name()));
  }
  return current;
}

std::vector<std::uint32_t> luciole::DiskUsageTree::pathIndices(std::uint32_t index) const {
  std::vector<std::uint32_t> chain;
  if (nodes.empty() || index >= nodes.size()) {
    return chain;
  }
  std::uint32_t current = index;
  while (current != kDiskUsageNoParent && current < nodes.size()) {
    chain.push_back(current);
    current = nodes[current].parent;
  }
  std::ranges::reverse(chain);
  return chain;
}

std::optional<std::uint32_t> luciole::DiskUsageTree::findLocation(const Location& target) const {
  if (nodes.empty()) {
    return std::nullopt;
  }
  if (target == root) {
    return 0U;
  }
  const auto rootPath = root.nativePath();
  const auto targetPath = target.nativePath();
  if (!rootPath || !targetPath) {
    return std::nullopt;
  }
  std::string_view rel(*targetPath);
  std::string_view base(*rootPath);
  while (base.size() > 1 && base.back() == '/') {
    base.remove_suffix(1);
  }
  if (base == "/") {
    if (!rel.starts_with('/')) {
      return std::nullopt;
    }
    rel.remove_prefix(1);
  } else {
    if (!rel.starts_with(base)) {
      return std::nullopt;
    }
    rel.remove_prefix(base.size());
    if (rel.empty()) {
      return 0U;
    }
    if (rel.front() != '/') {
      return std::nullopt;
    }
    rel.remove_prefix(1);
  }

  std::uint32_t current = 0;
  while (!rel.empty()) {
    const auto slash = rel.find('/');
    const std::string_view part = slash == std::string_view::npos ? rel : rel.substr(0, slash);
    if (slash == std::string_view::npos) {
      rel = {};
    } else {
      rel.remove_prefix(slash + 1);
    }
    if (part.empty()) {
      continue;
    }
    const auto siblings = childrenOf(current);
    const auto found =
        std::ranges::find_if(siblings, [this, part](std::uint32_t child) { return nodes[child].name() == part; });
    if (found == siblings.end()) {
      return std::nullopt;
    }
    current = *found;
  }
  return current;
}

struct luciole::DiskUsageService::State : std::enable_shared_from_this<State> {
  DiskUsageSnapshot snapshot;
  CancelToken cancel;
  std::shared_ptr<Progress> progress;
  std::function<void()> changed;
  NetworkFilesystemCheck check;
  std::size_t itemLimit = std::numeric_limits<std::size_t>::max();
  GSource* timer = nullptr;
  std::uint64_t serial = 0;
  bool alive = true;
  bool running = false;

  void notify() const {
    const auto callback = changed;
    if (callback) {
      callback();
    }
  }

  void stopTimer() {
    if (timer != nullptr) {
      g_source_destroy(timer);
      g_source_unref(std::exchange(timer, nullptr));
    }
  }

  void poll(bool sendNotification = true) {
    if (!progress) {
      return;
    }
    DiskUsageSnapshot next;
    {
      const std::scoped_lock lock(progress->mutex);
      next = progress->value;
    }
    next.cancelRequested = snapshot.cancelRequested;
    if (next.phase != snapshot.phase
        || next.bytes != snapshot.bytes
        || next.files != snapshot.files
        || next.folders != snapshot.folders
        || next.unavailable != snapshot.unavailable
        || next.skippedMounts != snapshot.skippedMounts
        || next.changed != snapshot.changed
        || next.tree != snapshot.tree
        || next.error != snapshot.error) {
      snapshot = std::move(next);
      if (sendNotification) {
        notify();
      }
    }
  }

  void startTimer() {
    timer = g_timeout_source_new(100);
    g_source_set_callback(
        timer,
        [](gpointer data) -> gboolean {
          const auto state = static_cast<std::weak_ptr<State>*>(data)->lock();
          if (state && state->alive && state->timer != nullptr) {
            state->poll();
            return state->alive && state->timer != nullptr ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
    g_source_attach(timer, g_main_context_default());
  }
};

luciole::DiskUsageService::DiskUsageService() : m_state(std::make_shared<State>()) {}

luciole::DiskUsageService::~DiskUsageService() {
  m_state->alive = false;
  m_state->changed = {};
  clear();
}

bool luciole::DiskUsageService::start(const Location& root) {
  const auto state = m_state;
  clear();
  state->snapshot.phase = DiskUsagePhase::Running;
  state->snapshot.root = root;
  state->cancel = CancelToken{};
  state->progress = std::make_shared<Progress>();
  state->progress->value = state->snapshot;
  state->running = true;
  state->startTimer();
  state->notify();

  runJob<DiskUsageSnapshot>(
      state->cancel,
      [root, token = state->cancel, progress = state->progress, check = state->check,
       items = state->itemLimit] mutable {
        const auto native = root.nativePath();
        if (check && native && check(*native)) {
          DiskUsageSnapshot unsupported;
          unsupported.phase = DiskUsagePhase::Unsupported;
          unsupported.root = root;
          unsupported.error = i18n::tr("disk-usage.error.network-unsupported");
          {
            const std::scoped_lock lock(progress->mutex);
            progress->value = unsupported;
          }
          return unsupported;
        }
        return walkDiskUsage(
            root, token,
            [progress](const DiskUsageSnapshot& value) {
              const std::scoped_lock lock(progress->mutex);
              progress->value = value;
            },
            {.items = items}
        );
      },
      [state, serial = state->serial](auto reply) {
        if (!state->alive || state->serial != serial) {
          return;
        }
        state->running = false;
        state->stopTimer();
        if (reply) {
          state->snapshot = std::move(*reply);
          state->snapshot.cancelRequested = state->cancel.cancelled();
        } else {
          state->poll(false);
          if (state->cancel.cancelled()) {
            state->snapshot.phase = DiskUsagePhase::Cancelled;
          } else {
            state->snapshot.phase = DiskUsagePhase::Error;
            state->snapshot.error = reply.error().message.substr(0, 256);
          }
        }
        // Scan threads leave freed memory in their own pools; return it rather than keep it until the next scan.
        scheduleHeapTrim();
        state->notify();
      }
  );
  return true;
}

void luciole::DiskUsageService::cancel() {
  if (m_state->running) {
    m_state->cancel.cancel();
    m_state->snapshot.cancelRequested = true;
    m_state->notify();
  }
}

void luciole::DiskUsageService::clear() {
  ++m_state->serial;
  m_state->cancel.cancel();
  m_state->running = false;
  m_state->stopTimer();
  m_state->progress.reset();
  if (std::exchange(m_state->snapshot, {}).tree) {
    scheduleHeapTrim();
  }
}

bool luciole::DiskUsageService::busy() const { return m_state->running; }

const luciole::DiskUsageSnapshot& luciole::DiskUsageService::snapshot() const { return m_state->snapshot; }

void luciole::DiskUsageService::setChangedCallback(std::function<void()> changed) {
  m_state->changed = std::move(changed);
}

void luciole::DiskUsageService::setNetworkFilesystemCheck(NetworkFilesystemCheck check) {
  m_state->check = std::move(check);
}

void luciole::DiskUsageService::setItemLimit(std::size_t items) { m_state->itemLimit = items; }
