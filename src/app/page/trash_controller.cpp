#include "app/page/trash_controller.h"

#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "config/settings.h"
#include "core/input/key_symbols.h"
#include "core/ui_phase.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"
#include "platform/desktop_integration.h"
#include "render/scene/input_dispatcher.h"
#include "ui/browser/file_error_text.h"
#include "ui/builders.h"
#include "ui/dialogs/dialog_chrome.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/popup_surface.h"
#include "wayland/wayland_seat.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <utility>

TrashController::TrashController(PageContext& page) : m_page(page) {}

bool TrashController::canTrashItems(const std::vector<luciole::DirectoryEntry>& targets) const {
  return m_page.actionState(luciole::BrowserAction::Trash, m_page.requestFor(targets)).enabled;
}

void TrashController::trashItems(const std::vector<luciole::DirectoryEntry>& targets) {
  if (!canTrashItems(targets) || !m_page.targetsCurrent(targets)) {
    m_page.actionError(i18n::tr("app.trash-controller.selection-cannot-be-moved-to"));
    return;
  }
  std::vector<luciole::Location> sources;
  sources.reserve(targets.size());
  for (const auto& target : targets) {
    sources.push_back(target.location());
  }
  (void)trashLocations(std::move(sources));
}

std::optional<luciole::JobId> TrashController::trashLocations(std::vector<luciole::Location> sources) {
  if (sources.empty()
      || sources.size() > 4096
      || m_page.choosing()
      || m_page.operationsBusy()
      || !std::ranges::all_of(sources, [](const luciole::Location& loc) {
           return loc.nativePath().has_value() && !loc.isTrash() && !loc.isRecent() && loc.parent().has_value();
         })) {
    m_page.actionError(i18n::tr("app.trash-controller.selection-cannot-be-moved-to"));
    return std::nullopt;
  }
  m_page.cancelDrag();
  const auto job = m_page.jobs().create<luciole::TrashService>();
  if (!job->service<luciole::TrashService>().prepare(std::move(sources))) {
    m_page.actionError(i18n::tr("app.trash-controller.another-trash-operation-still-finishing"));
    return std::nullopt;
  }
  return job->id();
}

void TrashController::restore(const std::vector<luciole::DirectoryEntry>& targets) {
  m_page.cancelDrag();
  m_page.setActionMessage({});
  if (!m_page.jobs().create<luciole::RestoreService>()->service<luciole::RestoreService>().start(targets)) {
    m_page.actionError(i18n::tr("app.trash-controller.could-not-start-restoring-selection"));
  }
}

void TrashController::restoreChanged(OperationJob& job) {
  const auto& restore = job.service<luciole::RestoreService>();
  if (!restore.busy() && job.takeResult()) {
    const auto& results = restore.results();
    const auto count = [&](luciole::RestoreOutcome outcome) {
      return std::ranges::count(results, outcome, &luciole::RestoreResult::outcome);
    };
    const auto restored = count(luciole::RestoreOutcome::Restored);
    std::string message = restore.moving() ? i18n::trp("app.trash-controller.items-moved-out-of-trash", restored)
                                           : i18n::trp("app.trash-controller.items-restored", restored);
    for (const auto& [outcome, label] :
         {std::pair{luciole::RestoreOutcome::Skipped, "app.trash-controller.count-skipped"},
          std::pair{luciole::RestoreOutcome::Failed, "app.trash-controller.count-failed"},
          std::pair{luciole::RestoreOutcome::Cancelled, "app.trash-controller.count-cancelled"},
          std::pair{luciole::RestoreOutcome::Unconfirmed, "app.trash-controller.count-could-not-be-confirmed"}}) {
      if (const auto amount = count(outcome); amount != 0) {
        message += " · " + i18n::tr(label, "count", amount);
      }
    }
    const auto error = std::ranges::find_if(results, [](const auto& item) { return item.error.has_value(); });
    if (error != results.end()) {
      message += std::format(" · {}: {}", error->displayName, luciole::fileErrorText(error->error));
    }
    m_page.setActionMessage(std::move(message));
    m_page.browser().refresh();
  }
}

std::optional<luciole::JobId> TrashController::deleteItems(const std::vector<luciole::DirectoryEntry>& targets) {
  if (targets.empty()) {
    return std::nullopt;
  }
  if (m_page.settings().confirmPermanentDeletion
      || std::ranges::any_of(targets, [](const auto& entry) { return entry.location().isAdmin(); })) {
    return openEmptyTrash(targets);
  }
  m_page.cancelDrag();
  const auto job = m_page.jobs().create<luciole::EmptyTrashService>();
  if (!job->service<luciole::EmptyTrashService>().deleteSelection(targets)) {
    m_page.actionError(i18n::tr("app.trash-controller.could-not-start-deleting-selection"));
    return std::nullopt;
  }
  return job->id();
}

std::optional<luciole::JobId>
TrashController::openEmptyTrash(std::optional<std::vector<luciole::DirectoryEntry>> selection) {
  if (m_page.jobs().busy()) {
    m_page.actionError(i18n::tr("app.trash-controller.another-file-operation-still-finishing"));
    return std::nullopt;
  }
  const bool outsideTrash = selection && !selection->empty() && !selection->front().location().isTrash();
  m_page.cancelDrag();
  const float width = m_page.dialogWidth(DialogWidth::Small);
  std::string title = i18n::tr("app.trash-controller.empty-trash-question");
  if (selection) {
    title = selection->size() == 1
        ? i18n::tr("app.trash-controller.delete-name", "name", selection->front().displayName())
        : i18n::trp("app.trash-controller.delete-items", static_cast<long>(selection->size()));
  }
  Label* titleLabel = nullptr;
  Label* message = nullptr;
  Label* size = nullptr;
  Button* confirm = nullptr;
  Flex* buttonRow = nullptr;
  auto buttons = ui::row(
      {.out = &buttonRow, .align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
      ui::button(
          {.text = i18n::tr("common.cancel"),
           .variant = ButtonVariant::Default,
           .onClick = [this] { m_page.dismissPopup(); }}
      ),
      ui::button(
          {.out = &confirm,
           .text = selection ? i18n::tr("app.trash-controller.delete") : i18n::tr("app.trash-controller.empty-trash"),
           .enabled = false,
           .variant = ButtonVariant::Destructive,
           .onClick = [this] { confirmEmptyTrash(); }}
      )
  );
  auto root = ui::column(
      {.align = FlexAlign::Stretch},
      luciole::dialogHeader(
          title, "trash", [this] { m_page.dismissPopup(); }, &titleLabel
      ),
      ui::label(
          {.out = &message,
           .text = outsideTrash ? i18n::tr("app.trash-controller.preparing-deletion")
                                : i18n::tr("app.trash-controller.reading-trash"),
           .maxWidth = width - 24.0F,
           .maxLines = 4,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      ),
      ui::label(
          {.out = &size,
           .text = i18n::tr("app.trash-controller.size-calculating"),
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxWidth = width - 24.0F,
           .maxLines = 2}
      ),
      std::move(buttons)
  );
  if (selection) {
    titleLabel->setMaxLines(2);
    titleLabel->setEllipsize(TextEllipsize::Middle);
  }
  luciole::applyDialogStyle(*root);
  m_page.showDialog(std::move(root), DialogWidth::Small);
  if (m_page.popupSurface() != nullptr) {
    m_emptyTrashButtonRow = buttonRow;
    m_page.activePopup().bind(ActivePopup::Kind::EmptyTrash, [this] {
      if (const auto job = std::exchange(m_emptyTrash, nullptr)) {
        job->cancel();
      }
      m_emptyTrashMessage = nullptr;
      m_emptyTrashSize = nullptr;
      m_emptyTrashConfirm = nullptr;
      m_emptyTrashButtonRow = nullptr;
    });
    m_emptyTrash = m_page.jobs().create<luciole::EmptyTrashService>(JobScope::Page);
    m_emptyTrashMessage = message;
    m_emptyTrashSize = size;
    m_emptyTrashConfirm = confirm;
    auto& emptyTrash = m_emptyTrash->service<luciole::EmptyTrashService>();
    if (!(outsideTrash    ? emptyTrash.prepareDeletion(std::move(*selection))
              : selection ? emptyTrash.prepareSelection(std::move(*selection))
                          : emptyTrash.prepare())) {
      message->setText(i18n::tr("app.trash-controller.another-deletion-still-finishing"));
      return std::nullopt;
    }
    return m_emptyTrash->id();
  }
  return std::nullopt;
}

bool TrashController::key(const KeyboardEvent& event) {
  if (m_page.activePopup().kind() == ActivePopup::Kind::EmptyTrash
      && !m_page.popupDispatcher().focusedArea()
      && event.pressed
      && !event.preedit
      && event.modifiers == 0
      && KeySymbol::isEnter(event.sym)) {
    m_page.dismissPopup();
    return true;
  }
  if (m_page.activePopup().kind() == ActivePopup::Kind::EmptyTrash
      && event.pressed
      && !event.preedit
      && event.modifiers == 0
      && (KeySymbol::isLeft(event.sym) || KeySymbol::isRight(event.sym))) {
    m_page.popupDispatcher().cycleTabFocusInSubtree(m_emptyTrashButtonRow, KeySymbol::isLeft(event.sym));
    return true;
  }
  return false;
}

void TrashController::confirmEmptyTrash() {
  if (!m_emptyTrash || !m_emptyTrash->service<luciole::EmptyTrashService>().empty()) {
    return;
  }
  m_page.jobs().follow(*m_emptyTrash);
  m_emptyTrashConfirm->setEnabled(false);
  m_emptyTrash.reset();
  m_page.dismissPopup();
}

void TrashController::onFrame() {
  if (std::exchange(m_emptyTrashDirty, false)) {
    syncEmptyTrash();
  }
}

void TrashController::emptyTrashChanged(OperationJob& job) {
  if (&job == m_emptyTrash.get()) {
    m_emptyTrashDirty = true;
    return;
  }
  const auto& snapshot = job.service<luciole::EmptyTrashService>().snapshot();
  if (snapshot.status == luciole::EmptyTrashStatus::Finished && job.takeResult()) {
    const auto count = [&](luciole::EmptyTrashOutcome outcome) {
      return std::ranges::count(snapshot.results, outcome, &luciole::EmptyTrashResult::outcome);
    };
    const auto done = count(luciole::EmptyTrashOutcome::Deleted);
    std::string message = i18n::trp("app.trash-controller.items-permanently-deleted", done);
    for (const auto& [outcome, label] :
         {std::pair{luciole::EmptyTrashOutcome::Skipped, "app.trash-controller.count-skipped"},
          std::pair{luciole::EmptyTrashOutcome::Failed, "app.trash-controller.count-failed"},
          std::pair{luciole::EmptyTrashOutcome::Cancelled, "app.trash-controller.count-cancelled"},
          std::pair{luciole::EmptyTrashOutcome::Unconfirmed, "app.trash-controller.count-could-not-be-confirmed"}}) {
      if (const auto amount = count(outcome); amount != 0) {
        message += " · " + i18n::tr(label, "count", amount);
      }
    }
    const auto error = std::ranges::find_if(snapshot.results, [](const auto& item) { return item.error.has_value(); });
    if (error != snapshot.results.end()) {
      message += std::format(" · {}: {}", error->displayName, luciole::fileErrorText(error->error));
    }
    m_page.actionError(std::move(message));
    auto& browser = m_page.browser();
    if (snapshot.outsideTrash) {
      browser.refresh();
    } else if (const auto& location = browser.model().snapshot().location; location && location->isTrash()) {
      browser.open(luciole::Location::trash());
    }
  } else if (snapshot.status == luciole::EmptyTrashStatus::Error && job.takeResult()) {
    const auto error = luciole::fileErrorText(snapshot.error);
    m_page.actionError(
        snapshot.selection ? i18n::tr("app.trash-controller.could-not-delete-selected-items", "error", error)
                           : i18n::tr("app.trash-controller.could-not-empty-trash", "error", error)
    );
  }
}

void TrashController::syncEmptyTrash() {
  if (!m_emptyTrash || m_emptyTrashMessage == nullptr) {
    return;
  }
  const auto& emptyTrash = m_emptyTrash->service<luciole::EmptyTrashService>();
  const auto& snapshot = emptyTrash.snapshot();
  if (snapshot.status == luciole::EmptyTrashStatus::Ready) {
    const auto count = snapshot.results.size();
    if (count == 0) {
      m_emptyTrashMessage->setText(i18n::tr("app.trash-controller.trash-already-empty"));
    } else if (snapshot.selection) {
      m_emptyTrashMessage->setText(
          count == 1 ? i18n::tr("app.trash-controller.this-item-will-be-permanently")
                     : i18n::tr("app.trash-controller.these-items-will-be-permanently")
      );
    } else {
      m_emptyTrashMessage->setText(
          i18n::trp("app.trash-controller.permanently-delete-items-and-their", static_cast<long>(count))
      );
    }
    m_emptyTrashConfirm->setEnabled(emptyTrash.canEmpty());
  } else if (snapshot.status == luciole::EmptyTrashStatus::Error) {
    const auto error = luciole::fileErrorText(snapshot.error);
    m_emptyTrashMessage->setText(
        snapshot.outsideTrash ? i18n::tr("app.trash-controller.could-not-prepare-deletion", "error", error)
                              : i18n::tr("app.trash-controller.could-not-read-trash", "error", error)
    );
    m_emptyTrashConfirm->setEnabled(false);
  }
  std::string sizeText = i18n::tr("app.trash-controller.size-calculating");
  if (snapshot.size) {
    const luciole::GString value(g_format_size_full(*snapshot.size, G_FORMAT_SIZE_IEC_UNITS));
    sizeText = snapshot.sizeIncomplete ? i18n::tr("app.trash-controller.size-at-least", "size", value.get())
                                       : i18n::tr("app.trash-controller.size-value", "size", value.get());
  } else if (!emptyTrash.busy()) {
    sizeText = i18n::tr("app.trash-controller.size-unavailable");
  }
  m_emptyTrashSize->setText(sizeText);
  m_page.popupSurface()->requestLayout();
}

void TrashController::trashChanged(OperationJob& job) {
  const auto& trash = job.service<luciole::TrashService>();
  const auto& snapshot = trash.snapshot();
  // OperationHub::update() starts a prepared move.
  if (trash.busy() || trash.canTrash() || !job.takeResult()) {
    return;
  }
  const bool undo = job.historyReplay() == HistoryReplay::Undo;
  if (snapshot.status == luciole::TrashStatus::Error) {
    const auto error = luciole::fileErrorText(snapshot.error);
    m_page.actionError(
        undo ? i18n::tr("app.trash-controller.could-not-undo-move-to-trash", "error", error)
             : i18n::tr("app.trash-controller.could-not-move-to-trash", "error", error)
    );
  } else if (snapshot.status == luciole::TrashStatus::Cancelled) {
    m_page.actionError(
        undo ? i18n::tr("app.trash-controller.undo-move-to-trash-cancelled")
             : i18n::tr("app.trash-controller.move-to-trash-cancelled")
    );
  } else if (snapshot.status == luciole::TrashStatus::Finished) {
    const auto done = std::ranges::count(
        snapshot.results, undo ? luciole::TrashOutcome::Restored : luciole::TrashOutcome::Trashed,
        &luciole::TrashResult::outcome
    );
    const auto failed =
        std::ranges::count(snapshot.results, luciole::TrashOutcome::Failed, &luciole::TrashResult::outcome);
    const auto cancelled =
        std::ranges::count(snapshot.results, luciole::TrashOutcome::Cancelled, &luciole::TrashResult::outcome);
    std::string message = undo ? i18n::trp("app.trash-controller.items-restored", done)
                               : i18n::trp("app.trash-controller.items-moved-to-trash", done);
    if (failed != 0) {
      message += " · " + i18n::tr("app.trash-controller.count-failed", "count", failed);
    }
    if (cancelled != 0) {
      message += " · " + i18n::tr("app.trash-controller.count-cancelled", "count", cancelled);
    }
    const auto error =
        std::ranges::find_if(snapshot.results, [](const auto& result) { return result.error.has_value(); });
    if (error != snapshot.results.end()) {
      message += std::format(
          " · {}: {}", error->source.displayName().value_or(i18n::tr("app.trash-controller.item")),
          luciole::fileErrorText(*error->error)
      );
    }
    m_page.actionError(std::move(message));
    m_page.browser().refresh();
  }
}
