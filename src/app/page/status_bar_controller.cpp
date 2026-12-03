#include "app/page/status_bar_controller.h"

#include "app/page/file_keyboard_controller.h"
#include "app/page/page_context.h"
#include "app/page/settings_controller.h"
#include "app/workspace_layout.h"
#include "browser/browser_controller.h"
#include "browser/places.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"
#include "platform/desktop_integration.h"
#include "render/animation/animation_manager.h"
#include "ui/builders.h"
#include "ui/palette.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace {
  constexpr float kRevealMs = 160.0F;
  // The hidden tab sits this far below its docked position; the page body clips it.
  constexpr float kRevealSlide = 6.0F;
  constexpr auto kMessageTimeout = std::chrono::seconds(5);
} // namespace

StatusBarController::StatusBarController(
    PageContext& page, AnimationManager& animations, luciole::PinService& pins, SettingsController& settings,
    FileKeyboardController& keys
)
    : m_page(page), m_animations(animations), m_pins(pins), m_settings(settings), m_keys(keys) {}

StatusBarController::~StatusBarController() { m_animations.cancelForOwner(this); }

void StatusBarController::setMessage(std::string message) {
  m_actionError = std::move(message);
  if (m_actionError.empty()) {
    m_messageTimer.stop();
    return;
  }
  m_messageTimer.start(kMessageTimeout, [this] {
    m_actionError.clear();
    m_page.requestSync();
  });
}

void StatusBarController::clearMessage() { setMessage({}); }

std::unique_ptr<Flex> StatusBarController::build() {
  auto pill = ui::row(
      {.out = &m_pill,
       .align = FlexAlign::Center,
       .gap = Style::spaceMd,
       .paddingV = Style::spaceXs,
       .paddingH = Style::spaceMd,
       .fill = colorSpecFromRole(ColorRole::SurfaceContainer),
       .opacity = 0.0F,
       .visible = false,
       .participatesInLayout = false,
       .configure = [](Flex& tab) { tab.setStyleRadii(Radii(Style::radiusMd, Style::radiusMd, 0.0F, 0.0F)); }},
      ui::row(
          {.align = FlexAlign::Center},
          ui::label(
              {.out = &m_message,
               .fontSize = Style::fontSizeCaption,
               .maxLines = 1,
               .visible = false,
               .participatesInLayout = false,
               .configure = [](Label& label) { label.setUseMarkup(false); }}
          ),
          ui::label(
              {.out = &m_status,
               .fontSize = Style::fontSizeCaption,
               .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
               .maxLines = 1,
               .configure = [](Label& label) { label.setUseMarkup(false); }}
          )
      ),
      ui::label(
          {.out = &m_freeSpace,
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxWidth = 160.0F,
           .maxLines = 1,
           .textAlign = TextAlign::End}
      )
  );
  pill->setZIndex(5);
  return pill;
}

std::unique_ptr<Flex> StatusBarController::buildNotice() {
  return ui::column(
      {.out = &m_noticeArea,
       .align = FlexAlign::Center,
       .justify = FlexJustify::Center,
       .gap = Style::spaceSm,
       .padding = Style::spaceLg,
       .flexGrow = 1.0F},
      ui::glyph(
          {.out = &m_noticeGlyph,
           .glyph = "folder-open",
           .glyphSize = 48.0F,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}
      ),
      ui::label(
          {.out = &m_notice,
           .fontSize = Style::fontSizeTitle,
           .fontWeight = FontWeight::SemiBold,
           .maxLines = 2,
           .textAlign = TextAlign::Center,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      ),
      ui::label(
          {.out = &m_noticeDetail,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 4,
           .textAlign = TextAlign::Center,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      )
  );
}

void StatusBarController::sync(bool miller) {
  const auto& browser = m_page.browser();
  const auto& model = browser.model();
  const auto& snapshot = model.snapshot();
  const auto context = browser.contextSerial();
  if (m_statusContext != context) {
    m_statusContext = context;
    m_contextLoaded = false;
    m_freeBytes.reset();
  }
  if (snapshot.status == luciole::DirectoryStatus::Ready) {
    m_contextLoaded = true;
  }
  const bool refreshing = snapshot.status == luciole::DirectoryStatus::Loading;
  const bool loading = refreshing && (!m_contextLoaded || snapshot.incrementalResults);
  const bool alwaysShow = m_page.settings().alwaysShowStatusBar;
  // An action message or failure stands out in its own label; definite failures use the error color.
  std::string message;
  auto role = ColorRole::OnSurface;
  std::string status;
  const auto append = [&status](std::string_view part) {
    status += status.empty() ? "" : " · ";
    status += part;
  };
  // The idle folder count stays hidden unless the setting keeps the pill visible.
  bool needed = true;
  if (!m_actionError.empty()) {
    message = m_actionError;
  } else if (!m_pins.sessionError().empty()) {
    message = i18n::tr("status-bar.error.session-save", "error", m_pins.sessionError());
    role = ColorRole::Error;
  } else if (!m_pins.error().empty()) {
    message = i18n::tr("status-bar.error.pins-update", "error", m_pins.error());
    role = ColorRole::Error;
  } else if (!m_settings.error().empty()) {
    message = m_settings.error();
    role = ColorRole::Error;
  } else if (!m_page.browser().message().empty()) {
    message = m_page.browser().message();
  } else if (snapshot.error) {
    message = snapshot.error->message;
    role = ColorRole::Error;
  } else if (!m_page.browser().searchQuery().empty()) {
    status = loading                                             ? i18n::tr("status-bar.search.in-progress") + " · "
        : snapshot.status == luciole::DirectoryStatus::Cancelled ? i18n::tr("status-bar.search.stopped") + " · "
                                                                 : std::string{};
    status += i18n::trp("status-bar.search.results", static_cast<long>(model.rows().size()));
    if (const auto skipped = m_page.browser().skippedSearchFolders(); skipped != 0) {
      status += " · " + i18n::trp("status-bar.search.unsearched", static_cast<long>(skipped));
    }
  } else if (loading) {
    status = snapshot.location && snapshot.location->isNetworkDiscovery() ? i18n::tr("status-bar.network.finding")
                                                                          : i18n::tr("status-bar.folder.loading");
  } else if (snapshot.status == luciole::DirectoryStatus::Cancelled) {
    status = i18n::tr("status-bar.folder.loading-stopped");
  } else {
    needed = alwaysShow;
    std::size_t hidden = 0;
    if (!model.filter().showHidden) {
      for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
        hidden += snapshot.entries.brief(i).hidden;
      }
    }
    status = i18n::trp("status-bar.count.items", static_cast<long>(model.rows().size()));
    if (hidden > 0) {
      status += " · " + i18n::tr("status-bar.count.hidden", "count", hidden);
    }
  }
  if (snapshot.location && snapshot.location->isTrash() && !snapshot.error && !refreshing) {
    append(i18n::tr("status-bar.folder.refresh-hint"));
  }
  if (!model.selection().selected.empty()) {
    needed = true;
    append(i18n::tr("status-bar.count.selected", "count", model.selection().selected.size()));
    const auto summary = model.selectionSummary();
    if (summary.pendingSizes != 0) {
      append(i18n::tr("status-bar.size.reading"));
    } else if (summary.overflow) {
      append(i18n::tr("status-bar.size.exceeds-limit"));
    } else if (summary.files != 0 && summary.unknownSizes == summary.files) {
      append(i18n::tr("status-bar.size.unknown"));
    } else if (summary.files != 0) {
      const luciole::GString size(g_format_size_full(summary.bytes, G_FORMAT_SIZE_IEC_UNITS));
      const bool atLeast = summary.unknownSizes != 0;
      const bool inFiles = summary.folders != 0 || summary.others != 0;
      append(
          atLeast && inFiles ? i18n::tr("status-bar.size.at-least-files", "size", size.get())
              : atLeast      ? i18n::tr("status-bar.size.at-least", "size", size.get())
              : inFiles      ? i18n::tr("status-bar.size.in-files", "size", size.get())
                             : std::string(size.get())
      );
    }
  }
  if (const auto typed = m_keys.typeaheadText(); !typed.empty()) {
    needed = true;
    status = i18n::tr("status-bar.typeahead.select", "text", typed) + (status.empty() ? "" : " · " + status);
  }
  // A hiding tab keeps its last message while it fades out.
  if (needed) {
    m_message->setText(message);
    m_message->setColor(colorSpecFromRole(role));
    m_message->setVisible(!message.empty());
    m_message->setParticipatesInLayout(!message.empty());
    m_status->setText(!message.empty() && !status.empty() ? " · " + status : status);
  }
  // The notice repeats the message, or the status when there is none.
  status = message.empty() ? status : message;
  auto freeBytes = snapshot.metadata.filesystem.freeBytes;
  if (freeBytes) {
    m_freeBytes = freeBytes;
  } else if (snapshot.metadataLoading) {
    freeBytes = m_freeBytes;
  } else {
    m_freeBytes.reset();
  }
  m_freeSpaceAvailable =
      freeBytes && !snapshot.filesystemError && !snapshot.error && snapshot.location && !snapshot.location->isTrash();
  if (m_freeSpaceAvailable) {
    const luciole::GString size(g_format_size_full(*freeBytes, G_FORMAT_SIZE_IEC_UNITS));
    m_freeSpace->setText(i18n::tr("status-bar.disk.free", "size", size.get()));
  }
  if (std::exchange(m_needed, needed) != needed) {
    reveal();
  }
  // Empty list: a glyph, a short title and, when useful, one explanatory sentence.
  struct Notice {
    const char* glyph;
    std::string title, detail;
  };
  const auto notice = [&] -> Notice {
    if (snapshot.error) {
      return {
          "alert-triangle",
          snapshot.location && snapshot.location->isNetworkDiscovery() ? i18n::tr("status-bar.network.unavailable")
                                                                       : i18n::tr("status-bar.folder.open-failed"),
          status
      };
    }
    if (loading) {
      return {"hourglass-empty", status, {}};
    }
    if (snapshot.status == luciole::DirectoryStatus::Cancelled
        || !m_page.browser().message().empty()
        || !m_settings.error().empty()) {
      return {"alert-triangle", status, {}};
    }
    if (const auto& query = m_page.browser().searchQuery(); !query.empty()) {
      return {
          "search", i18n::tr("status-bar.search.no-results"), i18n::tr("status-bar.search.no-match", "query", query)
      };
    }
    if (snapshot.entries.empty()) {
      if (snapshot.location && snapshot.location->isNetworkDiscovery()) {
        return {"network", i18n::tr("status-bar.network.none-found"), i18n::tr("status-bar.network.manual-hint")};
      }
      if (snapshot.location && snapshot.location->isDeviceRoot()) {
        return {"device-mobile", i18n::tr("status-bar.device.locked"), i18n::tr("status-bar.device.unlock-hint")};
      }
      return snapshot.location == luciole::Location::trash()
          ? Notice{"trash", i18n::tr("status-bar.folder.trash-empty"), {}}
          : Notice{"folder-open", i18n::tr("status-bar.folder.empty"), {}};
    }
    return {"eye-off", i18n::tr("status-bar.folder.no-visible"), i18n::tr("status-bar.folder.hidden-hint")};
  }();
  m_noticeGlyph->setGlyph(notice.glyph);
  m_notice->setText(notice.title);
  m_noticeDetail->setText(notice.detail);
  m_noticeDetail->setVisible(!notice.detail.empty());
  m_noticeDetail->setParticipatesInLayout(!notice.detail.empty());
  const bool empty = model.rows().empty();
  m_noticeArea->setVisible(empty && !miller);
  m_noticeArea->setParticipatesInLayout(empty && !miller);
}

void StatusBarController::layout(float paneWidth) {
  const bool showFreeSpace =
      m_freeSpaceAvailable && (paneWidth >= kMinimumFreeSpacePaneWidth || m_page.settings().alwaysShowStatusBar);
  m_freeSpace->setVisible(showFreeSpace);
  m_freeSpace->setParticipatesInLayout(showFreeSpace);
}

void StatusBarController::arrange(Renderer& renderer, float width, float height) {
  if (!m_pill->visible()) {
    return;
  }
  // Docked to the bottom edge of the page body at its trailing corner, clear of the vertical scrollbar.
  const float inset = Style::spaceSm;
  const float trailing = inset + Style::scrollbarWidth + Style::scrollbarGap;
  const float maximum = std::max(1.0F, width - inset - trailing);
  // Text budget inside the tab; the message gives way first so the status after it stays readable.
  float budget = maximum - 2.0F * Style::spaceMd;
  if (m_freeSpace->visible()) {
    budget -= Style::spaceMd + m_freeSpace->Node::measure(renderer, {}).width;
  }
  budget = std::max(1.0F, budget);
  m_status->setMaxWidth(budget);
  m_message->setMaxWidth(
      m_message->visible() ? std::max(1.0F, budget - m_status->Node::measure(renderer, {}).width) : 0.0F
  );
  LayoutConstraints constraints;
  constraints.setMaxWidth(maximum);
  const auto size = m_pill->measure(renderer, constraints);
  const float pillWidth = std::min(size.width, maximum);
  m_pill->arrange(
      renderer, {Style::rtl() ? trailing : width - trailing - pillWidth, height - size.height, pillWidth, size.height}
  );
}

void StatusBarController::reveal() {
  m_animations.cancelForOwner(this);
  if (m_needed) {
    m_pill->setVisible(true);
  }
  const float from = m_reveal;
  const float target = m_needed ? 1.0F : 0.0F;
  m_animations.animate(
      0.0F, 1.0F, kRevealMs, Easing::EaseOutCubic,
      [this, from, target](float progress) {
        m_reveal = std::lerp(from, target, progress);
        m_pill->setOpacity(m_reveal);
        m_pill->setTranslate(0.0F, (1.0F - m_reveal) * kRevealSlide);
        m_page.surface().requestRedraw();
      },
      [this] {
        m_pill->setVisible(m_needed);
        m_page.surface().requestLayout();
      },
      this
  );
}

bool StatusBarController::noticeShown() const { return m_notice != nullptr && m_noticeArea->visible(); }

LayoutRect StatusBarController::statusRect() const { return m_status ? sceneRect(*m_status) : LayoutRect{}; }
