#include "app/page/disk_usage_controller.h"

#include "app/page/page_context.h"
#include "app/page/trash_controller.h"
#include "browser/browser_controller.h"
#include "browser/location_presentation.h"
#include "clipboard/text_clipboard.h"
#include "config/keybinds.h"
#include "config/settings.h"
#include "core/deferred_call.h"
#include "core/input/key_symbols.h"
#include "core/ui_phase.h"
#include "fs/file_query.h"
#include "fs/native_listing.h"
#include "i18n/i18n.h"
#include "platform/desktop_integration.h"
#include "render/scene/input_dispatcher.h"
#include "ui/browser/file_error_text.h"
#include "ui/controls/disk_usage_view.h"
#include "ui/palette.h"
#include "wayland/wayland_seat.h"

#include <cstdint>
#include <utility>
#include <vector>

DiskUsageController::DiskUsageController(PageContext& page, luciole::FileIconCache& icons, TrashController& trash)
    : m_page(page), m_icons(icons), m_trash(trash) {
  m_service.setNetworkFilesystemCheck([](const std::string& path) { return luciole::networkFilesystem(path); });
  m_service.setChangedCallback([this] {
    m_dirty = true;
    m_page.surface().requestUpdate();
  });
}

DiskUsageController::~DiskUsageController() { m_service.clear(); }

void DiskUsageController::open(const luciole::Location& location) {
  m_root = location;
  m_wanted = true;
  m_dirty = true;
  m_pendingRemoveJob.reset();
  m_removalQuery.cancel();
  startScan(location);
  m_page.surface().requestUpdate();
}

void DiskUsageController::startScan(const luciole::Location& location) {
  m_service.setItemLimit(luciole::diskUsageItemLimit(m_page.settings().diskUsageLimit));
  (void)m_service.start(location);
}

void DiskUsageController::rescan() {
  if (!m_root) {
    return;
  }
  if (m_view != nullptr) {
    if (const auto current = m_view->currentLocation()) {
      m_view->reanchorTo(*current);
    }
  }
  startScan(*m_root);
}

void DiskUsageController::openInTab(const luciole::Location& location) {
  m_page.browser().open(location);
  // Closing destroys the view, whose button may still be running this click.
  deferClose();
}

void DiskUsageController::revealFile(const luciole::Location& location) {
  const auto parent = location.parent();
  if (!parent) {
    return;
  }
  m_page.browser().open(*parent);
  m_page.revealOnReload({location});
  deferClose();
}

void DiskUsageController::copyPath(const luciole::Location& location) {
  if (m_page.clipboard().available()) {
    m_page.clipboard().setClipboardText(luciole::locationEditText(location));
  }
}

void DiskUsageController::removeItem(const luciole::Location& location, bool permanent) {
  // Any removal request supersedes a permanent deletion still looking up its item.
  m_removalQuery.cancel();
  if (m_page.operationsBusy()) {
    return;
  }
  if (!permanent) {
    if (const auto id = m_trash.trashLocations({location})) {
      m_pendingRemoveJob = id;
    }
    return;
  }
  // Permanent deletion verifies the item's identity and etag, which only a fresh query provides.
  // open(), close() and the next removal cancel this query, so a late reply never acts on stale state.
  m_removalQuery = luciole::CancelToken{};
  luciole::queryFileDetails(
      location, m_removalQuery,
      [this, lifetime = std::weak_ptr(m_lifetime),
       location](std::expected<luciole::FileDetails, luciole::FileError> details) {
        if (lifetime.expired() || m_view == nullptr || m_page.operationsBusy()) {
          return;
        }
        if (!details) {
          m_page.actionError(luciole::fileErrorText(details.error()));
          return;
        }
        luciole::DirectoryEntry entry{
            .place = location,
            .name = location.basename().value_or(std::string{}),
            .type = details->type,
            .size = details->size,
            .modifiedSeconds = details->modifiedSeconds,
        };
        entry.symlink = details->linkTarget.has_value();
        entry.setIdentity(details->identity);
        entry.setEtag(details->etag);
        if (const auto id = m_trash.deleteItems({std::move(entry)})) {
          m_pendingRemoveJob = id;
        }
      }
  );
}

void DiskUsageController::showContextMenu(
    const luciole::Location& location, bool directory, float sceneX, float sceneY
) {
  enum MenuId : std::int32_t { OpenFolder = 1, MoveToTrash, DeletePermanently, CopyPath };
  std::vector<ContextMenuControlEntry> entries;
  if (directory) {
    entries.push_back({.id = OpenFolder, .label = i18n::tr("ui.disk-usage-view.open-folder"), .glyph = "folder-open"});
  }
  const bool canRemove =
      !m_page.operationsBusy() && location.nativePath().has_value() && !location.isTrash() && location.parent();
  entries.push_back(
      {.id = MoveToTrash,
       .label = i18n::tr("browser.action-registry.move-to-trash"),
       .enabled = canRemove,
       .glyph = "trash"}
  );
  if (m_page.settings().showPermanentDeletion) {
    entries.push_back(
        {.id = DeletePermanently,
         .label = i18n::tr("browser.action-registry.delete-permanently"),
         .enabled = canRemove,
         .glyph = "trash-x",
         .destructive = true}
    );
  }
  if (m_page.clipboard().available()) {
    entries.push_back({.label = "", .separator = true});
    entries.push_back({.id = CopyPath, .label = i18n::tr("browser.action-registry.copy-path"), .glyph = "copy"});
  }
  applyContextMenuIconPreference(entries, m_page.settings().contextMenuIcons);
  m_page.showContextMenu(
      std::move(entries),
      [this, lifetime = std::weak_ptr(m_lifetime), location](int id) {
        if (lifetime.expired() || m_view == nullptr) {
          return;
        }
        switch (id) {
        case OpenFolder:
          openInTab(location);
          break;
        case MoveToTrash:
          removeItem(location, false);
          break;
        case DeletePermanently:
          removeItem(location, true);
          break;
        case CopyPath:
          copyPath(location);
          break;
        default:
          break;
        }
      },
      {sceneX, sceneY, 1.0F, 1.0F}
  );
}

void DiskUsageController::onTrashFinished(luciole::JobId jobId) {
  if (m_pendingRemoveJob != jobId) {
    return;
  }
  m_pendingRemoveJob.reset();
  // Rescan whatever the outcome: a failed or cancelled removal may still have removed part of a folder.
  if (m_view != nullptr && m_root) {
    rescan();
  }
}

void DiskUsageController::jobsChanged() {
  if (m_view != nullptr) {
    m_dirty = true;
    m_page.surface().requestUpdate();
  }
}

void DiskUsageController::navigateHistory(bool back) {
  if (m_view != nullptr && m_view->navigateHistory(back)) {
    m_page.surface().requestLayout();
  }
}

void DiskUsageController::notice(std::string message) {
  if (m_view != nullptr) {
    m_view->setNotice(std::move(message));
    m_page.surface().requestLayout();
  }
}

void DiskUsageController::deferClose() {
  DeferredCall::callLater([this, lifetime = std::weak_ptr(m_lifetime)] {
    if (!lifetime.expired()) {
      close();
    }
  });
}

void DiskUsageController::close() {
  m_wanted = false;
  m_dirty = false;
  m_pendingRemoveJob.reset();
  m_removalQuery.cancel();
  m_service.clear();
  if (m_view == nullptr) {
    return;
  }
  auto* view = std::exchange(m_view, nullptr);
  m_page.closePopup();
  m_page.dispatcher().cancelPointerCapture();
  auto removed = m_page.sceneRoot().removeChild(view);
  m_page.focusFileList();
  m_page.surface().requestLayout();
}

void DiskUsageController::onFrame() {
  if (std::exchange(m_dirty, false)) {
    sync();
  }
}

void DiskUsageController::sync() {
  UiPhaseScope phase(UiPhase::Layout);
  if (m_wanted && m_view == nullptr) {
    m_page.prepareOverlay();
    auto root = std::make_unique<luciole::DiskUsageView>(
        m_icons, m_chartMode,
        luciole::DiskUsageView::Callbacks{
            .close = [this] { deferClose(); },
            .rescan = [this] { rescan(); },
            .cancel = [this] { m_service.cancel(); },
            .openFolder = [this](const luciole::Location& location) { openInTab(location); },
            .removeItem =
                [this](const luciole::Location& location, bool permanent) { removeItem(location, permanent); },
            .contextMenu = [this](
                               const luciole::Location& location, bool directory, float sceneX, float sceneY
                           ) { showContextMenu(location, directory, sceneX, sceneY); },
            .chartModeChanged = [this](luciole::DiskUsageChartMode mode) { m_chartMode = mode; },
            .revealFile = [this](const luciole::Location& location) { revealFile(location); },
            .copyPath = [this](const luciole::Location& location) { copyPath(location); },
        }
    );
    m_view = root.get();
    root->setFill(colorSpecFromRole(ColorRole::Surface, static_cast<float>(m_page.settings().backgroundOpacity)));
    root->setParticipatesInLayout(false);
    root->setZIndex(1000);
    m_page.sceneRoot().addChild(std::move(root));
    m_page.dispatcher().cancelPointerCapture();
    m_page.dispatcher().setFocus(m_view->focusArea());
  }
  if (m_view != nullptr) {
    m_view->sync(m_service.snapshot());
    m_view->setRemovalEnabled(!m_page.operationsBusy());
    m_page.surface().requestLayout();
  }
}

bool DiskUsageController::key(const KeyboardEvent& event) {
  if (m_view == nullptr) {
    return false;
  }
  if (event.pressed && !event.preedit) {
    if (!event.repeat && luciole::keybindMatches(luciole::KeybindCommand::Cancel, event.sym, event.modifiers)) {
      if (!m_view->clearSelection()) {
        deferClose();
      }
    } else if (
        !event.repeat && luciole::keybindMatches(luciole::KeybindCommand::FocusNext, event.sym, event.modifiers)
    ) {
      (void)m_page.dispatcher().cycleTabFocusInSubtree(m_view, false);
    } else if (
        !event.repeat && luciole::keybindMatches(luciole::KeybindCommand::FocusPrevious, event.sym, event.modifiers)
    ) {
      (void)m_page.dispatcher().cycleTabFocusInSubtree(m_view, true);
    } else if (
        const auto* focused = m_page.dispatcher().focusedArea();
        (focused != nullptr && focused != m_view->focusArea() && KeySymbol::isEnter(event.sym))
        || !m_view->key(event.sym, event.modifiers)
    ) {
      // Enter on a focused toolbar or footer button activates the button, not the selected folder.
      m_page.dispatcher().keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
    }
  } else {
    m_page.dispatcher().keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
  }
  m_page.surface().requestUpdate();
  return true;
}

void DiskUsageController::layout(Renderer& renderer, LayoutRect bounds) {
  if (m_view != nullptr) {
    m_view->arrange(renderer, bounds);
  }
}
