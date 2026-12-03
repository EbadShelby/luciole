#include "ui/controls/operations_view.h"

#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/controls/scroll_view.h"

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace {
  void setShown(Node& node, bool shown) {
    node.setVisible(shown);
    node.setParticipatesInLayout(shown);
  }
  bool effectivelyVisible(const Node* node, const Node* stop) {
    for (const Node* current = node; current != nullptr; current = current->parent()) {
      if (!current->visible()) {
        return false;
      }
      if (current == stop) {
        break;
      }
    }
    return node != nullptr;
  }
} // namespace

class OperationsView::Row final : public Flex {
public:
  Row(std::uint64_t id, const Action& action) : m_id(id) {
    setDirection(FlexDirection::Vertical);
    setAlign(FlexAlign::Stretch);
    setPadding(Style::spaceXs, Style::spaceSm);
    setGap(Style::spaceXs + 2.0F);
    const auto literal = [](Label& label) { label.setUseMarkup(false); };
    // Calls to action (Review, Retry Failed) keep their words.
    const auto button = [&](Button** out, const std::string& text, ActivityAction choice) {
      return ui::button(
          {.out = out,
           .text = text,
           .controlHeight = Style::controlHeightSm,
           .variant = ButtonVariant::Default,
           .onClick = [action, id, choice] { action(id, choice); }}
      );
    };
    // Routine actions are small Ghost icons named by their tooltips, so the row keeps its width for the item name.
    const auto iconButton = [&](Button** out, const char* glyph, const std::string& tooltip, ActivityAction choice) {
      return ui::button(
          {.out = out,
           .glyph = glyph,
           .glyphSize = Style::baseGlyphSize,
           .controlHeight = Style::controlHeightSm,
           .variant = ButtonVariant::Ghost,
           .tooltip = tooltip,
           .width = Style::controlHeightSm,
           // One button carries both directions; it sends Resume while the job is parked.
           .onClick =
               [action, id, choice, paused = m_paused] {
                 action(id, choice == ActivityAction::Pause && *paused ? ActivityAction::Resume : choice);
               },
           // Cancel stops work, so its glyph stands apart from the row's other actions.
           .configure =
               [choice](Button& button) {
                 if (choice == ActivityAction::Cancel) {
                   auto palette = Button::defaultPalette(ButtonVariant::Ghost);
                   palette.normal.label = colorSpecFromRole(ColorRole::Error);
                   button.setCustomPalette(palette);
                 }
               }}
      );
    };

    // Header row: status glyph + title (+ compact finished status or right-aligned speed/phase / finished actions).
    addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm},
            ui::glyph({.out = &m_glyph, .glyph = "progress", .glyphSize = 16.0F}),
            ui::label(
                {.out = &m_title,
                 .fontWeight = FontWeight::SemiBold,
                 .maxLines = 1,
                 .ellipsize = TextEllipsize::End,
                 .flexGrow = 1.0F,
                 .configure = literal}
            ),
            ui::label(
                {.out = &m_finishedSummary,
                 .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxLines = 1,
                 .ellipsize = TextEllipsize::End,
                 .flexGrow = 1.0F,
                 .visible = false,
                 .participatesInLayout = false,
                 .configure = literal}
            ),
            ui::label(
                {.out = &m_statusRight,
                 .fontSize = Style::fontSizeCaption,
                 .fontFeatures = "tnum=1",
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxLines = 1,
                 .visible = false,
                 .participatesInLayout = false,
                 .configure = literal}
            ),
            button(&m_retry, i18n::tr("jobs.panel.retry-failed"), ActivityAction::Retry),
            iconButton(&m_details, "info-circle", i18n::tr("common.details"), ActivityAction::Details)
        )
    );

    // Option B progress row: full-width 6px bar with tabular percentage anchored to its right end.
    addChild(
        ui::row(
            {.out = &m_progressRow,
             .align = FlexAlign::Center,
             .gap = Style::spaceSm + 2.0F,
             .visible = false,
             .participatesInLayout = false},
            ui::progressBar(
                {.out = &m_progress,
                 .fill = colorSpecFromRole(ColorRole::Primary),
                 .track = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
                 .height = 6.0F,
                 .flexGrow = 1.0F}
            ),
            ui::label(
                {.out = &m_percent,
                 .fontSize = Style::fontSizeCaption,
                 .fontWeight = FontWeight::SemiBold,
                 .fontFeatures = "tnum=1",
                 .color = colorSpecFromRole(ColorRole::OnSurface),
                 .minWidth = 36.0F,
                 .maxLines = 1,
                 .textAlign = TextAlign::End,
                 .configure = literal}
            )
        )
    );

    // Split telemetry row: bytes + file count on the left, remaining time flush-right below %.
    addChild(
        ui::row(
            {.out = &m_detailRow,
             .align = FlexAlign::Center,
             .gap = Style::spaceSm,
             .visible = false,
             .participatesInLayout = false},
            ui::label(
                {.out = &m_detailLeft,
                 .fontSize = Style::fontSizeCaption,
                 .fontFeatures = "tnum=1",
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxLines = 1,
                 .ellipsize = TextEllipsize::End,
                 .flexGrow = 1.0F,
                 .configure = literal}
            ),
            ui::label(
                {.out = &m_detailRight,
                 .fontSize = Style::fontSizeCaption,
                 .fontWeight = FontWeight::Medium,
                 .fontFeatures = "tnum=1",
                 .color = colorSpecFromRole(ColorRole::OnSurface),
                 .maxLines = 1,
                 .visible = false,
                 .participatesInLayout = false,
                 .configure = literal}
            )
        )
    );

    // Multi-line fallback summary for non-transfer active jobs, conflict prompts and failed reports.
    addChild(
        ui::label(
            {.out = &m_summary,
             .fontSize = Style::fontSizeCaption,
             .maxLines = 2,
             .visible = false,
             .participatesInLayout = false,
             .configure = literal}
        )
    );

    // Inline active footer: current item name on the left, Review / Pause / Cancel on the right.
    addChild(
        ui::row(
            {.out = &m_footerRow,
             .align = FlexAlign::Center,
             .gap = Style::spaceXs,
             .visible = false,
             .participatesInLayout = false},
            ui::label(
                {.out = &m_current,
                 .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxLines = 1,
                 .ellipsize = TextEllipsize::Middle,
                 .flexGrow = 1.0F,
                 .configure = literal}
            ),
            button(&m_review, i18n::tr("jobs.panel.review"), ActivityAction::Review),
            iconButton(&m_pause, "player-pause", i18n::tr("jobs.panel.pause"), ActivityAction::Pause),
            iconButton(&m_cancel, "player-stop", i18n::tr("common.cancel"), ActivityAction::Cancel)
        )
    );
  }

  void bind(const luciole::JobActivity& activity) {
    const bool flushing = !activity.finished && activity.writingToDevice;
    *m_paused = activity.paused;
    m_title->setText(activity.title);

    m_glyph->setGlyph(
        activity.failed()                                         ? "alert-circle"
            : activity.state == luciole::ActivityState::Cancelled ? "x"
            : activity.finished                                   ? "check"
            : activity.state == luciole::ActivityState::Waiting   ? "clock"
            : activity.state == luciole::ActivityState::Paused    ? "media-pause"
                                                                  : "progress"
    );
    m_glyph->setColor(colorSpecFromRole(
        activity.failed() ? ColorRole::Error
            : flushing    ? ColorRole::Tertiary
                          : ColorRole::Primary
    ));

    // Finished non-failed rows keep a compact single line ("Create folder · Completed   Details").
    const bool inlineFinished = activity.finished && !activity.failed() && !activity.summary.empty();
    m_title->setFlexGrow(inlineFinished ? 0.0F : 1.0F);
    setShown(*m_finishedSummary, inlineFinished);
    if (inlineFinished) {
      m_finishedSummary->setText("· " + activity.summary);
    }

    const bool hasStatusRight = !activity.finished && !activity.statusRight.empty();
    setShown(*m_statusRight, hasStatusRight);
    if (hasStatusRight) {
      m_statusRight->setText(activity.statusRight);
      m_statusRight->setColor(colorSpecFromRole(flushing ? ColorRole::Tertiary : ColorRole::OnSurfaceVariant));
    }

    // Only a finished job with something to report offers Details; a running row and a clean success show it all.
    setShown(*m_details, activity.finished && activity.state != luciole::ActivityState::Succeeded);
    setShown(*m_retry, activity.canRetry);

    const bool hasBar = !activity.finished && (activity.progress.has_value() || activity.progressPending);
    setShown(*m_progressRow, hasBar);
    if (hasBar) {
      m_progress->setProgress(activity.progress ? std::clamp(*activity.progress, 0.0F, 1.0F) : 0.0F);
      m_percent->setText(activity.progressText.empty() ? "…" : activity.progressText);
      m_percent->setColor(colorSpecFromRole(activity.progress ? ColorRole::OnSurface : ColorRole::OnSurfaceVariant));
    }

    const bool hasDetail = !activity.finished && (!activity.detailLeft.empty() || !activity.detailRight.empty());
    setShown(*m_detailRow, hasDetail);
    if (hasDetail) {
      m_detailLeft->setText(activity.detailLeft);
      const bool hasRight = !activity.detailRight.empty();
      setShown(*m_detailRight, hasRight);
      if (hasRight) {
        m_detailRight->setText(activity.detailRight);
      }
    }

    const bool showSummary = (activity.finished && activity.failed() && !activity.summary.empty())
        || (!activity.finished && !hasDetail && !activity.summary.empty());
    setShown(*m_summary, showSummary);
    if (showSummary) {
      m_summary->setText(activity.summary);
      m_summary->setColor(colorSpecFromRole(activity.failed() ? ColorRole::Error : ColorRole::OnSurfaceVariant));
    }

    const bool hasFooter = !activity.finished;
    setShown(*m_footerRow, hasFooter);
    setShown(*m_review, hasFooter && activity.canReview);
    setShown(*m_pause, hasFooter && (activity.canPause || activity.paused));
    m_pause->setGlyph(activity.paused ? "player-play" : "player-pause");
    m_pause->setTooltip(i18n::tr(activity.paused ? "jobs.panel.resume" : "jobs.panel.pause"));
    setShown(*m_cancel, hasFooter && activity.canCancel);
    if (hasFooter) {
      m_current->setText(
          activity.currentItem.empty() ? std::string()
                                       : i18n::tr("jobs.panel.current-item", "item", activity.currentItem)
      );
    }
  }

  std::uint64_t id() const noexcept { return m_id; }

  std::optional<ActivityAction> focusedAction(const InputArea* focused) const {
    if (focused == nullptr) {
      return std::nullopt;
    }
    const std::array<std::pair<const Button*, ActivityAction>, 5> pairs{{
        {m_details, ActivityAction::Details},
        {m_review, ActivityAction::Review},
        {m_pause, ActivityAction::Pause},
        {m_cancel, ActivityAction::Cancel},
        {m_retry, ActivityAction::Retry},
    }};
    for (const auto& [button, action] : pairs) {
      if (button != nullptr && button->inputArea() == focused) {
        return action;
      }
    }
    return std::nullopt;
  }

  InputArea* focusForAction(ActivityAction action) const {
    Button* target = action == ActivityAction::Details ? m_details
        : action == ActivityAction::Review             ? m_review
        : action == ActivityAction::Pause              ? m_pause
        : action == ActivityAction::Cancel             ? m_cancel
                                                       : m_retry;
    if (effectivelyVisible(target, this)) {
      return target->inputArea();
    }
    return firstVisibleAction();
  }

  InputArea* firstVisibleAction() const {
    for (Button* candidate : {m_details, m_review, m_pause, m_cancel, m_retry}) {
      if (effectivelyVisible(candidate, this)) {
        return candidate->inputArea();
      }
    }
    return nullptr;
  }

private:
  std::uint64_t m_id = 0;
  void setLabelWidths(float available) { m_summary->setMaxWidth(std::max(1.0F, available - 2 * Style::spaceXs)); }
  LayoutSize doMeasure(Renderer& renderer, const LayoutConstraints& constraints) override {
    setLabelWidths(constraints.hasMaxWidth ? constraints.maxWidth : 484.0F);
    return Flex::doMeasure(renderer, constraints);
  }
  void doArrange(Renderer& renderer, const LayoutRect& rect) override {
    setLabelWidths(rect.width);
    Flex::doArrange(renderer, rect);
  }
  void doLayout(Renderer& renderer) override {
    setLabelWidths(width());
    Flex::doLayout(renderer);
  }

  Glyph* m_glyph = nullptr;
  Label *m_title = nullptr, *m_finishedSummary = nullptr, *m_statusRight = nullptr;
  Flex *m_progressRow = nullptr, *m_detailRow = nullptr, *m_footerRow = nullptr;
  ProgressBar* m_progress = nullptr;
  Label *m_percent = nullptr, *m_detailLeft = nullptr, *m_detailRight = nullptr;
  Label *m_summary = nullptr, *m_current = nullptr;
  Button *m_details = nullptr, *m_pause = nullptr, *m_cancel = nullptr, *m_review = nullptr, *m_retry = nullptr;
  // Read by the shared pause button at click time, without capturing the row.
  std::shared_ptr<bool> m_paused = std::make_shared<bool>(false);
};

OperationsView::OperationsView(Action action) : m_action(std::move(action)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  setFillWidth(true);
  setFlexGrow(1.0F);
  addChild(
      ui::scrollView(
          {.out = &m_scroll, .viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .fillWidth = true, .flexGrow = 1.0F}
      )
  );
  m_scroll->content()->setAlign(FlexAlign::Stretch);
}
OperationsView::~OperationsView() = default;

bool OperationsView::sync(std::vector<luciole::JobActivity> activities) {
  const bool structural = activities.size() != m_activities.size()
      || !std::ranges::equal(activities, m_activities, {}, &luciole::JobActivity::id, &luciole::JobActivity::id);
  m_structureDirty |= structural;
  m_activities = std::move(activities);
  return structural;
}

void OperationsView::syncRows() {
  InputArea* const beforeFocus = m_getFocused ? m_getFocused() : nullptr;
  std::optional<std::pair<std::uint64_t, ActivityAction>> savedFocus;
  if (beforeFocus != nullptr) {
    for (const Row* row : m_rows) {
      if (const auto action = row->focusedAction(beforeFocus)) {
        savedFocus = {row->id(), *action};
        break;
      }
    }
  }
  if (std::exchange(m_structureDirty, false)) {
    m_rows.clear();
    while (!m_scroll->content()->children().empty()) {
      (void)m_scroll->content()->removeChild(m_scroll->content()->children().back().get());
    }
    for (const auto& activity : m_activities) {
      // Separators sit between rows only; the popover footer draws its own edge below the last one.
      if (!m_rows.empty()) {
        m_scroll->content()->addChild(ui::separator({}));
      }
      auto row = std::make_unique<Row>(activity.id, m_action);
      m_rows.push_back(row.get());
      m_scroll->content()->addChild(std::move(row));
    }
    if (m_activities.empty()) {
      m_scroll->content()->addChild(
          ui::label(
              {.text = i18n::tr("jobs.panel.empty"),
               .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
               .maxLines = 1}
          )
      );
    }
  }
  for (std::size_t index = 0; index < m_rows.size(); ++index) {
    m_rows[index]->bind(m_activities[index]);
  }
  if (savedFocus && m_setFocused) {
    InputArea* replacement = nullptr;
    for (const Row* row : m_rows) {
      if (row->id() == savedFocus->first) {
        replacement = row->focusForAction(savedFocus->second);
        break;
      }
    }
    if (replacement == nullptr) {
      for (const Row* row : m_rows) {
        if (InputArea* candidate = row->firstVisibleAction()) {
          replacement = candidate;
          break;
        }
      }
    }
    m_setFocused(replacement);
  }
}

void OperationsView::doLayout(Renderer& renderer) {
  syncRows();
  Flex::doLayout(renderer);
}

void OperationsView::revealFocus(InputArea* focus) { m_scroll->requestScrollIntoView(focus); }

float OperationsView::contentHeight() const { return m_scroll->content()->height(); }

void OperationsView::setFocusCallbacks(
    std::function<InputArea*()> getFocused, std::function<void(InputArea*)> setFocused
) {
  m_getFocused = std::move(getFocused);
  m_setFocused = std::move(setFocused);
}

LayoutSize OperationsView::doMeasure(Renderer& renderer, const LayoutConstraints& constraints) {
  syncRows();
  return Flex::doMeasure(renderer, constraints);
}
void OperationsView::doArrange(Renderer& renderer, const LayoutRect& rect) {
  syncRows();
  Flex::doArrange(renderer, rect);
}
