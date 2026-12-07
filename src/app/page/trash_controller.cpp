#include "app/page/trash_controller.h"

#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "config/settings.h"
#include "core/input/key_symbols.h"
#include "core/ui_phase.h"
#include "fs/entry_access.h"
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
    m_page.actionError(i18n::tr("trash.error.not-trashable"));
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
    m_page.actionError(i18n::tr("trash.error.not-trashable"));
    return std::nullopt;
  }
  m_page.cancelDrag();
  const auto job = m_page.jobs().create<luciole::TrashService>();
  if (!job->service<luciole::TrashService>().prepare(std::move(sources))) {
    m_page.actionError(i18n::tr("trash.busy.trash"));
    return std::nullopt;
  }
  m_trashOrigins.emplace(job->id(), m_page.browser().model().snapshot().location);
  return job->id();
}

void TrashController::restore(const std::vector<luciole::DirectoryEntry>& targets) {
  m_page.cancelDrag();
  m_page.setActionMessage({});
  if (!m_page.jobs().create<luciole::RestoreService>()->service<luciole::RestoreService>().start(targets)) {
    m_page.actionError(i18n::tr("trash.error.restore-start-failed"));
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
    std::string message =
        restore.moving() ? i18n::trp("trash.toast.moved-out", restored) : i18n::trp("trash.toast.restored", restored);
    for (const auto& [outcome, label] :
         {std::pair{luciole::RestoreOutcome::Skipped, "trash.count.skipped"},
          std::pair{luciole::RestoreOutcome::Failed, "trash.count.failed"},
          std::pair{luciole::RestoreOutcome::Cancelled, "trash.count.cancelled"},
          std::pair{luciole::RestoreOutcome::Unconfirmed, "trash.count.unconfirmed"}}) {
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
  const bool trashUnavailable = std::ranges::any_of(targets, [](const auto& entry) {
    return !entry.location().isTrash() && !luciole::trashAvailable(entry);
  });
  if (m_page.settings().confirmPermanentDeletion || trashUnavailable) {
    return openEmptyTrash(targets, trashUnavailable);
  }
  m_page.cancelDrag();
  const auto job = m_page.jobs().create<luciole::EmptyTrashService>();
  if (!job->service<luciole::EmptyTrashService>().deleteSelection(targets)) {
    m_page.actionError(i18n::tr("trash.error.delete-start-failed"));
    return std::nullopt;
  }
  return job->id();
}

std::optional<luciole::JobId>
TrashController::openEmptyTrash(std::optional<std::vector<luciole::DirectoryEntry>> selection, bool trashUnavailable) {
  if (m_page.jobs().busy()) {
    m_page.actionError(i18n::tr("trash.busy.operation"));
    return std::nullopt;
  }
  const bool outsideTrash = selection && !selection->empty() && !selection->front().location().isTrash();
  m_page.cancelDrag();
  const float width = m_page.dialogWidth(DialogWidth::Small);
  std::string title = i18n::tr("trash.empty.title");
  if (selection) {
    title = selection->size() == 1 ? i18n::tr("trash.confirm.title-named", "name", selection->front().displayName())
                                   : i18n::trp("trash.confirm.title-items", static_cast<long>(selection->size()));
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
           .text = selection ? i18n::tr("trash.confirm.delete") : i18n::tr("trash.empty.confirm"),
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
           .text = outsideTrash ? i18n::tr("trash.status.preparing-deletion") : i18n::tr("trash.status.reading"),
           .maxWidth = width - 24.0F,
           .maxLines = 4,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      ),
      ui::label(
          {.out = &size,
           .text = i18n::tr("trash.size.calculating"),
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
    m_trashUnavailable = trashUnavailable;
    m_emptyTrashButtonRow = buttonRow;
    m_page.activePopup().bind(ActivePopup::Kind::EmptyTrash, [this] {
      if (const auto job = std::exchange(m_emptyTrash, nullptr)) {
        job->cancel();
      }
      m_emptyTrashMessage = nullptr;
      m_emptyTrashSize = nullptr;
      m_emptyTrashConfirm = nullptr;
      m_emptyTrashButtonRow = nullptr;
      m_trashUnavailable = false;
    });
    m_emptyTrash = m_page.jobs().create<luciole::EmptyTrashService>(JobScope::Page);
    m_emptyTrashMessage = message;
    m_emptyTrashSize = size;
    m_emptyTrashConfirm = confirm;
    auto& emptyTrash = m_emptyTrash->service<luciole::EmptyTrashService>();
    if (!(outsideTrash    ? emptyTrash.prepareDeletion(std::move(*selection))
              : selection ? emptyTrash.prepareSelection(std::move(*selection))
                          : emptyTrash.prepare())) {
      message->setText(i18n::tr("trash.busy.deletion"));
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
  if (!m_unsupportedTargets.empty()) {
    if (!m_page.jobs().attached() || m_page.browser().model().snapshot().location != m_unsupportedOrigin) {
      m_unsupportedTargets.clear();
    } else if (
        m_page.active()
        && m_page.visible()
        && !m_page.overlay()
        && !m_page.popupSurface()
        && m_page.popupAvailable()
        && !m_page.jobs().busy()
    ) {
      (void)openEmptyTrash(std::exchange(m_unsupportedTargets, {}), true);
    }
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
    std::string message = i18n::trp("trash.toast.deleted", done);
    for (const auto& [outcome, label] :
         {std::pair{luciole::EmptyTrashOutcome::Skipped, "trash.count.skipped"},
          std::pair{luciole::EmptyTrashOutcome::Failed, "trash.count.failed"},
          std::pair{luciole::EmptyTrashOutcome::Cancelled, "trash.count.cancelled"},
          std::pair{luciole::EmptyTrashOutcome::Unconfirmed, "trash.count.unconfirmed"}}) {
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
        snapshot.selection ? i18n::tr("trash.error.delete-failed", "error", error)
                           : i18n::tr("trash.error.empty-failed", "error", error)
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
      m_emptyTrashMessage->setText(i18n::tr("trash.empty.already-empty"));
    } else if (snapshot.selection) {
      m_emptyTrashMessage->setText(
          m_trashUnavailable
              ? (count == 1 ? i18n::tr("trash.confirm.unavailable-one") : i18n::tr("trash.confirm.unavailable-many"))
              : (count == 1 ? i18n::tr("trash.confirm.message-one") : i18n::tr("trash.confirm.message-many"))
      );
    } else {
      m_emptyTrashMessage->setText(i18n::trp("trash.empty.message", static_cast<long>(count)));
    }
    m_emptyTrashConfirm->setEnabled(emptyTrash.canEmpty());
  } else if (snapshot.status == luciole::EmptyTrashStatus::Error) {
    const auto error = luciole::fileErrorText(snapshot.error);
    m_emptyTrashMessage->setText(
        snapshot.outsideTrash ? i18n::tr("trash.error.prepare-failed", "error", error)
                              : i18n::tr("trash.error.read-failed", "error", error)
    );
    m_emptyTrashConfirm->setEnabled(false);
  }
  std::string sizeText = i18n::tr("trash.size.calculating");
  if (snapshot.size) {
    const luciole::GString value(g_format_size_full(*snapshot.size, G_FORMAT_SIZE_IEC_UNITS));
    sizeText = snapshot.sizeIncomplete ? i18n::tr("trash.size.at-least", "size", value.get())
                                       : i18n::tr("trash.size.value", "size", value.get());
  } else if (!emptyTrash.busy()) {
    sizeText = i18n::tr("trash.size.unavailable");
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
  const auto origin = m_trashOrigins.extract(job.id());
  const bool undo = job.historyReplay() == HistoryReplay::Undo;
  if (snapshot.status == luciole::TrashStatus::Error) {
    const auto error = luciole::fileErrorText(snapshot.error);
    m_page.actionError(
        undo ? i18n::tr("trash.error.restore-failed", "error", error)
             : i18n::tr("trash.error.move-failed", "error", error)
    );
  } else if (snapshot.status == luciole::TrashStatus::Cancelled) {
    m_page.actionError(undo ? i18n::tr("trash.toast.restore-cancelled") : i18n::tr("trash.toast.move-cancelled"));
  } else if (snapshot.status == luciole::TrashStatus::Finished) {
    const auto done = std::ranges::count(
        snapshot.results, undo ? luciole::TrashOutcome::Restored : luciole::TrashOutcome::Trashed,
        &luciole::TrashResult::outcome
    );
    const auto failed =
        std::ranges::count(snapshot.results, luciole::TrashOutcome::Failed, &luciole::TrashResult::outcome);
    const auto cancelled =
        std::ranges::count(snapshot.results, luciole::TrashOutcome::Cancelled, &luciole::TrashResult::outcome);
    if (!origin.empty()
        && job.historyReplay() == HistoryReplay::None
        && cancelled == 0
        && origin.mapped() == m_page.browser().model().snapshot().location
        && m_unsupportedTargets.empty()) {
      for (const auto& result : snapshot.results) {
        if (result.outcome == luciole::TrashOutcome::Failed
            && result.error
            && result.error->kind == luciole::FileErrorKind::Unsupported
            && result.deletionCandidate) {
          m_unsupportedTargets.push_back(*result.deletionCandidate);
        }
      }
      m_unsupportedOrigin = origin.mapped();
    }
    std::string message = undo ? i18n::trp("trash.toast.restored", done) : i18n::trp("trash.toast.trashed", done);
    if (failed != 0) {
      message += " · " + i18n::tr("trash.count.failed", "count", failed);
    }
    if (cancelled != 0) {
      message += " · " + i18n::tr("trash.count.cancelled", "count", cancelled);
    }
    const auto error =
        std::ranges::find_if(snapshot.results, [](const auto& result) { return result.error.has_value(); });
    if (error != snapshot.results.end()) {
      message += std::format(
          " · {}: {}", error->source.displayName().value_or(i18n::tr("trash.receipt.item")),
          luciole::fileErrorText(*error->error)
      );
    }
    m_page.actionError(std::move(message));
    m_page.browser().refresh();
  }
}
