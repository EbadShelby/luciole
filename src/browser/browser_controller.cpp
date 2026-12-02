#include "browser/browser_controller.h"

#include "browser/directory_tree.h"
#include "browser/folder_views.h"
#include "browser/location_presentation.h"
#include "fs/file_query.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace {
  std::uint64_t nextContext = 0;

  // Same containment check as DirectoryTree::releaseLocation.
  bool locationWithin(const std::string& uri, const luciole::Location& root) {
    const std::string& rootUri = root.uri();
    return uri == rootUri || uri.starts_with(rootUri + (rootUri.ends_with('/') ? "" : "/"));
  }
} // namespace

struct luciole::BrowserController::ActivationState {
  CancelToken token;
  std::function<void(EntryId, const Location&, std::uint64_t, const std::expected<FileType, FileError>&)> resolved;
};

luciole::BrowserController::BrowserController(
    SortOptions sort, bool showHidden, bool showBackups, const FolderTotalsService::NetworkFilesystemCheck& networkCheck
)
    : m_activation(std::make_shared<ActivationState>()), m_networkCheck(networkCheck) {
  m_activation->resolved = [this](
                               EntryId id, const Location& target, std::uint64_t context,
                               const std::expected<FileType, FileError>& type
                           ) {
    const auto* entry = m_model.entry(id);
    if (context != m_contextSerial
        || !entry
        || entry->location() != target
        || !std::ranges::contains(m_model.rows(), id)) {
      return;
    }
    if (!type) {
      showMessage(type.error().message);
      return;
    }
    if (*type == FileType::Directory) {
      open(target);
      return;
    }
    if (m_fileActivated) {
      const auto callback = m_fileActivated;
      callback(target);
    } else {
      showMessage(i18n::tr("browser.browser-controller.opening-files-not-available-yet"));
    }
  };
  m_defaultSort = sort;
  m_model.setSort(sort);
  m_sortingBySize = sort.field == SortField::Size;
  m_model.setFilter({.showHidden = showHidden, .text = {}, .showBackups = showBackups});
  m_folderItemRules = folderItemRules();
  m_model.setChangedCallback([this] {
    if (m_model.grouping() == Grouping::Modified && m_groupDateTimer == 0) {
      m_groupDateTimer = g_timeout_add_seconds(
          30,
          [](gpointer data) -> gboolean {
            static_cast<BrowserController*>(data)->m_model.refreshGroupingDate();
            return G_SOURCE_CONTINUE;
          },
          this
      );
    } else if (m_model.grouping() != Grouping::Modified && m_groupDateTimer != 0) {
      g_source_remove(std::exchange(m_groupDateTimer, 0));
    }
    if (!m_publishing) {
      m_restoring = false;
      m_restoredViewport.reset();
      const std::weak_ptr<int> lifetime = m_lifetime;
      updateMetadataPolicy();
      if (lifetime.expired()) {
        return;
      }
      const bool bySize = m_model.sort().field == SortField::Size;
      const bool byItems = m_model.sort().field == SortField::Items;
      const auto rowCount = m_model.rows().size();
      const bool grew = rowCount > m_sortRowCount;
      if (bySize && (!m_sortingBySize || grew)) {
        // A switch to Size, or a wider filter (hidden files shown), can list folders without a total.
        requestSortFolderSizes();
      } else if (!bySize && m_sortingBySize) {
        // Bound rows queue themselves again on the next bind.
        m_folderSizeQueue.clear();
      }
      if (folderItemRules() != m_folderItemRules) {
        // Showing or hiding hidden or backup files changes what every folder holds.
        cancelFolderItems();
        m_folderItemsCache.clear();
        m_folderItemRules = folderItemRules();
        requestSortFolderItems();
      } else if (byItems && (!m_sortingByItems || grew)) {
        requestSortFolderItems();
      } else if (!byItems && m_sortingByItems) {
        m_folderItemsQueue.clear();
      }
      m_sortingBySize = bySize;
      m_sortingByItems = byItems;
      m_sortRowCount = rowCount;
      notify();
    }
  });
  m_session.setChangedCallback([this] { sessionChanged(); });
  m_search.setChangedCallback([this] {
    if (!m_switchingSources && m_searchActive && !m_query.empty()) {
      publish(m_search.snapshot());
    }
  });
  m_model.setMetadataRequestedCallback([this](std::size_t index, EntryId id, std::uint8_t details) {
    if (!m_searchActive && !m_tree) {
      m_session.requestMetadata(index, id, details);
    }
  });
  m_model.setFolderSizeLookup([this](EntryId id) -> std::optional<std::uint64_t> {
    const auto* totals = folderSize(id);
    return sortsByFolderSize() && totals && totals->phase == FolderTotalsPhase::Complete ? std::optional(totals->bytes)
                                                                                         : std::nullopt;
  });
  m_model.setFolderItemsLookup([this](EntryId id) -> std::optional<std::uint64_t> {
    const auto* count = folderItems(id);
    return count ? std::optional(count->items) : std::nullopt;
  });
  for (std::size_t index = 0; index < m_folderSizeSlots.size(); ++index) {
    m_folderSizeSlots[index].service.setChangedCallback([this, index] { folderSizeSlotChanged(index); });
    m_folderSizeSlots[index].service.setNetworkFilesystemCheck(networkCheck);
    m_folderSizeSlots[index].service.setSameDeviceOnly(true);
    m_folderSizeSlots[index].service.setItemLimit(m_folderSizeLimit);
  }
  updateMetadataPolicy();
}

luciole::BrowserController::~BrowserController() {
  if (m_groupDateTimer != 0) {
    g_source_remove(m_groupDateTimer);
  }
  m_lifetime.reset();
  m_mount.reset();
  m_duplicateToken.cancel();
  m_typedTextToken.cancel();
  cancelSearchTimeout();
  cancelFolderSort();
  m_activation->resolved = {};
  m_activation->token.cancel();
  m_session.setChangedCallback({});
  m_search.setChangedCallback({});
  m_model.setChangedCallback({});
  m_model.setMetadataRequestedCallback({});
  m_model.setFolderSizeLookup({});
  m_model.setFolderItemsLookup({});
  cancelFolderItems();
  m_tree.reset();
}

void luciole::BrowserController::advanceContext() {
  if (m_mount) {
    m_mount->cancel();
  }
  m_mountAttempted = false;
  m_pendingMetadata.clear();
  m_duplicateToken.cancel();
  m_duplicateFactsPending = false;
  m_restoreBulkMetadata = false;
  cancelSearchTimeout();
  cancelFolderSort();
  m_contextSerial = ++nextContext;
  m_typedTextToken.cancel();
  m_activation->token.cancel();
  m_activation->token = CancelToken{};
}

void luciole::BrowserController::setChangedCallback(std::function<void()> callback) { m_changed = std::move(callback); }
void luciole::BrowserController::setFileActivatedCallback(std::function<void(const Location&)> callback) {
  m_fileActivated = std::move(callback);
}

void luciole::BrowserController::setCaptureViewport(std::function<BrowseViewport()> callback) {
  m_captureViewport = std::move(callback);
}
void luciole::BrowserController::setViewDefaults(ViewMode mode, int iconSize) {
  m_defaults.mode = mode;
  m_defaults.iconSize = iconSize;
}
void luciole::BrowserController::setDefaultSort(SortOptions sort) {
  m_defaultSort = sort;
  applyFolderView(false);
}
void luciole::BrowserController::setRecentSort(SortOptions sort) {
  m_recentSort = sort;
  applyFolderView(false);
}
std::optional<luciole::FolderView> luciole::BrowserController::folderView() const {
  if (m_folderViews == nullptr || m_history.empty()) {
    return std::nullopt;
  }
  return m_folderViews->lookup(m_history[m_historyIndex].location);
}
void luciole::BrowserController::applyFolderView(bool viewMode) {
  const auto view = folderView();
  m_model.setSort(view && view->sort ? *view->sort : fallbackSort());
  m_sortedForRecent = !m_history.empty() && m_history[m_historyIndex].location.isRecent();
  if (!viewMode || m_history.empty() || m_defaults.mode == ViewMode::Miller) {
    return;
  }
  const auto mode = view && view->mode ? *view->mode : m_defaults.mode;
  m_viewport.mode = mode;
  m_history[m_historyIndex].viewport.mode = mode;
}
void luciole::BrowserController::reapplyFolderView() { applyFolderView(true); }
const luciole::SortOptions& luciole::BrowserController::fallbackSort() const {
  return !m_history.empty() && m_history[m_historyIndex].location.isRecent() ? m_recentSort : m_defaultSort;
}
std::optional<luciole::BrowseViewport> luciole::BrowserController::takeRestoredViewport() {
  return std::exchange(m_restoredViewport, std::nullopt);
}
std::optional<luciole::BrowserController::Reference>
luciole::BrowserController::reference(std::optional<EntryId> id) const {
  const auto* entry = id ? m_model.entry(*id) : nullptr;
  auto identity = entry ? entry->identity() : std::nullopt;
  if (!identity) {
    return std::nullopt;
  }
  return Reference{entry->location().uri(), std::move(*identity)};
}
void luciole::BrowserController::saveVisit() {
  if (m_history.empty() || m_restoring) {
    return;
  }
  auto& visit = m_history[m_historyIndex];
  visit.query = m_query;
  if (m_captureViewport) {
    visit.viewport = m_captureViewport();
  }
  visit.selected.clear();
  visit.selected.reserve(m_model.selection().selected.size());
  for (const auto id : m_model.selectedIds()) {
    if (auto item = reference(id)) {
      visit.selected.push_back(std::move(*item));
    }
  }
  visit.focus = reference(m_model.selection().focused);
  visit.anchor = reference(m_model.selection().anchor);
  visit.first = reference(visit.viewport.first);
  visit.viewport.first.reset();
}
void luciole::BrowserController::loadVisit() {
  const auto destination = m_history[m_historyIndex].location;
  const auto query = m_history[m_historyIndex].query;
  m_viewport = m_history[m_historyIndex].viewport;
  // Entering or leaving Recent changes the sort even without per-folder views.
  if (folderView() || destination.isRecent() != m_sortedForRecent) {
    // The listing is replaced next, so the re-sort need not be published.
    m_publishing = true;
    applyFolderView(true);
    m_publishing = false;
  }
  m_restoredViewport.reset();
  m_restoring = true;
  ++m_visitSerial;
  m_message.clear();
  m_query = query;
  m_searchComposing = false;
  m_searchActive = false;
  advanceContext();
  m_switchingSources = true;
  m_search.cancel();
  m_switchingSources = false;
  if (query.empty() || !m_searchRecursive) {
    m_session.open(destination);
  } else {
    // Browse metadata continues loading independently of the search projection.
    m_session.open(destination);
    m_searchActive = true;
    m_search.start(destination, query, m_model.filter().showHidden, m_model.filter().showBackups);
  }
}
void luciole::BrowserController::open(const Location& location) {
  const auto destination = location; // NOLINT(performance-unnecessary-copy-initialization)
  if (waitForVisitMetadata([this, destination] { open(destination); })) {
    return;
  }
  if (!m_history.empty() && m_history[m_historyIndex].location == destination) {
    m_restoring = false;
    m_restoredViewport.reset();
    if (!m_query.empty()) {
      m_query.clear();
      m_searchActive = false;
      m_searchComposing = false;
      advanceContext();
      m_search.cancel();
    }
    refresh();
    return;
  }
  saveVisit();
  if (!m_history.empty()) {
    m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(m_historyIndex + 1), m_history.end());
  }
  m_history.push_back({destination, {}, m_defaults, {}, {}, {}, {}});
  if (m_history.size() > 128) {
    m_history.erase(m_history.begin());
  }
  m_historyIndex = m_history.size() - 1;
  loadVisit();
}

std::optional<luciole::Location> luciole::BrowserController::resolveText(const std::string& text) {
  if (text.empty()) {
    showMessage(i18n::tr("browser.browser-controller.enter-path-or-uri"));
    return std::nullopt;
  }
  try {
    const auto base = m_model.snapshot().location ? *m_model.snapshot().location
                                                  : Location::fromPath(std::filesystem::current_path().native());
    return resolveLocationText(text, base);
  } catch (const std::exception& error) {
    showMessage(error.what());
    return std::nullopt;
  }
}

bool luciole::BrowserController::openText(const std::string& text) {
  const auto location = resolveText(text);
  if (!location) {
    return false;
  }
  open(*location);
  return true;
}

bool luciole::BrowserController::openTypedText(
    const std::string& text, std::function<void(const Location&)> revealFile
) {
  const auto location = resolveText(text);
  if (!location) {
    return false;
  }
  m_typedTextToken.cancel();
  m_typedTextToken = CancelToken{};
  const auto token = m_typedTextToken;
  const std::weak_ptr<int> lifetime = m_lifetime;
  // Anything but a file, including a missing path, opens as before so the folder load reports it.
  queryFileType(
      *location, token,
      [this, lifetime, token, target = *location,
       revealFile = std::move(revealFile)](std::expected<FileType, FileError> type) {
        if (lifetime.expired() || token.cancelled()) {
          return;
        }
        const auto parent = target.parent();
        if (!type || (*type != FileType::Regular && *type != FileType::Special) || !parent) {
          open(target);
          return;
        }
        open(*parent);
        revealFile(target);
      }
  );
  return true;
}

void luciole::BrowserController::home() { (void)openText("~"); }

bool luciole::BrowserController::canBack() const { return !m_history.empty() && m_historyIndex > 0; }
bool luciole::BrowserController::canForward() const {
  return !m_history.empty() && m_historyIndex + 1 < m_history.size();
}
std::vector<luciole::Location> luciole::BrowserController::visitedLocations() const {
  return m_history
      | std::views::take(m_historyIndex + 1)
      | std::views::transform(&Visit::location)
      | std::ranges::to<std::vector>();
}

bool luciole::BrowserController::back() {
  if (!canBack()) {
    return false;
  }
  if (waitForVisitMetadata([this] { (void)back(); })) {
    return true;
  }
  saveVisit();
  --m_historyIndex;
  loadVisit();
  return true;
}
bool luciole::BrowserController::forward() {
  if (!canForward()) {
    return false;
  }
  if (waitForVisitMetadata([this] { (void)forward(); })) {
    return true;
  }
  saveVisit();
  ++m_historyIndex;
  loadVisit();
  return true;
}

bool luciole::BrowserController::canUp() const {
  if (!m_model.snapshot().location) {
    return false;
  }
  return m_model.snapshot().location->parent().has_value();
}

bool luciole::BrowserController::up() {
  if (!m_model.snapshot().location) {
    return false;
  }
  const auto parent = m_model.snapshot().location->parent();
  if (!parent) {
    return false;
  }
  open(*parent);
  return true;
}

void luciole::BrowserController::refresh() {
  if (m_mount) {
    m_mount->cancel();
  }
  m_mountAttempted = false;
  m_message.clear();
  if (m_query.empty() || !m_searchRecursive) {
    if (m_tree && m_query.empty()) {
      m_tree->refresh();
    }
    m_session.refresh();
  } else {
    startSearch();
  }
}

void luciole::BrowserController::stop() {
  if (m_tree) {
    m_tree->clear();
  }
  m_restoring = false;
  m_restoredViewport.reset();
  advanceContext();
  if (m_query.empty() || !m_searchRecursive) {
    m_session.cancel();
  } else {
    m_searchActive = false;
    m_search.cancel();
    auto snapshot = m_model.snapshot();
    snapshot.status = DirectoryStatus::Cancelled;
    publish(std::move(snapshot));
  }
}

void luciole::BrowserController::toggleHidden() {
  auto filter = m_model.filter();
  filter.showHidden = !filter.showHidden;
  m_model.setFilter(std::move(filter));
  if (!m_query.empty() && m_searchRecursive) {
    refresh();
  }
}

void luciole::BrowserController::setShowBackups(bool showBackups) {
  if (m_model.filter().showBackups == showBackups) {
    return;
  }
  auto filter = m_model.filter();
  filter.showBackups = showBackups;
  m_model.setFilter(std::move(filter));
  if (!m_query.empty() && m_searchRecursive) {
    refresh();
  }
}

void luciole::BrowserController::setSearchRecursive(bool recursive) {
  if (m_searchRecursive == recursive) {
    return;
  }
  m_searchRecursive = recursive;
  m_restoring = false;
  m_restoredViewport.reset();
  advanceContext();
  m_searchActive = false;
  m_search.cancel();
  if (recursive && !m_query.empty()) {
    startSearch();
  } else {
    publish(m_session.snapshot());
  }
}

void luciole::BrowserController::applyQueryFilter() {
  auto filter = m_model.filter();
  filter.text = m_searchRecursive ? std::string{} : m_query;
  m_model.setFilter(std::move(filter));
}

void luciole::BrowserController::cancelSearchTimeout() {
  if (auto* source = std::exchange(m_searchTimeout, nullptr)) {
    g_source_destroy(source);
    g_source_unref(source);
  }
  m_searchPending = false;
}

void luciole::BrowserController::scheduleSearch() {
  if (!m_searchPending || m_searchComposing) {
    return;
  }
  if (m_searchTimeout) {
    g_source_destroy(m_searchTimeout);
    g_source_unref(m_searchTimeout);
  }
  m_searchTimeout = g_timeout_source_new(175);
  g_source_set_callback(
      m_searchTimeout,
      [](gpointer data) -> gboolean {
        auto* owner = static_cast<BrowserController*>(data);
        auto* source = std::exchange(owner->m_searchTimeout, nullptr);
        g_source_unref(source);
        // startSearch may publish to an observer that destroys the controller.
        owner->startSearch();
        return G_SOURCE_REMOVE;
      },
      this, nullptr
  );
  g_source_attach(m_searchTimeout, g_main_context_default());
}

void luciole::BrowserController::startSearch() {
  cancelSearchTimeout();
  if (!m_searchRecursive || m_query.empty() || !m_session.snapshot().location) {
    return;
  }
  m_searchActive = true;
  m_search.start(*m_session.snapshot().location, m_query, m_model.filter().showHidden, m_model.filter().showBackups);
}

void luciole::BrowserController::publishPendingSearch() {
  publish(
      {.location = m_session.snapshot().location,
       .status = DirectoryStatus::Loading,
       .entries = {},
       .error = std::nullopt,
       .monitorError = std::nullopt,
       .incrementalResults = true}
  );
}

void luciole::BrowserController::editSearchQuery(std::string text) {
  if (m_query == text) {
    return;
  }
  m_restoring = false;
  m_restoredViewport.reset();
  advanceContext();
  m_searchActive = false;
  m_query = std::move(text);
  m_message.clear();
  m_search.cancel();
  if (!m_searchRecursive) {
    if (m_tree && (m_query.empty() || m_model.filter().text.empty())) {
      publish(m_session.snapshot());
    } else {
      applyQueryFilter();
    }
    return;
  }
  if (m_query.empty()) {
    publish(m_session.snapshot());
    return;
  }
  m_searchPending = true;
  scheduleSearch();
  publishPendingSearch();
}

void luciole::BrowserController::submitSearchQuery() {
  if (m_searchPending && !m_searchComposing) {
    startSearch();
  }
}

void luciole::BrowserController::setSearchComposing(bool composing) {
  if (m_searchComposing == composing) {
    return;
  }
  m_searchComposing = composing;
  if (!m_searchPending) {
    return;
  }
  if (composing) {
    if (auto* source = std::exchange(m_searchTimeout, nullptr)) {
      g_source_destroy(source);
      g_source_unref(source);
    }
  } else {
    scheduleSearch();
  }
}

void luciole::BrowserController::setSearchQuery(std::string text) {
  if (m_query == text) {
    submitSearchQuery();
    return;
  }
  m_restoring = false;
  m_restoredViewport.reset();
  advanceContext();
  m_searchActive = false;
  m_query = std::move(text);
  m_message.clear();
  if (m_query.empty() || !m_searchRecursive) {
    m_search.cancel();
    publish(m_session.snapshot());
  } else {
    startSearch();
  }
}

void luciole::BrowserController::updateMetadataPolicy() {
  if (m_updatingMetadata) {
    return;
  }
  m_updatingMetadata = true;
  const std::weak_ptr<int> lifetime = m_lifetime;
  const bool bulk = m_restoreBulkMetadata || std::ranges::any_of(m_pendingMetadata, [](const PendingMetadata& request) {
                      return request.ids.size() > 512;
                    });
  m_session.setCatalogueEnabled(
      !m_tree
      && m_model.sort().field == SortField::Name
      && m_model.grouping() == Grouping::None
      && m_model.selection().selected.size() <= 512
      && !bulk
  );
  if (lifetime.expired()) {
    return;
  }
  if (m_model.selection().selected.size() <= 512) {
    for (const auto id : m_model.selection().selected) {
      (void)m_model.entry(id);
    }
  }
  m_updatingMetadata = false;
}

bool luciole::BrowserController::whenMetadataReady(
    std::vector<EntryId> ids, std::function<void()> callback, std::uint8_t details
) {
  if (!m_model.metadataPending(ids, details)) {
    return false;
  }
  std::ranges::sort(ids);
  ids.erase(std::ranges::unique(ids).begin(), ids.end());
  m_pendingMetadata.push_back(PendingMetadata{m_contextSerial, std::move(ids), details, std::move(callback)});
  updateMetadataPolicy();
  return true;
}

bool luciole::BrowserController::waitForVisitMetadata(std::function<void()> callback) {
  auto ids = m_model.selectedIds();
  const auto add = [&ids](std::optional<EntryId> id) {
    if (id) {
      ids.push_back(*id);
    }
  };
  add(m_model.selection().focused);
  add(m_model.selection().anchor);
  if (m_captureViewport) {
    add(m_captureViewport().first);
  }
  return whenMetadataReady(std::move(ids), std::move(callback));
}

void luciole::BrowserController::publish(DirectorySnapshot snapshot) {
  snapshot.generation = m_revision = std::max(m_revision, m_model.snapshot().generation) + 1;
  m_publishing = true;
  applyQueryFilter();
  if (m_tree && m_query.empty()) {
    m_tree->setRoot(std::move(snapshot));
  } else {
    if (m_tree) {
      m_tree->clear();
    }
    m_model.applySnapshot(std::move(snapshot));
  }
  const auto status = m_model.snapshot().status;
  if (m_restoring
      && !m_duplicateFactsPending
      && (status == DirectoryStatus::Ready || status == DirectoryStatus::Error)) {
    const auto& visit = m_history[m_historyIndex];
    // Only the visit's own references need resolving; a first visit has none.
    std::unordered_map<std::string_view, std::optional<EntryId>> visible;
    const auto want = [&](const Reference* reference) {
      if (reference != nullptr) {
        visible.try_emplace(reference->uri);
      }
    };
    for (const auto& item : visit.selected) {
      want(&item);
    }
    want(visit.focus ? &*visit.focus : nullptr);
    want(visit.anchor ? &*visit.anchor : nullptr);
    want(visit.first ? &*visit.first : nullptr);
    std::size_t unresolved = visible.size();
    const auto& entries = m_model.snapshot().entries;
    for (std::size_t source = 0; source < entries.size() && unresolved != 0; ++source) {
      const auto id = entries.brief(source).id;
      const auto found = visible.find(entries.location(source).uri());
      if (found != visible.end() && !found->second && std::ranges::contains(m_model.rows(), id)) {
        found->second = id;
        --unresolved;
      }
    }
    std::vector<EntryId> needed;
    for (const auto& [uri, id] : visible) {
      if (id) {
        needed.push_back(*id);
      }
    }
    if (m_model.metadataPending(needed)) {
      m_restoreBulkMetadata = needed.size() > 512;
      m_publishing = false;
      const std::weak_ptr<int> lifetime = m_lifetime;
      updateMetadataPolicy();
      if (!lifetime.expired()) {
        notify();
      }
      return;
    }
    const auto resolve = [&](const std::optional<Reference>& reference) -> std::optional<EntryId> {
      if (!reference) {
        return std::nullopt;
      }
      const auto found = visible.find(reference->uri);
      if (found == visible.end()
          || !found->second
          || m_model.entry(*found->second)->identity() != reference->identity) {
        return std::nullopt;
      }
      return found->second;
    };
    SelectionState selection;
    selection.selected.reserve(visit.selected.size());
    for (const auto& item : visit.selected) {
      if (const auto id = resolve(item)) {
        selection.selected.insert(*id);
      }
    }
    selection.focused = resolve(visit.focus);
    selection.anchor = resolve(visit.anchor);
    auto viewport = visit.viewport;
    viewport.first = resolve(visit.first);
    m_model.restoreInteraction(std::move(selection), viewport.first);
    m_restoredViewport = viewport;
    m_restoring = false;
    m_restoreBulkMetadata = false;
  }
  m_publishing = false;
  const std::weak_ptr<int> lifetime = m_lifetime;
  updateMetadataPolicy();
  if (lifetime.expired()) {
    return;
  }
  std::vector<PendingMetadata> ready;
  std::erase_if(m_pendingMetadata, [&](PendingMetadata& request) {
    if (request.context != m_contextSerial) {
      return true;
    }
    if (m_model.metadataPending(request.ids, request.details)) {
      return false;
    }
    ready.push_back(std::move(request));
    return true;
  });
  const bool sizesDropped = syncFolderSizes();
  const bool itemsDropped = syncFolderItems();
  if (sizesDropped || itemsDropped) {
    // The snapshot was sorted by totals counted before these folders changed; they wait after the counted ones.
    resortFolderTotals();
  }
  m_sortingBySize = m_model.sort().field == SortField::Size;
  m_sortingByItems = m_model.sort().field == SortField::Items;
  m_sortRowCount = m_model.rows().size();
  requestSortFolderSizes();
  requestSortFolderItems();
  notify();
  for (auto& request : ready) {
    if (lifetime.expired()) {
      return;
    }
    if (request.context == m_contextSerial) {
      request.callback();
    }
  }
}

void luciole::BrowserController::releaseLocation(const Location& root) {
  // Before the tree drops expanded rows under root, so their walks are still found and cancelled.
  releaseFolderSizesUnder(root);
  std::erase_if(m_folderItemsCache, [this, &root](const auto& item) {
    const auto* entry = m_model.entry(item.first);
    return entry && locationWithin(entry->location().uri(), root);
  });
  if (const auto* entry = m_folderItemsJob.running ? m_model.entry(m_folderItemsJob.id) : nullptr;
      entry && locationWithin(entry->location().uri(), root)) {
    // Only the running count holds the drive; queued folders are skipped once the listing drops them.
    cancelFolderItems();
    pumpFolderItems();
  }
  if (m_tree) {
    m_tree->releaseLocation(root);
  }
}

bool luciole::BrowserController::folderSizeEligible(const DirectoryEntry& entry) const {
  if (entry.type != FileType::Directory || entry.symlink) {
    return false;
  }
  const auto location = entry.location();
  return location.isNative() && !location.isTrash();
}

void luciole::BrowserController::requestFolderSize(EntryId id) {
  const bool claimed =
      m_folderSizeCache.contains(id) || std::ranges::any_of(m_folderSizeSlots, [id](const FolderSizeSlot& slot) {
        return slot.running && slot.id == id;
      });
  if (!m_folderSizeEnabled || claimed || (!m_folderSizeQueue.empty() && m_folderSizeQueue.back() == id)) {
    return;
  }
  // The queue runs newest first: a bound row moves ahead of folders queued for the sort.
  if (const auto queued = std::ranges::find(m_folderSizeQueue, id); queued != m_folderSizeQueue.end()) {
    m_folderSizeQueue.erase(queued);
  }
  m_folderSizeQueue.push_back(id);
  pumpFolderSizes();
}

void luciole::BrowserController::setFolderSizeEnabled(bool enabled) {
  if (enabled == m_folderSizeEnabled) {
    return;
  }
  m_folderSizeEnabled = enabled;
  if (enabled) {
    requestSortFolderSizes();
  } else {
    cancelFolderSizes();
  }
  // Sizes counted before the switch no longer order folders, and order them again once it is back on.
  resortFolderTotals();
  notify();
}

bool luciole::BrowserController::sortsByFolderSize() const {
  return m_folderSizeEnabled && m_model.sort().field == SortField::Size;
}

void luciole::BrowserController::setFolderSizeLimit(std::size_t items) {
  if (items == m_folderSizeLimit) {
    return;
  }
  m_folderSizeLimit = items;
  for (auto& slot : m_folderSizeSlots) {
    slot.service.setItemLimit(items);
  }
  cancelFolderSizes();
  m_folderSizeCache.clear();
  resortFolderTotals();
  requestSortFolderSizes();
  notify();
}

const luciole::FolderTotalsSnapshot* luciole::BrowserController::folderSize(EntryId id) const {
  const auto found = m_folderSizeCache.find(id);
  return found == m_folderSizeCache.end() ? nullptr : &found->second.totals;
}

void luciole::BrowserController::cancelFolderSizes() {
  m_folderSizeQueue.clear();
  for (auto& slot : m_folderSizeSlots) {
    if (slot.running) {
      slot.id = 0;
      slot.service.cancel();
    }
  }
}

bool luciole::BrowserController::syncFolderSizes() {
  bool resort = false;
  for (auto iterator = m_folderSizeCache.begin(); iterator != m_folderSizeCache.end();) {
    const auto* entry = m_model.entry(iterator->first);
    const auto& cached = iterator->second;
    if (!entry || (cached.etag && (!entry->etag() || *entry->etag() != *cached.etag))) {
      if (entry && cached.totals.phase == FolderTotalsPhase::Complete && m_model.visible(iterator->first)) {
        resort = true;
      }
      iterator = m_folderSizeCache.erase(iterator);
    } else {
      ++iterator;
    }
  }
  for (auto& slot : m_folderSizeSlots) {
    if (slot.running && slot.id != 0 && m_model.entry(slot.id) == nullptr) {
      slot.id = 0;
      slot.service.cancel();
    }
  }
  // Rows that left the listing (navigation, a filter) no longer wait for a walk.
  std::erase_if(m_folderSizeQueue, [this](EntryId id) { return !m_model.visible(id); });
  return resort;
}

void luciole::BrowserController::requestSortFolderSizes() {
  if (!sortsByFolderSize()) {
    return;
  }
  // Once every listed folder has its total, this is one cache lookup per row.
  std::vector<EntryId> wanted;
  for (const auto id : m_model.rows()) {
    if (m_folderSizeCache.contains(id)) {
      continue;
    }
    const auto* entry = m_model.knownEntry(id);
    if (entry && folderSizeEligible(*entry)) {
      wanted.push_back(id);
    }
  }
  if (wanted.empty()) {
    return;
  }
  std::unordered_set<EntryId> claimed(m_folderSizeQueue.begin(), m_folderSizeQueue.end());
  for (const auto& slot : m_folderSizeSlots) {
    if (slot.running) {
      claimed.insert(slot.id);
    }
  }
  std::erase_if(wanted, [&](EntryId id) { return claimed.contains(id); });
  if (wanted.empty()) {
    return;
  }
  // Queued under the bound rows: the queue runs newest first.
  m_folderSizeQueue.insert(m_folderSizeQueue.begin(), wanted.begin(), wanted.end());
  pumpFolderSizes();
}

void luciole::BrowserController::requestFolderItems(EntryId id) {
  const bool claimed = m_folderItemsCache.contains(id) || (m_folderItemsJob.running && m_folderItemsJob.id == id);
  if (claimed || (!m_folderItemsQueue.empty() && m_folderItemsQueue.back() == id)) {
    return;
  }
  // Newest first, as for sizes: a bound row moves ahead of folders queued for the sort.
  if (const auto queued = std::ranges::find(m_folderItemsQueue, id); queued != m_folderItemsQueue.end()) {
    m_folderItemsQueue.erase(queued);
  }
  m_folderItemsQueue.push_back(id);
  pumpFolderItems();
}

const luciole::FolderItemCount* luciole::BrowserController::folderItems(EntryId id) const {
  const auto found = m_folderItemsCache.find(id);
  return found == m_folderItemsCache.end() || !found->second.count ? nullptr : &*found->second.count;
}

luciole::FolderItemRules luciole::BrowserController::folderItemRules() const {
  return {.hidden = m_model.filter().showHidden, .backups = m_model.filter().showBackups};
}

void luciole::BrowserController::pumpFolderItems() {
  while (!m_folderItemsJob.running && !m_folderItemsQueue.empty()) {
    const auto id = m_folderItemsQueue.back();
    m_folderItemsQueue.pop_back();
    const auto* entry = m_model.entry(id);
    if (!entry || !folderSizeEligible(*entry)) {
      continue;
    }
    m_folderItemsJob.id = id;
    m_folderItemsJob.running = true;
    m_folderItemsJob.token = CancelToken{};
    runJob<FolderItemCount>(
        m_folderItemsJob.token,
        [folder = *entry, rules = m_folderItemRules, token = m_folderItemsJob.token, check = m_networkCheck] {
          const auto path = folder.location().nativePath();
          if (check && path && check(*path)) {
            // Network folders stay blank, as their sizes do.
            throwFileError(FileErrorKind::Unsupported, i18n::tr("fs.folder-item-count.network-folder"));
          }
          return countFolderItems(folder, rules, token);
        },
        [this, lifetime = std::weak_ptr(m_lifetime), serial = m_folderItemsJob.serial](auto result) {
          if (!lifetime.expired()) {
            folderItemsCounted(serial, std::move(result));
          }
        }
    );
  }
}

void luciole::BrowserController::folderItemsCounted(std::uint64_t serial, JobResult<FolderItemCount> result) {
  if (serial != m_folderItemsJob.serial) {
    return;
  }
  const auto id = std::exchange(m_folderItemsJob.id, 0);
  m_folderItemsJob.running = false;
  const auto* entry = m_model.entry(id);
  if (entry && (result || result.error().kind != FileErrorKind::Cancelled)) {
    m_folderItemsCache.insert_or_assign(
        id, FolderItemsCache{result ? std::optional(*result) : std::nullopt, entry->etag()}
    );
    if (result) {
      scheduleFolderSort();
    }
  }
  pumpFolderItems();
  notify();
}

bool luciole::BrowserController::syncFolderItems() {
  bool resort = false;
  for (auto iterator = m_folderItemsCache.begin(); iterator != m_folderItemsCache.end();) {
    const auto* entry = m_model.entry(iterator->first);
    const auto& cached = iterator->second;
    if (!entry || (cached.etag && (!entry->etag() || *entry->etag() != *cached.etag))) {
      resort |= entry && cached.count && m_model.visible(iterator->first);
      iterator = m_folderItemsCache.erase(iterator);
    } else {
      ++iterator;
    }
  }
  if (m_folderItemsJob.running && m_model.entry(m_folderItemsJob.id) == nullptr) {
    cancelFolderItems();
  }
  std::erase_if(m_folderItemsQueue, [this](EntryId id) { return !m_model.visible(id); });
  return resort;
}

void luciole::BrowserController::cancelFolderItems() {
  m_folderItemsQueue.clear();
  if (m_folderItemsJob.running) {
    // The serial drops the cancelled count's late reply.
    ++m_folderItemsJob.serial;
    m_folderItemsJob.token.cancel();
    m_folderItemsJob.running = false;
    m_folderItemsJob.id = 0;
  }
}

void luciole::BrowserController::requestSortFolderItems() {
  if (m_model.sort().field != SortField::Items) {
    return;
  }
  std::unordered_set<EntryId> claimed(m_folderItemsQueue.begin(), m_folderItemsQueue.end());
  if (m_folderItemsJob.running) {
    claimed.insert(m_folderItemsJob.id);
  }
  std::vector<EntryId> wanted;
  for (const auto id : m_model.rows()) {
    if (m_folderItemsCache.contains(id) || claimed.contains(id)) {
      continue;
    }
    const auto* entry = m_model.knownEntry(id);
    if (entry && folderSizeEligible(*entry)) {
      wanted.push_back(id);
    }
  }
  // Queued under the bound rows: the queue runs newest first.
  m_folderItemsQueue.insert(m_folderItemsQueue.begin(), wanted.begin(), wanted.end());
  pumpFolderItems();
}

void luciole::BrowserController::cancelFolderSort() {
  if (auto* source = std::exchange(m_folderSortTimeout, nullptr)) {
    g_source_destroy(source);
    g_source_unref(source);
  }
}

void luciole::BrowserController::scheduleFolderSort() {
  // Not restarted by later totals: a long run of walks still re-sorts every 250 ms.
  if (m_folderSortTimeout || (!sortsByFolderSize() && m_model.sort().field != SortField::Items)) {
    return;
  }
  m_folderSortTimeout = g_timeout_source_new(250);
  g_source_set_callback(
      m_folderSortTimeout,
      [](gpointer data) -> gboolean {
        auto* owner = static_cast<BrowserController*>(data);
        auto* source = std::exchange(owner->m_folderSortTimeout, nullptr);
        g_source_unref(source);
        owner->resortFolderTotals();
        // notify may reach an observer that destroys the controller.
        owner->notify();
        return G_SOURCE_REMOVE;
      },
      this, nullptr
  );
  g_source_attach(m_folderSortTimeout, g_main_context_default());
}

void luciole::BrowserController::resortFolderTotals() {
  m_publishing = true;
  m_model.folderSizesChanged();
  m_model.folderItemsChanged();
  m_publishing = false;
}

void luciole::BrowserController::pumpFolderSizes() {
  for (auto& slot : m_folderSizeSlots) {
    while (!slot.running && !m_folderSizeQueue.empty()) {
      const auto id = m_folderSizeQueue.back();
      m_folderSizeQueue.pop_back();
      const auto* entry = m_model.entry(id);
      if (!entry || !folderSizeEligible(*entry)) {
        continue;
      }
      const std::array<DirectoryEntry, 1> root{*entry};
      slot.id = id;
      slot.running = true;
      (void)slot.service.start(root);
    }
  }
}

void luciole::BrowserController::folderSizeSlotChanged(std::size_t index) {
  auto& slot = m_folderSizeSlots[index];
  if (!slot.running) {
    return;
  }
  const auto& totals = slot.service.snapshot();
  if (totals.phase == FolderTotalsPhase::Running) {
    return;
  }
  slot.running = false;
  const bool cacheable = totals.phase == FolderTotalsPhase::Complete || totals.phase == FolderTotalsPhase::Unsupported;
  if (cacheable && slot.id != 0) {
    if (const auto* entry = m_model.entry(slot.id)) {
      m_folderSizeCache.insert_or_assign(slot.id, FolderSizeCache{totals, entry->etag()});
      if (totals.phase == FolderTotalsPhase::Complete) {
        scheduleFolderSort();
      }
    }
  }
  slot.id = 0;
  pumpFolderSizes();
  notify();
}

void luciole::BrowserController::releaseFolderSizesUnder(const Location& root) {
  std::erase_if(m_folderSizeCache, [this, &root](const auto& item) {
    const auto* entry = m_model.entry(item.first);
    return entry && locationWithin(entry->location().uri(), root);
  });
  for (auto& slot : m_folderSizeSlots) {
    if (!slot.running || slot.id == 0) {
      continue;
    }
    const auto* entry = m_model.entry(slot.id);
    if (entry && locationWithin(entry->location().uri(), root)) {
      slot.id = 0;
      slot.service.cancel();
    }
  }
}

void luciole::BrowserController::setExpandableFolders(bool enabled) {
  if (enabled == expandableFolders()) {
    return;
  }
  m_tree.reset();
  if (enabled) {
    m_tree = std::make_unique<DirectoryTree>(m_model);
  }
  updateMetadataPolicy();
  if (m_query.empty()) {
    publish(m_session.snapshot());
  }
}
bool luciole::BrowserController::treeLoading() const { return m_tree && m_query.empty() && m_tree->busy(); }
bool luciole::BrowserController::toggleFolder(EntryId id) { return m_tree && m_query.empty() && m_tree->toggle(id); }
luciole::TreeRowInfo luciole::BrowserController::treeRow(EntryId id) const {
  return m_tree && m_query.empty() ? m_tree->row(id) : TreeRowInfo{};
}
bool luciole::BrowserController::treeKey(bool expand) {
  if (!m_tree || !m_query.empty() || !m_model.selection().focused) {
    return false;
  }
  const auto id = *m_model.selection().focused;
  const auto info = m_tree->row(id);
  if (expand) {
    if (info.expandable && !info.expanded) {
      (void)m_tree->expand(id);
    } else if (info.expanded) {
      const auto found = std::ranges::find_if(m_model.rows(), [&](auto row) { return m_model.treeParent(row) == id; });
      if (found != m_model.rows().end()) {
        m_model.select(*found);
      }
    }
  } else if (info.expanded) {
    (void)m_tree->collapse(id);
  } else if (const auto parent = m_model.treeParent(id)) {
    m_model.select(*parent);
  }
  return true;
}

void luciole::BrowserController::activate(EntryId id) {
  const auto* entry = m_model.entry(id);
  if (entry == nullptr || std::ranges::find(m_model.rows(), id) == m_model.rows().end()) {
    return;
  }
  const auto location = entry->location();
  if (location.isTrash()) {
    if (entry->type == FileType::Directory && !entry->symlink) {
      open(location);
    } else {
      showMessage(i18n::tr("browser.browser-controller.restore-this-item-before-opening"));
    }
  } else if (location.isRecent()) {
    // A Recent item opens its file, or enters its folder.
    if (const auto* target = entry->recentTarget(); target && entry->type == FileType::Directory) {
      open(*target);
    } else if (target && m_fileActivated) {
      const auto callback = m_fileActivated;
      callback(*target);
    } else {
      showMessage(i18n::tr("browser.browser-controller.this-recent-item-no-longer"));
    }
  } else if (entry->symlink) {
    queryFileType(
        location, m_activation->token,
        [state = m_activation, id, target = location,
         context = m_contextSerial](std::expected<FileType, FileError> type) {
          const auto callback = state->resolved;
          if (callback && (type || type.error().kind != FileErrorKind::Cancelled)) {
            callback(id, target, context, type);
          }
        }
    );
  } else if (entry->type == FileType::Shortcut) {
    if (const auto* target = entry->shortcutTarget(); target && *target != location) {
      open(*target);
    } else {
      showMessage(i18n::tr("browser.browser-controller.this-network-location-has-no"));
    }
  } else if (entry->type == FileType::Mountable) {
    activateMountable(location);
  } else if (entry->type == FileType::Directory) {
    open(location);
  } else if (m_fileActivated) {
    const auto callback = m_fileActivated;
    callback(location);
  } else {
    showMessage(i18n::tr("browser.browser-controller.opening-files-not-available-yet"));
  }
}

void luciole::BrowserController::showMessage(std::string message) {
  m_message = std::move(message);
  notify();
}

void luciole::BrowserController::notify() const {
  const auto callback = m_changed;
  if (callback) {
    callback();
  }
}

void luciole::BrowserController::duplicateFrom(BrowserController& source) {
  if (&source == this) {
    return;
  }
  const std::weak_ptr<int> lifetime = m_lifetime;
  source.saveVisit();
  const auto entries = source.m_model.snapshot().entries;
  const auto selected = source.m_model.selectedIds();
  const auto focus = source.m_model.selection().focused;
  const auto anchor = source.m_model.selection().anchor;
  const auto viewport = source.m_captureViewport ? source.m_captureViewport() : source.m_viewport;
  auto wanted = selected;
  for (const auto id : {focus, anchor, viewport.first}) {
    if (id) {
      wanted.push_back(*id);
    }
  }
  const bool pending = source.m_model.metadataPending(wanted);
  std::unordered_map<EntryId, std::string> uris;
  if (pending) {
    for (const auto id : wanted) {
      if (const auto location = source.m_model.location(id)) {
        uris.emplace(id, location->uri());
      }
    }
  }
  m_defaults = source.m_defaults;
  m_defaultSort = source.m_defaultSort;
  m_recentSort = source.m_recentSort;
  m_sortedForRecent = source.m_sortedForRecent;
  m_folderViews = source.m_folderViews;
  m_searchRecursive = source.m_searchRecursive;
  m_history = source.m_history;
  m_historyIndex = source.m_historyIndex;
  m_publishing = true;
  m_model.setSort(source.m_model.sort());
  m_model.setFilter({source.m_model.filter().showHidden, {}, source.m_model.filter().showBackups});
  m_publishing = false;
  if (!m_history.empty()) {
    loadVisit();
  }
  if (lifetime.expired() || !pending) {
    return;
  }
  m_duplicateFactsPending = true;
  m_duplicateToken = CancelToken{};
  const auto token = m_duplicateToken;
  const auto context = m_contextSerial;
  queryEntryIdentities(
      entries, std::move(wanted), token,
      [this, lifetime, token, context, selected, focus, anchor, first = viewport.first,
       uris = std::move(uris)](std::expected<EntryIdentities, FileError> identities) {
        if (lifetime.expired() || token.cancelled() || context != m_contextSerial) {
          return;
        }
        const auto reference = [&](std::optional<EntryId> id) -> std::optional<Reference> {
          if (!id || !identities) {
            return std::nullopt;
          }
          const auto found = identities->find(*id);
          const auto uri = uris.find(*id);
          if (found == identities->end() || uri == uris.end()) {
            return std::nullopt;
          }
          return Reference{uri->second, found->second};
        };
        auto& visit = m_history[m_historyIndex];
        visit.selected.clear();
        for (const auto id : selected) {
          if (auto ref = reference(id)) {
            visit.selected.push_back(std::move(*ref));
          }
        }
        visit.focus = reference(focus);
        visit.anchor = reference(anchor);
        visit.first = reference(first);
        m_duplicateFactsPending = false;
        m_restoring = true;
        publish(m_session.snapshot());
      }
  );
}
