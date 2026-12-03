#include "app/page/operations_controller.h"

#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "clipboard/text_clipboard.h"
#include "i18n/i18n.h"
#include "platform/desktop_integration.h"
#include "render/scene/input_dispatcher.h"
#include "ui/builders.h"
#include "ui/controls/operations_view.h"
#include "ui/controls/scroll_view.h"
#include "ui/dialogs/dialog_chrome.h"
#include "wayland/popup_surface.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

OperationsController::OperationsController(
    PageContext& page, OperationHub& hub, std::function<void(std::uint64_t, bool)> route
)
    : m_page(page), m_hub(hub), m_route(std::move(route)), m_tooltip(i18n::tr("jobs.panel.title")) {}

std::unique_ptr<Button> OperationsController::buildButton() {
  auto button = ui::button(
      {.out = &m_button,
       .glyph = "progress",
       .glyphSize = Style::baseGlyphSize,
       .variant = ButtonVariant::Ghost,
       // A file picker starts no file jobs; progress of browsing windows does not belong in it.
       .visible = !m_page.choosing(),
       .onClick = [this] {
         if (m_page.activePopup().kind() == ActivePopup::Kind::Operations) {
           m_page.dismissPopup();
         } else {
           open();
         }
       }}
  );
  // A refreshing provider updates the shown tooltip in place; a static text that changes with every progress tick
  // would restart the show delay and hide it again.
  m_button->inputArea()->setTooltipProvider(
      [this] -> TooltipContent { return m_tooltip; }, std::chrono::milliseconds(500)
  );
  return button;
}

void OperationsController::setButtonMode(luciole::OperationsButton mode) {
  if (std::exchange(m_buttonMode, mode) != mode) {
    markDirty();
  }
}

LayoutRect OperationsController::popupAnchor() const {
  return m_button->visible() ? sceneRect(*m_button) : m_page.menuAnchor();
}

void OperationsController::markDirty() {
  m_dirty = true;
  m_page.surface().requestUpdate();
}

float OperationsController::popupHeight(std::size_t count) const {
  const float limit = std::min(520.0F, static_cast<float>(m_page.surface().height()) - 96.0F);
  // Once laid out, the popover keeps its header and footer and fits the rows; the estimate only sizes the first frame.
  if (m_view && m_view->height() > 0.0F && m_page.popupSurface()) {
    const float chrome = static_cast<float>(m_page.popupSurface()->height()) - m_view->height();
    return std::min(limit, std::ceil(chrome + m_view->contentHeight()));
  }
  return std::min(limit, 160.0F + 116.0F * static_cast<float>(std::min(count, std::size_t{3})));
}

// A thin bar along the button's bottom edge, placed outside the button's layout.
void OperationsController::showButtonProgress(std::optional<float> progress) {
  if (!m_buttonProgress) {
    m_buttonProgress = static_cast<ProgressBar*>(m_button->addChild(
        ui::progressBar({.styleRadius = Style::radiusSm, .visible = false, .participatesInLayout = false})
    ));
    m_buttonProgress->setHitTestVisible(false);
  }
  m_buttonProgress->setVisible(progress.has_value());
  if (!progress) {
    return;
  }
  // A button that just appeared has no size until the next layout; place the bar on the frame after it.
  if (m_button->width() <= 0.0F) {
    markDirty();
    return;
  }
  constexpr float kHeight = 3.0F;
  const float inset = Style::spaceXs;
  m_buttonProgress->setSize(std::max(0.0F, m_button->width() - 2 * inset), kHeight);
  m_buttonProgress->setPosition(inset, std::max(0.0F, m_button->height() - kHeight - inset));
  m_buttonProgress->setProgress(*progress);
}

// Running work spins in place of the glyph, outside the button's layout, in the glyph's own color.
void OperationsController::showButtonSpinner(bool spinning) {
  if (!m_buttonSpinner) {
    m_buttonSpinner = static_cast<Spinner*>(m_button->addChild(
        ui::spinner(
            {.color = Button::defaultPalette(ButtonVariant::Ghost).normal.label, .spinnerSize = Style::baseGlyphSize}
        )
    ));
    m_buttonSpinner->setParticipatesInLayout(false);
    // The pointer reaches the button's input area, and its tooltip, through the spinner.
    m_buttonSpinner->setHitTestVisible(false);
    m_buttonSpinner->setVisible(false);
  }
  auto* glyph = m_button->glyph();
  // A button that just appeared has no size until the next layout; place the spinner on the frame after it.
  if (spinning && glyph->width() <= 0.0F) {
    markDirty();
    spinning = false;
  }
  glyph->setVisible(!spinning);
  m_buttonSpinner->setVisible(spinning);
  if (!spinning) {
    m_buttonSpinner->stop();
    return;
  }
  m_buttonSpinner->setSize(Style::baseGlyphSize, Style::baseGlyphSize);
  m_buttonSpinner->setPosition(
      glyph->x() + (glyph->width() - Style::baseGlyphSize) * 0.5F,
      glyph->y() + (glyph->height() - Style::baseGlyphSize) * 0.5F
  );
  if (!m_buttonSpinner->spinning()) {
    m_buttonSpinner->start();
  }
}

void OperationsController::onFrame() {
  if (!m_button || !std::exchange(m_dirty, false)) {
    return;
  }
  if (std::exchange(m_reopen, false)) {
    open();
  }
  if (const auto pending = std::exchange(m_pendingDetails, {})) {
    details(*pending);
  }
  auto activities = m_hub.activities();
  const auto active = std::ranges::count_if(activities, [](const auto& item) { return !item.finished; });
  const bool progressing = std::ranges::any_of(activities, [](const auto& item) {
    return !item.finished
        && (item.state == luciole::ActivityState::Preparing || item.state == luciole::ActivityState::Working);
  });
  const bool failed = std::ranges::any_of(activities, [](const auto& item) { return item.failed(); });
  m_button->setGlyph(active ? "progress" : failed ? "alert-circle" : "progress-check");
  showButtonSpinner(progressing);
  const auto running = std::ranges::find_if(activities, [](const auto& item) { return !item.finished; });
  m_tooltip = active == 1 ? std::format("{} · {}", running->title, running->summary)
      : active            ? i18n::tr("jobs.panel.title-active", "count", active)
                          : i18n::tr("jobs.panel.title");
  // A file picker never shows the button.
  if (!m_page.choosing()) {
    const bool shown = m_buttonMode == luciole::OperationsButton::Always
        || (m_buttonMode == luciole::OperationsButton::Busy && luciole::activitiesNeedAttention(activities));
    m_button->setVisible(shown);
    m_button->setParticipatesInLayout(shown);
  }
  showButtonProgress(m_button->visible() ? luciole::runningProgress(activities) : std::nullopt);
  if (m_view) {
    m_count = activities.size();
    m_clear->setEnabled(std::ranges::any_of(activities, [](const auto& item) { return item.finished; }));
    if (m_view->sync(std::move(activities))) {
      m_page.popupDispatcher().cancelPointerCapture();
    }
    m_page.popupSurface()->requestLayout();
  }
  // Progress is only drawn by the popover and the toolbar button's bar.
  const bool polling = progressing && (m_view || m_button->visible());
  if (polling && !m_progress.active()) {
    m_progress.startRepeating(std::chrono::milliseconds(200), [this] { markDirty(); });
  } else if (!polling) {
    m_progress.stop();
  }
}

void OperationsController::open() {
  if (!m_page.popupAvailable()) {
    return;
  }
  const auto activities = m_hub.activities();
  m_count = activities.size();
  auto view = std::make_unique<OperationsView>([this](std::uint64_t id, ActivityAction action) { act(id, action); });
  auto* shown = view.get();
  view->setFocusCallbacks(
      [this] { return m_view ? m_page.popupDispatcher().focusedArea() : nullptr; },
      [this](InputArea* replacement) {
        if (!m_view) {
          return;
        }
        if (replacement != nullptr) {
          m_page.popupDispatcher().setFocus(replacement);
        } else if (m_clear && m_clear->enabled()) {
          m_page.popupDispatcher().setFocus(m_clear->inputArea());
        } else {
          luciole::focusFirstDialogControl(m_page.popupDispatcher());
        }
      }
  );
  (void)view->sync(activities);
  Button* clear = nullptr;
  // Clear acts now, on the jobs already finished, so it sits with the header controls rather than in a footer.
  auto clearButton = ui::button(
      {.out = &clear,
       .text = i18n::tr("jobs.panel.clear"),
       .glyph = "clear-all",
       .glyphSize = Style::baseGlyphSize,
       .controlHeight = 24.0F,
       .variant = ButtonVariant::Ghost,
       .tooltip = i18n::tr("jobs.panel.clear-tooltip"),
       .padding = Style::spaceXs,
       .onClick = [this] { m_hub.clearFinishedActivities(); }}
  );
  auto root = ui::column(
      {.align = FlexAlign::Stretch},
      luciole::dialogHeader(
          i18n::tr("jobs.panel.window-title"), "progress", [this] { m_page.dismissPopup(); }, nullptr,
          std::move(clearButton)
      ),
      std::move(view)
  );
  luciole::applyDialogStyle(*root);
  m_page.showPopup(
      std::move(root), nullptr, popupAnchor(), std::min(484.0F, static_cast<float>(m_page.surface().width()) - 32.0F),
      popupHeight(activities.size()), true
  );
  if (!m_page.popupSurface()) {
    return;
  }
  m_parentSize = {m_page.surface().width(), m_page.surface().height()};
  m_view = shown;
  m_clear = clear;
  m_page.activePopup().bind(ActivePopup::Kind::Operations, [this] { closed(); });
  m_page.popupDispatcher().setFocusChangeCallback([this](InputArea*, InputArea* focus) {
    revealFocus(focus);
    if (m_page.popupSurface()) {
      m_page.popupSurface()->requestLayout();
    }
  });
  luciole::focusFirstDialogControl(m_page.popupDispatcher());
  // Opening starts on the rows, not on Clear, which would drop results on a stray Enter.
  if (m_clear && m_page.popupDispatcher().focusedArea() == m_clear->inputArea()) {
    (void)m_page.popupDispatcher().cycleTabFocus(false);
    if (m_page.popupDispatcher().focusedArea() == m_clear->inputArea()
        || luciole::isDialogClose(m_page.popupDispatcher().focusedArea())) {
      m_page.popupDispatcher().setFocus(nullptr);
    }
  }
  markDirty();
}

void OperationsController::closed() {
  m_pendingDetails.reset();
  m_reopen = false;
  m_anchor.reset();
  m_view = nullptr;
  m_clear = nullptr;
  m_detailsScroll = nullptr;
  m_reportLabel = nullptr;
  m_infoLabel = nullptr;
}

void OperationsController::act(std::uint64_t id, ActivityAction action) {
  if (action == ActivityAction::Cancel) {
    (void)m_hub.cancelActivity(id);
    markDirty();
  } else if (action == ActivityAction::Pause) {
    (void)m_hub.pauseActivity(id);
    markDirty();
  } else if (action == ActivityAction::Resume) {
    (void)m_hub.resumeActivity(id);
    markDirty();
  } else if (action == ActivityAction::Details) {
    m_pendingDetails = id;
    markDirty();
  } else {
    m_page.dismissPopup();
    m_route(id, action == ActivityAction::Retry);
  }
}

namespace {
  // The hub's snapshot for one job: live, or the captured one once it finished.
  const luciole::JobActivity* findActivity(const std::vector<luciole::JobActivity>& activities, std::uint64_t id) {
    const auto found = std::ranges::find(activities, id, &luciole::JobActivity::id);
    return found == activities.end() ? nullptr : &*found;
  }
} // namespace

void OperationsController::details(std::uint64_t id) {
  const auto report = m_hub.activityReport(id);
  if (!report && !findActivity(m_hub.activities(), id)) {
    return;
  }
  ScrollView* scroll = nullptr;
  Label* info = nullptr;
  Label* label = nullptr;
  // Details belong to finished jobs, so the dialog shows one fixed snapshot rather than following the job.
  const auto activities = m_hub.activities();
  const auto* shown = findActivity(activities, id);
  const std::string infoText = shown ? (shown->info.empty() ? shown->summary : shown->info) : std::string();
  const std::string reportText = report ? *report : std::string();
  auto body = ui::scrollView(
      {.out = &scroll, .viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .fillWidth = true, .flexGrow = 1.0F}
  );
  body->content()->setAlign(FlexAlign::Stretch);
  body->content()->setGap(Style::spaceSm);
  // The meters column is monospace so its labels line up, as the report below it reads line by line.
  body->content()->addChild(
      ui::label(
          {.out = &info,
           .text = infoText,
           .fontFamily = "monospace",
           .maxWidth = 500.0F,
           .maxLines = 8192,
           .visible = !infoText.empty(),
           .participatesInLayout = !infoText.empty(),
           .configure = [](Label& text) { text.setUseMarkup(false); }}
      )
  );
  body->content()->addChild(
      ui::label(
          {.out = &label,
           .text = reportText,
           .maxWidth = 500.0F,
           .maxLines = 8192,
           .visible = !reportText.empty(),
           .participatesInLayout = !reportText.empty(),
           .configure = [](Label& text) { text.setUseMarkup(false); }}
      )
  );
  auto root = ui::column(
      {.align = FlexAlign::Stretch},
      luciole::dialogHeader(i18n::tr("jobs.details.title"), "info-circle", [this] { m_page.dismissPopup(); }),
      std::move(body), ui::separator({}),
      ui::row(
          {.justify = FlexJustify::End, .gap = Style::spaceSm},
          ui::button(
              {.text = i18n::tr("common.back"),
               .controlHeight = Style::controlHeightSm,
               .variant = ButtonVariant::Default,
               .onClick =
                   [this] {
                     m_reopen = true;
                     markDirty();
                   }}
          ),
          ui::button(
              {.text = i18n::tr("common.copy-report"),
               .controlHeight = Style::controlHeightSm,
               .enabled = m_page.clipboard().available() && report != nullptr,
               .variant = ButtonVariant::Default,
               .onClick = [this, report] { m_page.clipboard().setClipboardText(*report); }}
          )
      )
  );
  luciole::applyDialogStyle(*root);
  m_page.showDialog(std::move(root), DialogWidth::Medium);
  if (m_page.popupSurface()) {
    m_detailsScroll = scroll;
    m_infoLabel = info;
    m_reportLabel = label;
    m_page.activePopup().bind(ActivePopup::Kind::OperationDetails, [this] { closed(); });
  }
}

void OperationsController::layoutDialog() {
  if (m_view) {
    const auto width =
        static_cast<std::uint32_t>(std::min(484.0F, static_cast<float>(m_page.surface().width()) - 32.0F));
    const auto height = static_cast<std::uint32_t>(popupHeight(m_count));
    auto* popup = m_page.popupSurface();
    const bool resized = popup->width() != width || popup->height() != height;
    if (resized) {
      (void)popup->resize(width, height, false);
    }
    const auto rect = popupAnchor();
    const std::array anchor{
        static_cast<int>(rect.x), static_cast<int>(rect.y), std::max(1, static_cast<int>(rect.width)),
        std::max(1, static_cast<int>(rect.height))
    };
    if (m_anchor != anchor) {
      m_anchor = anchor;
      (void)popup->repositionAnchor(
          {.anchorX = anchor[0],
           .anchorY = anchor[1],
           .anchorWidth = anchor[2],
           .anchorHeight = anchor[3],
           .anchor = XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
           .gravity = XDG_POSITIONER_GRAVITY_BOTTOM_LEFT,
           .constraintAdjustment =
               XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y},
          false
      );
    }
  }
  if (m_reportLabel || m_infoLabel) {
    // The dialog's own width; the popup surface also holds its shadow.
    const float width = std::max(1.0F, m_page.activePopup().root()->width() - 48.0F);
    if (m_reportLabel) {
      m_reportLabel->setMaxWidth(width);
    }
    if (m_infoLabel) {
      m_infoLabel->setMaxWidth(width);
    }
  }
}

void OperationsController::parentConfigured() {
  if (m_view && m_parentSize != std::pair(m_page.surface().width(), m_page.surface().height())) {
    // A toolbar popover closes on window resize; accepted jobs remain independent of its presentation.
    m_page.dismissPopup();
  }
}

void OperationsController::revealFocus(InputArea* focus) {
  if (m_view) {
    m_view->revealFocus(focus);
  }
  if (m_detailsScroll) {
    m_detailsScroll->requestScrollIntoView(focus);
  }
}
