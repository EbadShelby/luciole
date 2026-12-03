#include "operations/copy_receipt.h"

#include "fs/background_job.h"
#include "fs/filename.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"
#include "operations/copy_history_tree.h"
#include "operations/creation_stage.h"
#include "operations/history_mount.h"
#include "operations/history_revisions.h"
#include "operations/operation_history.h"
#include "operations/provider_copy_receipt.h"
#include "operations/transfer_copy.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <print>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {
  std::atomic<unsigned> pendingCleanup{0};
  std::mutex cleanupMutex;
  std::vector<luciole::FileError> cleanupErrors;
  void check(const luciole::CancelToken& token) {
    if (token.cancelled()) {
      luciole::throwFileError(luciole::FileErrorKind::Cancelled, i18n::tr("transfer.copy-undo.cancelled"));
    }
  }
  std::optional<std::vector<std::string>> relativePath(const luciole::Location& ancestor, luciole::Location location) {
    // Cheap rejection first: the walk below builds a GFile per level and callers run it pairwise.
    if (location != ancestor && !location.isInside(ancestor)) {
      return std::nullopt;
    }
    std::vector<std::string> path;
    while (path.size() <= 64) {
      if (location == ancestor) {
        std::ranges::reverse(path);
        return path;
      }
      const auto parent = location.parent();
      const auto name = location.basename();
      if (!parent || !name) {
        break;
      }
      path.push_back(*name);
      location = *parent;
    }
    return std::nullopt;
  }
  bool invalidates(const luciole::FileError& error) {
    return error.kind == luciole::FileErrorKind::Changed
        || error.kind == luciole::FileErrorKind::Missing
        || error.kind == luciole::FileErrorKind::NotDirectory;
  }
  luciole::Fd
  currentParent(const luciole::Location& destination, int held, const std::map<std::string, int>& parents = {}) {
    const auto parent = destination.parent();
    if (!parent || !parent->nativePath()) {
      luciole::throwFileError(luciole::FileErrorKind::InvalidArgument, i18n::tr("transfer.copy-undo.non-native"));
    }
    if (const auto planned = parents.find(parent->uri()); planned != parents.end()) {
      if (!luciole::sameIdentity(luciole::statFd(planned->second), luciole::statFd(held))) {
        luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("transfer.copy-undo.planned-parent-changed"));
      }
      return luciole::checkedFd(::fcntl(held, F_DUPFD_CLOEXEC, 0));
    }
    auto current = luciole::checkedFd(::open(parent->nativePath()->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!luciole::sameIdentity(luciole::statFd(current.get()), luciole::statFd(held))) {
      luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("transfer.copy-undo.parent-changed"));
    }
    return current;
  }
  void requireRevision(const struct stat& expected, const struct stat& actual) {
    if (!luciole::sameFileRevision(expected, actual)) {
      luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("transfer.copy-undo.item-changed"));
    }
  }
  luciole::transfer::Tree captureTree(
      int parent, const std::string& name, std::size_t& remaining, const luciole::CancelToken& token, dev_t device,
      unsigned depth
  ) {
    check(token);
    if (!remaining || depth > 64) {
      luciole::throwFileError(luciole::FileErrorKind::Unsupported, i18n::tr("transfer.copy-undo.tree-limit"));
    }
    --remaining;
    luciole::transfer::Tree tree{.name = name, .metadata = luciole::transfer::info(parent, name), .children = {}};
    if (tree.metadata.st_dev != device) {
      luciole::throwFileError(luciole::FileErrorKind::Unsupported, i18n::tr("transfer.copy-undo.crosses-mount"));
    }
    if (S_ISDIR(tree.metadata.st_mode)) {
      auto directory = luciole::transfer::directory(parent, name);
      requireRevision(tree.metadata, luciole::statFd(directory.get()));
      for (const auto& child : luciole::transfer::children(directory.get(), remaining)) {
        tree.children.push_back(captureTree(directory.get(), child, remaining, token, device, depth + 1));
      }
      requireRevision(tree.metadata, luciole::statFd(directory.get()));
    } else if (!S_ISREG(tree.metadata.st_mode) && !S_ISLNK(tree.metadata.st_mode)) {
      luciole::throwFileError(luciole::FileErrorKind::Unsupported, i18n::tr("transfer.copy-undo.special-file"));
    }
    return tree;
  }
  void verify(
      int parent, const std::string& name, const luciole::transfer::Tree& tree, const luciole::CancelToken& token,
      const luciole::HistoryRevisions& revisions
  ) {
    check(token);
    revisions.validate(tree.metadata, luciole::transfer::info(parent, name));
    if (S_ISDIR(tree.metadata.st_mode)) {
      auto directory = luciole::transfer::directory(parent, name);
      revisions.validate(tree.metadata, luciole::statFd(directory.get()));
      if (luciole::transfer::children(directory.get(), tree.children.size() + 1).size() != tree.children.size()) {
        luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("transfer.copy-undo.folder-changed"));
      }
      for (const auto& child : tree.children) {
        verify(directory.get(), child.name, child, token, revisions);
      }
      revisions.validate(tree.metadata, luciole::statFd(directory.get()));
    }
  }

} // namespace

struct luciole::CopyStorage {
  std::mutex replayMutex;
  Fd parent, item;
  std::shared_ptr<HistoryRevisions> revisions;
  std::shared_ptr<const transfer::Tree> cleanupTree;
  std::unique_ptr<CreationStage> stage;
  bool retainForInspection = false;
  std::uint64_t generation = 0;
  ~CopyStorage() {
    if (!stage) {
      return;
    }
    const auto guard = revisions->lock();
    try {
      if (retainForInspection) {
        throwFileError(FileErrorKind::Other, i18n::tr("transfer.copy-undo.retained-recovery"));
      }
      stage->validateItem();
      if (!cleanupTree) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.retained-unverified"));
      }
      auto tree = *cleanupTree;
      const auto normalize = [&](auto&& self, transfer::Tree& node) -> void {
        node.metadata = revisions->expected(node.metadata);
        for (auto& child : node.children) {
          self(self, child);
        }
      };
      normalize(normalize, tree);
      verify(stage->fd(), "item", tree, {}, *revisions);
      std::atomic<std::uint64_t> bytes{0};
      transfer::CopyWork work({}, bytes);
      work.history = revisions;
      transfer::removeSource(stage->fd(), tree, work);
      item = Fd(); // On NFS this pin would keep the removed item as `.nfsXXXX` and block clear().
      if (stage->clear()) {
        return;
      }
      throwFileError(FileErrorKind::Other, i18n::tr("transfer.copy-undo.private-not-removed"));
    } catch (const std::exception& error) {
      auto message = i18n::tr(
          "transfer.copy-undo.retained-inspect-error", "path", filenameDisplayText(stage->recoveryPath()), "error",
          error.what()
      );
      std::println(stderr, "[file-history] {}", message);
      const std::scoped_lock lock(cleanupMutex);
      if (cleanupErrors.size() == 12) {
        cleanupErrors.erase(cleanupErrors.begin());
      }
      cleanupErrors.push_back({.kind = FileErrorKind::Other, .message = std::move(message)});
    }
  }
};

bool luciole::CopyEffect::usesMount(const HistoryMount& mount) const {
  const auto& storage = *m_storage;
  return mount.contains(storage.parent.get())
      || mount.contains(storage.item.get())
      || (storage.stage
          && (mount.contains(storage.stage->parent())
              || mount.contains(storage.stage->fd())
              || mount.contains(storage.stage->item())))
      || (m_previous && m_previous->usesMount(mount));
}

bool luciole::CopyReceipt::usesMount(const HistoryMount& mount) const {
  return std::ranges::any_of(m_effects, [&](const auto& effect) { return effect->usesMount(mount); });
}

luciole::CopyEffect::CopyEffect(
    Location destination, std::shared_ptr<CopyStorage> storage, std::shared_ptr<const transfer::Tree> tree, bool hidden,
    std::shared_ptr<const CopyEffect> previous
)
    : m_destination(std::move(destination)), m_storage(std::move(storage)), m_tree(std::move(tree)), m_hidden(hidden),
      m_generation(m_storage->generation), m_previous(std::move(previous)) {}

std::shared_ptr<const luciole::CopyEffect> luciole::CopyEffect::prepare(
    const Location& destination, int parent, int stage, bool replacing, std::size_t& remaining,
    const CancelToken& token, std::shared_ptr<HistoryRevisions> revisions
) {
  if (!revisions) {
    revisions = std::make_shared<HistoryRevisions>();
  }
  const auto guard = revisions->lock();
  auto incoming = prepareAt(destination, parent, stage, "item", remaining, token, revisions);
  auto previous = replacing
      ? prepareAt(destination, parent, parent, *destination.basename(), remaining, token, revisions)
      : nullptr;
  return std::shared_ptr<const CopyEffect>(
      new CopyEffect(destination, incoming->m_storage, incoming->m_tree, false, std::move(previous))
  );
}

std::shared_ptr<const luciole::CopyEffect> luciole::CopyEffect::prepareAt(
    const Location& destination, int parent, int from, const std::string& name, std::size_t& remaining,
    const CancelToken& token, std::shared_ptr<HistoryRevisions> revisions, const std::map<std::string, int>& parents
) {
  const auto guard = revisions->lock();
  (void)currentParent(destination, parent, parents);
  auto item = checkedFd(::openat(from, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
  auto tree = std::make_shared<transfer::Tree>(captureTree(from, name, remaining, token, statFd(item.get()).st_dev, 0));
  tree->name = "item";
  revisions->validate(tree->metadata, statFd(item.get()));
  const auto remember = [&](auto&& self, const transfer::Tree& node) -> void {
    revisions->capture(node.metadata);
    for (const auto& child : node.children) {
      self(self, child);
    }
  };
  remember(remember, *tree);
  auto owned = std::make_unique<CopyStorage>();
  owned->revisions = std::move(revisions);
  owned->parent = checkedFd(::fcntl(parent, F_DUPFD_CLOEXEC, 0));
  owned->item = std::move(item);
  std::shared_ptr<CopyStorage> storage(owned.release(), [worker = std::this_thread::get_id()](CopyStorage* retired) {
    auto value = std::unique_ptr<CopyStorage>(retired);
    if (std::this_thread::get_id() == worker && !value->stage) {
      return;
    }
    ++pendingCleanup;
    detail::runInThread([value = std::move(value)] mutable { value.reset(); }, [] { --pendingCleanup; });
  });
  return std::shared_ptr<const CopyEffect>(new CopyEffect(destination, std::move(storage), std::move(tree), false));
}

void luciole::CopyEffect::validate(const CancelToken& token, const std::map<std::string, int>& parents) const {
  (void)currentParent(m_destination, m_storage->parent.get(), parents);
  if (m_hidden != static_cast<bool>(m_storage->stage) || m_generation != m_storage->generation) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.stale"));
  }
  revisions()->validate(m_tree->metadata, statFd(m_storage->item.get()));
  if (m_hidden) {
    m_storage->stage->validateItem();
    verify(m_storage->stage->fd(), "item", *m_tree, token, *revisions());
  } else {
    verify(m_storage->parent.get(), *m_destination.basename(), *m_tree, token, *revisions());
  }
  if (m_previous) {
    m_previous->validate(token, parents);
  }
}

bool luciole::CopyEffect::ownsProof() const {
  return m_generation == m_storage->generation
      && m_hidden == static_cast<bool>(m_storage->stage)
      && (!m_previous || m_previous->ownsProof());
}

void luciole::CopyEffect::vacant() const {
  struct stat value{};
  if (::fstatat(m_storage->parent.get(), m_destination.basename()->c_str(), &value, AT_SYMLINK_NOFOLLOW) == 0) {
    throwFileError(
        FileErrorKind::Exists,
        i18n::tr(
            "transfer.copy-undo.name-occupied", "name",
            m_destination.displayName().value_or(i18n::tr("transfer.copy-undo.item-fallback"))
        )
    );
  }
  if (errno != ENOENT) {
    throwErrno(errno);
  }
}

std::shared_ptr<const luciole::CopyEffect>
luciole::CopyEffect::afterMove(bool hidden, const std::map<std::string, int>& parents, bool exchanged) const {
  auto tree = std::make_shared<transfer::Tree>(*m_tree);
  const auto current = statFd(m_storage->item.get());
  revisions()->renamed(tree->metadata, current, exchanged);
  tree->metadata = current;
  ++m_storage->generation;
  auto result = std::shared_ptr<const CopyEffect>(new CopyEffect(m_destination, m_storage, tree, hidden));
  result->validate({}, parents);
  if (hidden) {
    m_storage->cleanupTree = std::move(tree);
  }
  return result;
}
std::shared_ptr<const luciole::CopyEffect> luciole::CopyEffect::published(int from, int retentionParent) const {
  auto incoming = afterMove(false, {}, m_previous != nullptr);
  if (!m_previous) {
    return incoming;
  }
  return std::shared_ptr<const CopyEffect>(new CopyEffect(
      m_destination, m_storage, incoming->m_tree, false, m_previous->retainedFrom(from, "item", retentionParent)
  ));
}

std::shared_ptr<luciole::HistoryRevisions> luciole::CopyEffect::revisions() const { return m_storage->revisions; }
void luciole::CopyEffect::verifyAt(const CopyEffect& actual, const CancelToken& token) const {
  if (!sameIdentity(statFd(item()), statFd(actual.item()))) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.repeat-version-missing"));
  }
  actual.validate(token);
  verify(
      actual.m_storage->stage ? actual.m_storage->stage->fd() : actual.parent(),
      actual.m_storage->stage ? "item" : *actual.m_destination.basename(), *m_tree, token, *revisions()
  );
}
int luciole::CopyEffect::item() const { return m_storage->item.get(); }
luciole::Location luciole::CopyEffect::currentLocation() const {
  return m_storage->stage ? Location::fromPath(m_storage->stage->recoveryPath()) : m_destination;
}
int luciole::CopyEffect::parent() const { return m_storage->parent.get(); }
std::mutex& luciole::CopyEffect::mutex() const { return m_storage->replayMutex; }

std::shared_ptr<const luciole::CopyEffect>
luciole::CopyEffect::retainedFrom(int from, const std::string& name, int retentionParent) const {
  auto& storage = *m_storage;
  try {
    auto expected = std::make_shared<transfer::Tree>(*m_tree);
    const auto exchanged = statFd(item());
    // Rebase the exchanged root, then verify every captured child before retaining the predecessor.
    revisions()->renamed(expected->metadata, exchanged, true);
    expected->metadata = exchanged;
    verify(from, name, *expected, {}, *revisions());
    auto stage = std::make_unique<CreationStage>(retentionParent >= 0 ? retentionParent : parent(), false);
    stage->adopt(checkedFd(::fcntl(item(), F_DUPFD_CLOEXEC, 0)));
    (void)currentParent(m_destination, parent());
    verify(from, name, *expected, {}, *revisions());
    if (luciole::renameNoReplace(from, name.c_str(), stage->fd(), "item") != 0) {
      throwErrno(errno);
    }
    storage.stage = std::move(stage);
    const CopyEffect observed(m_destination, m_storage, std::move(expected), false);
    return observed.afterMove(true);
  } catch (const std::exception&) {
    auto error = currentFileError();
    if (storage.stage) {
      storage.retainForInspection = true;
      error.message += " "
          + i18n::tr("transfer.copy-undo.inspect-retained", "path", filenameDisplayText(storage.stage->recoveryPath()));
    }
    throw FileErrorException(std::move(error));
  }
}

std::shared_ptr<const luciole::CopyEffect>
luciole::CopyEffect::restoreTo(const Location& destination, int target, bool& changed) const {
  validate({});
  if (!m_hidden || m_previous) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-restore"));
  }
  (void)currentParent(destination, target);
  auto nextParent = checkedFd(::fcntl(target, F_DUPFD_CLOEXEC, 0));
  if (luciole::renameNoReplace(m_storage->stage->fd(), "item", target, destination.basename()->c_str()) != 0) {
    throwErrno(errno);
  }
  changed = true;
  auto stage = std::move(m_storage->stage);
  m_storage->cleanupTree.reset();
  if (!stage->clear()) {
    throwFileError(
        FileErrorKind::Other,
        i18n::tr("transfer.copy-undo.inspect-item-private", "path", filenameDisplayText(stage->recoveryPath()))
    );
  }
  m_storage->parent = std::move(nextParent);
  auto moved = std::shared_ptr<const CopyEffect>(new CopyEffect(destination, m_storage, m_tree, false));
  return moved->afterMove(false);
}

std::shared_ptr<const luciole::CopyEffect>
luciole::CopyEffect::storeTo(const Location& folder, int target, bool& changed, int retentionParent) const {
  validate({});
  if (m_hidden || m_previous) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-storage"));
  }
  const auto destination = folder.child(*m_destination.basename());
  (void)currentParent(destination, target);
  auto nextParent = checkedFd(::fcntl(target, F_DUPFD_CLOEXEC, 0));
  auto stage = std::make_unique<CreationStage>(retentionParent >= 0 ? retentionParent : nextParent.get(), false);
  stage->adopt(checkedFd(::fcntl(item(), F_DUPFD_CLOEXEC, 0)));
  validate({});
  if (luciole::renameNoReplace(parent(), m_destination.basename()->c_str(), stage->fd(), "item") != 0) {
    throwErrno(errno);
  }
  changed = true;
  m_storage->parent = std::move(nextParent);
  m_storage->stage = std::move(stage);
  auto moved = std::shared_ptr<const CopyEffect>(new CopyEffect(destination, m_storage, m_tree, true));
  return moved->afterMove(true);
}

std::shared_ptr<const luciole::CopyEffect>
luciole::CopyEffect::refreshFolder(bool empty, std::size_t& remaining, const CancelToken& token) const {
  if (m_hidden || m_previous || !S_ISDIR(m_tree->metadata.st_mode) || !ownsProof()) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-merge"));
  }
  (void)currentParent(m_destination, parent());
  const auto current = statFd(item());
  // Only directory-entry bookkeeping may change as recorded children move in or out.
  revisions()->directoryChanged(m_tree->metadata, current);
  auto tree = std::make_shared<transfer::Tree>(
      captureTree(parent(), *m_destination.basename(), remaining, token, current.st_dev, 0)
  );
  requireRevision(current, tree->metadata);
  if (empty && !tree->children.empty()) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.merge-new-entries"));
  }
  tree->name = "item";
  return std::shared_ptr<const CopyEffect>(new CopyEffect(m_destination, m_storage, std::move(tree), false));
}

std::shared_ptr<const luciole::CopyEffect> luciole::CopyEffect::withTree(
    std::shared_ptr<const transfer::Tree> tree, const CancelToken& token, const std::map<std::string, int>& parents
) const {
  auto result = std::shared_ptr<const CopyEffect>(
      new CopyEffect(m_destination, m_storage, std::move(tree), m_hidden, m_previous)
  );
  result->validate(token, parents);
  if (m_hidden) {
    m_storage->cleanupTree = result->m_tree;
  }
  return result;
}

std::vector<std::shared_ptr<const luciole::CopyEffect>> luciole::CopyReceipt::checkpoint(
    const std::vector<std::shared_ptr<const CopyEffect>>& effects, const Location& destination, TransferAction action,
    const CancelToken& token
) {
  const auto prefix = destination.uri() + "/";
  const bool replacesChildren = action == TransferAction::Copy && std::ranges::any_of(effects, [&](const auto& effect) {
                                  if (!effect->m_destination.uri().starts_with(prefix)) {
                                    return false;
                                  }
                                  const auto path = relativePath(destination, effect->m_destination);
                                  return path && !path->empty();
                                });
  if (!replacesChildren) {
    return effects;
  }
  const auto proof = capture(effects, action, token);
  if (!proof) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.earlier-unverified"));
  }
  return proof->m_effects;
}

std::shared_ptr<const luciole::CopyEffect> luciole::CopyReceipt::restoreParent(
    const std::shared_ptr<const CopyEffect>& effect, const std::vector<std::shared_ptr<const CopyEffect>>& children,
    const CancelToken& token
) {
  const auto& previous = effect->m_previous;
  if (!previous || !previous->m_hidden || !S_ISDIR(previous->m_tree->metadata.st_mode)) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.replaced-no-proof"));
  }
  try {
    previous->validate(token);
    CopyHistoryTree original(*previous->m_tree);
    std::map<std::string, int> parents;
    for (const auto& child : children) {
      check(token);
      const auto path = relativePath(effect->m_destination, child->m_destination);
      if (!path || path->empty() || child->m_hidden) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-child"));
      }
      auto actual = checkedFd(::fcntl(previous->item(), F_DUPFD_CLOEXEC, 0));
      for (std::size_t n = 0; n + 1 < path->size(); ++n) {
        actual = transfer::directory(actual.get(), (*path)[n]);
      }
      for (const auto* item : {child.get(), child->m_previous.get()}) {
        if (!item) {
          continue;
        }
        if (!sameIdentity(statFd(actual.get()), statFd(item->parent()))) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.child-parent-mismatch"));
        }
        parents[item->m_destination.parent()->uri()] = item->parent();
      }
      original.rewind(
          *path, *child->m_tree, child->m_previous ? child->m_previous->m_tree.get() : nullptr, *effect->revisions(),
          token
      );
    }
    CopyReceipt earlier;
    earlier.m_effects = children;
    earlier.m_action = TransferAction::Copy;
    earlier.m_revisions = effect->revisions();
    earlier.m_generation = earlier.m_revisions->generation();
    std::atomic<std::size_t> completed{0};
    const auto restored = earlier.reverseImpl(token, completed, parents, previous->m_storage->stage->parent(), false);
    if (restored.retireHistory || std::ranges::any_of(restored.results, [](const auto& item) {
          return item.error || item.outcome != TransferOutcome::Moved;
        })) {
      throwFileError(FileErrorKind::Other, i18n::tr("transfer.copy-undo.parent-not-rebuilt"));
    }
    auto tree = std::make_shared<transfer::Tree>(
        original.finish(previous->m_storage->stage->fd(), "item", *effect->revisions(), token)
    );
    ++previous->m_storage->generation;
    previous->m_storage->cleanupTree = tree;
    auto initial = std::shared_ptr<const CopyEffect>(
        new CopyEffect(previous->m_destination, previous->m_storage, std::move(tree), true)
    );
    initial->validate(token);
    return std::shared_ptr<const CopyEffect>(
        new CopyEffect(effect->m_destination, effect->m_storage, effect->m_tree, false, std::move(initial))
    );
  } catch (...) {
    (void)previous->retainForRecovery();
    for (const auto& child : children) {
      (void)child->retainForRecovery();
    }
    throw;
  }
}

std::shared_ptr<const luciole::CopyReceipt> luciole::CopyReceipt::capture(
    const std::vector<std::shared_ptr<const CopyEffect>>& effects, TransferAction action, const CancelToken& token
) {
  if (effects.empty() || effects.size() > 4096 || action == TransferAction::Move) {
    return {};
  }
  auto result = std::make_shared<CopyReceipt>();
  result->m_action = action;
  result->m_revisions = effects.front()->revisions();
  const auto guard = result->m_revisions->lock();
  std::map<std::string, std::size_t> latest;
  std::vector<std::unique_ptr<CopyHistoryTree>> trees;
  for (const auto& effect : effects) {
    check(token);
    if (effect->revisions() != result->m_revisions) {
      throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.mixed-jobs"));
    }
    if (const auto found = latest.find(effect->m_destination.uri()); found != latest.end()) {
      const auto index = found->second;
      const auto& prior = result->m_effects[index];
      if (!effect->m_previous || effect->m_hidden || prior->m_hidden) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-repeat"));
      }
      if (trees[index]) {
        effect->m_previous->validate(token);
        trees[index]->matches(*effect->m_previous->m_tree, *result->m_revisions, token);
        trees[index].reset();
      } else {
        prior->verifyAt(*effect->m_previous, token);
      }
      result->m_effects[index] = std::shared_ptr<const CopyEffect>(
          new CopyEffect(effect->m_destination, effect->m_storage, effect->m_tree, false, prior->m_previous)
      );
      continue;
    }
    std::vector<std::string> path{*effect->m_destination.basename()};
    auto parent = effect->m_destination.parent();
    bool absorbed = false;
    while (parent && path.size() <= 64) {
      if (const auto found = latest.find(parent->uri()); found != latest.end()) {
        const auto index = found->second;
        const auto& ancestor = result->m_effects[index];
        if (action != TransferAction::Copy || effect->m_hidden || ancestor->m_hidden || !ancestor->ownsProof()) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-overlap"));
        }
        if (effect->m_previous) {
          effect->m_previous->validate(token);
        }
        if (!trees[index]) {
          trees[index] = std::make_unique<CopyHistoryTree>(*ancestor->m_tree);
        }
        std::ranges::reverse(path);
        trees[index]->replace(
            path, *effect->m_tree, effect->m_previous ? effect->m_previous->m_tree.get() : nullptr,
            *result->m_revisions, token
        );
        absorbed = true;
        break;
      }
      const auto name = parent->basename();
      if (!name) {
        break;
      }
      path.push_back(*name);
      parent = parent->parent();
    }
    if (!absorbed) {
      std::vector<std::shared_ptr<const CopyEffect>> descendants;
      std::vector<bool> removed(result->m_effects.size(), false);
      for (std::size_t index = 0; index < result->m_effects.size(); ++index) {
        auto& child = result->m_effects[index];
        const auto path = relativePath(effect->m_destination, child->m_destination);
        if (!path || path->empty()) {
          continue;
        }
        if (trees[index]) {
          auto tree = std::make_shared<transfer::Tree>(
              trees[index]->finish(child->parent(), *child->m_destination.basename(), *result->m_revisions, token)
          );
          child = std::shared_ptr<const CopyEffect>(
              new CopyEffect(child->m_destination, child->m_storage, std::move(tree), false, child->m_previous)
          );
        }
        descendants.push_back(child);
        removed[index] = true;
      }
      auto next = effect;
      if (!descendants.empty()) {
        if (action != TransferAction::Copy) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.invalid-ancestor"));
        }
        next = restoreParent(effect, descendants, token);
        for (std::size_t n = removed.size(); n > 0; --n) {
          if (removed[n - 1]) {
            result->m_effects.erase(result->m_effects.begin() + static_cast<std::ptrdiff_t>(n - 1));
            trees.erase(trees.begin() + static_cast<std::ptrdiff_t>(n - 1));
          }
        }
        latest.clear();
        for (std::size_t n = 0; n < result->m_effects.size(); ++n) {
          latest.emplace(result->m_effects[n]->m_destination.uri(), n);
        }
      }
      latest.emplace(effect->m_destination.uri(), result->m_effects.size());
      result->m_effects.push_back(std::move(next));
      trees.push_back({});
    }
  }
  for (std::size_t index = 0; index < result->m_effects.size(); ++index) {
    auto& effect = result->m_effects[index];
    if (trees[index]) {
      auto tree = std::make_shared<transfer::Tree>(
          trees[index]->finish(effect->parent(), *effect->m_destination.basename(), *result->m_revisions, token)
      );
      effect = std::shared_ptr<const CopyEffect>(new CopyEffect(
          effect->m_destination, effect->m_storage, std::move(tree), effect->m_hidden, effect->m_previous
      ));
    }
    effect->validate(token);
  }
  result->m_generation = result->m_revisions->generation();
  return result;
}

luciole::CopyReplayResult
luciole::CopyReceipt::reverse(const CancelToken& token, std::atomic<std::size_t>& completed) const {
  return reverseImpl(token, completed, {}, -1, true);
}

std::shared_ptr<const luciole::CopyReceipt>
luciole::CopyReceipt::withoutPredecessors(std::shared_ptr<const CopyReceipt> receipt) {
  if (!receipt
      || !std::ranges::any_of(receipt->m_effects, [](const auto& effect) { return effect->m_previous != nullptr; })) {
    return receipt;
  }
  auto result = std::make_shared<CopyReceipt>(*receipt);
  for (auto& effect : result->m_effects) {
    if (effect->m_previous) {
      effect = std::shared_ptr<const CopyEffect>(
          new CopyEffect(effect->m_destination, effect->m_storage, effect->m_tree, effect->m_hidden)
      );
    }
  }
  return result;
}

luciole::CopyReplayResult luciole::CopyReceipt::reverseImpl(
    const CancelToken& token, std::atomic<std::size_t>& completed, const std::map<std::string, int>& parents,
    int retentionParent, bool captureInverse
) const {
  const auto revisionGuard = m_revisions->lock();
  CopyReplayResult reply;
  reply.results.reserve(size());
  for (const auto& effect : m_effects) {
    reply.results.emplace_back(effect->m_destination, TransferOutcome::Skipped);
  }
  std::vector<std::unique_lock<std::mutex>> guards;
  bool ownsProof = false;
  try {
    // Replays from independently constructed service instances must not race mutable retained storage.
    // Lock every root before preflight, without waiting for another replay.
    guards.reserve(size() * 2);
    for (const auto& effect : m_effects) {
      for (const auto* item : {effect.get(), effect->m_previous.get()}) {
        if (item) {
          guards.emplace_back(item->m_storage->replayMutex, std::try_to_lock);
          if (!guards.back().owns_lock()) {
            throwFileError(FileErrorKind::Other, i18n::tr("transfer.copy-undo.in-use"));
          }
        }
      }
    }
    ownsProof = m_generation == m_revisions->generation()
        && std::ranges::all_of(m_effects, [](const auto& effect) { return effect->ownsProof(); });
    if (!ownsProof) {
      throwFileError(FileErrorKind::Changed, i18n::tr("transfer.copy-undo.stale"));
    }
    for (const auto& effect : m_effects) {
      check(token);
      effect->validate(token, parents);
      if (effect->m_hidden && !effect->m_previous) {
        effect->vacant();
      }
    }
  } catch (const std::exception&) {
    const auto error = currentFileError();
    reply.retireHistory = invalidates(error);
    for (auto& result : reply.results) {
      result.outcome = error.kind == FileErrorKind::Cancelled ? TransferOutcome::Cancelled : TransferOutcome::Failed;
      result.error = error;
    }
    completed.store(size());
    if (reply.retireHistory && ownsProof) {
      retainIncomplete(reply.results);
    }
    return reply;
  }
  std::vector<std::shared_ptr<const CopyEffect>> inverse;
  bool stopped = false, applied = false;
  for (std::size_t i = 0; i < size(); ++i) {
    auto& result = reply.results[i];
    const auto& effect = m_effects[i];
    auto& storage = *effect->m_storage;
    if (stopped) {
      result.outcome = token.cancelled() ? TransferOutcome::Cancelled : TransferOutcome::Skipped;
      result.error = FileError{
          .kind = token.cancelled() ? FileErrorKind::Cancelled : FileErrorKind::Other,
          .message = i18n::tr("transfer.copy-undo.not-attempted")
      };
      completed.fetch_add(1);
      continue;
    }
    bool moved = false;
    try {
      effect->validate(token, parents);
      check(token);
      if (effect->m_previous) {
        auto& previous = *effect->m_previous->m_storage;
        const auto retainedPath = Location::fromPath(previous.stage->recoveryPath());
        previous.stage->exchange(*effect->m_destination.basename(), storage.parent.get(), storage.item.get());
        moved = applied = true;
        storage.stage = std::move(previous.stage);
        previous.cleanupTree.reset();
        storage.stage->adopt(checkedFd(::fcntl(storage.item.get(), F_DUPFD_CLOEXEC, 0)));
        result.outcome = TransferOutcome::Moved;
        result.destination = effect->m_destination;
        result.children.emplace_back(effect->m_destination, TransferOutcome::Moved).destination = retainedPath;
        result.children.emplace_back(retainedPath, TransferOutcome::Moved).destination = effect->m_destination;
        auto retained = effect->afterMove(true, parents, true);
        auto restored = effect->m_previous->afterMove(false, parents, true);
        inverse.push_back(
            std::shared_ptr<const CopyEffect>(new CopyEffect(
                restored->m_destination, restored->m_storage, restored->m_tree, false, std::move(retained)
            ))
        );
      } else if (effect->m_hidden) {
        effect->vacant();
        storage.stage->publish(*effect->m_destination.basename(), storage.parent.get());
        moved = applied = true;
        result.destination = effect->m_destination;
        result.outcome = m_action == TransferAction::Link ? TransferOutcome::Linked : TransferOutcome::Copied;
        auto stage = std::move(storage.stage);
        storage.cleanupTree.reset();
        if (!stage->clear()) {
          throwFileError(
              FileErrorKind::Other,
              i18n::tr("transfer.copy-undo.inspect-copy-private", "path", filenameDisplayText(stage->recoveryPath()))
          );
        }
        inverse.push_back(effect->afterMove(false, parents));
      } else {
        auto stage =
            std::make_unique<CreationStage>(retentionParent >= 0 ? retentionParent : storage.parent.get(), false);
        stage->adopt(checkedFd(::fcntl(storage.item.get(), F_DUPFD_CLOEXEC, 0)));
        effect->validate(token, parents);
        check(token);
        if (luciole::renameNoReplace(
                storage.parent.get(), effect->m_destination.basename()->c_str(), stage->fd(), "item"
            )
            != 0) {
          throwErrno(errno);
        }
        moved = applied = true;
        storage.stage = std::move(stage);
        result.destination = Location::fromPath(storage.stage->recoveryPath());
        result.outcome = TransferOutcome::Moved;
        inverse.push_back(effect->afterMove(true, parents));
      }
    } catch (const std::exception&) {
      auto error = currentFileError();
      reply.retireHistory |= invalidates(error);
      result.outcome = moved                       ? TransferOutcome::Partial
          : error.kind == FileErrorKind::Cancelled ? TransferOutcome::Cancelled
                                                   : TransferOutcome::Failed;
      if (storage.stage) {
        error.message += " "
            + i18n::tr("transfer.copy-undo.inspect-copy", "path", filenameDisplayText(storage.stage->recoveryPath()));
      }
      result.error = std::move(error);
      stopped = true;
    }
    completed.fetch_add(1);
  }
  if (applied) {
    m_revisions->advance();
  }
  if (!stopped && captureInverse) {
    try {
      reply.receipt = capture(inverse, m_action, {});
    } catch (const FileErrorException&) {
      // Committed removals/publications remain accurately reported if optional inverse capture fails.
    }
  }
  reply.retireHistory |= applied && (stopped || (captureInverse && !reply.receipt));
  if (reply.retireHistory) {
    retainIncomplete(reply.results);
  }
  return reply;
}

void luciole::CopyReceipt::retainIncomplete(std::vector<TransferResult>& results) const {
  for (std::size_t i = 0; i < size(); ++i) {
    for (const auto& location : m_effects[i]->retainForRecovery()) {
      results[i].destination = location;
      if (!results[i].error) {
        results[i].error =
            FileError{.kind = FileErrorKind::Other, .message = i18n::tr("transfer.copy-undo.retained-incomplete")};
      }
      results[i].error->message += " " + i18n::tr("transfer.copy-undo.inspect-copy", "path", location.uri());
    }
  }
}

std::vector<luciole::Location> luciole::CopyEffect::retainForRecovery() const {
  std::vector<Location> retained;
  for (const auto* item : {this, m_previous.get()}) {
    if (item && item->m_storage->stage) {
      item->m_storage->retainForInspection = true;
      retained.push_back(Location::fromPath(item->m_storage->stage->recoveryPath()));
    }
  }
  return retained;
}

std::vector<luciole::TransferResult> luciole::CopyReceipt::unconfirmed(const FileError& error) const {
  std::vector<TransferResult> results;
  for (const auto& effect : m_effects) {
    auto& result = results.emplace_back(effect->m_destination, TransferOutcome::Partial, error);
    result.error->message = i18n::tr("transfer.copy-undo.unconfirmed") + " " + result.error->message;
    result.error->message += " " + i18n::tr("transfer.copy-undo.inspect-adjacent");
  }
  return results;
}
bool luciole::CopyReceipt::cleanupPending() {
  return pendingCleanup.load() != 0 || ProviderCopyReceipt::cleanupPending() || OperationHistory::cleanupPending();
}
std::vector<luciole::FileError> luciole::CopyReceipt::takeCleanupErrors() {
  const std::scoped_lock lock(cleanupMutex);
  auto errors = std::exchange(cleanupErrors, {});
  auto providerErrors = ProviderCopyReceipt::takeCleanupErrors();
  for (auto& error : providerErrors) {
    errors.push_back(std::move(error));
  }
  return errors;
}
