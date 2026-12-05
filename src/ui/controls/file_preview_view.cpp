#include "ui/controls/file_preview_view.h"

#include "browser/location_presentation.h"
#include "browser/time_format.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"
#include "ui/browser/preview_layout.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/card_style.h"
#include "ui/controls/file_metadata_view.h"
#include "ui/controls/folder_totals_view.h"
#include "ui/controls/label.h"
#include "ui/controls/selectable_label.h"
#include "ui/dialogs/dialog_chrome.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <array>
#include <format>

namespace {
  // Type icon shown on the stage when the file has neither an image nor a text preview, also while one loads.
  constexpr float kFallbackIconSize = 128.0F;
  constexpr float kStatusPillHeight = 20.0F;

  // One compact contents line for a selected folder; Properties keeps the detailed inspection notes.
  std::string folderContentsLine(const luciole::FolderTotalsSnapshot& totals) {
    const auto line = std::format("{} · {}", folderTotalsSizeText(totals), folderTotalsCountsText(totals));
    return totals.phase == luciole::FolderTotalsPhase::Running ? i18n::tr("preview.panel.calculating") + " · " + line
        : totals.partial()                                     ? i18n::tr("preview.panel.partial") + " · " + line
                                                               : line;
  }
} // namespace

FilePreviewView::FilePreviewView(
    luciole::FileIconCache& icons, bool quick, std::function<void()> close, std::function<void()> open,
    std::function<void()> openWith, std::function<void()> toggleExpanded
)
    : m_quick(quick) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  if (quick) {
    // The quick preview is a dialog: same chrome, header, and footer as the others.
    luciole::applyDialogStyle(*this);
    auto expand = ui::button(
        {.out = &m_expandPreview,
         .glyph = "arrows-maximize",
         .variant = ButtonVariant::Ghost,
         .tooltip = i18n::tr("preview.panel.expand-text-preview"),
         .visible = false,
         .participatesInLayout = false,
         .onClick = std::move(toggleExpanded)}
    );
    addChild(
        luciole::dialogHeader(i18n::tr("preview.panel.title"), "eye", std::move(close), &m_heading, std::move(expand))
    );
  } else {
    // Docked, the preview is part of the flush content plane.
    setPadding(Style::spaceMd);
    setGap(Style::spaceMd);
    setFill(colorSpecFromRole(ColorRole::Surface));
    addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm, .minHeight = 24.0F},
            ui::glyph({.glyph = "eye", .color = colorSpecFromRole(ColorRole::Primary)}),
            ui::label(
                {.out = &m_heading,
                 .text = i18n::tr("preview.panel.title"),
                 .fontWeight = FontWeight::SemiBold,
                 .maxLines = 1,
                 .flexGrow = 1}
            ),
            ui::button(
                {.glyph = "x",
                 .glyphSize = Style::baseGlyphSize,
                 .controlHeight = 24.0F,
                 .variant = ButtonVariant::Ghost,
                 .tooltip = i18n::tr("preview.panel.close"),
                 .followsCloseButtons = true,
                 .padding = Style::spaceXs,
                 .width = 24.0F,
                 .onClick = std::move(close)}
            )
        )
    );
  }
  auto body = ui::scrollView({.viewportPaddingH = 0, .viewportPaddingV = 0, .fillWidth = true, .flexGrow = 1});
  m_scroll = body.get();
  body->content()->setAlign(FlexAlign::Stretch);
  body->content()->setGap(Style::spaceMd);
  auto image = std::make_unique<luciole::FileIcon>(icons, 192);
  m_image = image.get();
  const auto literal = [](Label& label) { label.setUseMarkup(false); };
  // Text previews read as a page on the stage, scrolling inside it so the facts below stay put.
  auto text = ui::scrollView(
      {.out = &m_textScroll,
       .viewportPaddingH = Style::spaceSm,
       .viewportPaddingV = 0.0F,
       .fillWidth = true,
       .flexGrow = 1}
  );
  // Caption size, like the Details values: more lines fit on the page.
  text->content()->addChild(
      ui::selectableLabel(
          {.out = &m_text, .label = {.fontSize = Style::fontSizeCaption, .fontFamily = "monospace", .maxLines = 400}}
      )
  );
  text->content()->setAlign(FlexAlign::Stretch);
  m_paletteConn = paletteChanged().connect([this] {
    if (m_highlights) {
      updateTextHighlights();
    }
  });
  // Full content width, styled like the Details card below so their edges line up.
  auto page = ui::column(
      {.out = &m_page,
       .align = FlexAlign::Stretch,
       .fillWidth = true,
       .clipChildren = true,
       .configure =
           [](Flex& page) {
             page.setCardStyle();
             page.setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
             // The page holds the vertical inset; the viewport clips at its own edge, so lines stop short of the
             // border.
             page.setPadding(Style::spaceSm, 0.0F);
           }},
      std::move(text)
  );
  // Every file shows in the same fixed stage, so stepping through files never moves the name or Details.
  body->content()->addChild(
      ui::column(
          {.out = &m_stage, .align = FlexAlign::Center, .justify = FlexJustify::Center}, std::move(image),
          std::move(page)
      )
  );
  body->content()->addChild(
      ui::label({.out = &m_name, .fontWeight = FontWeight::SemiBold, .maxLines = 3, .configure = literal})
  );
  auto details = std::make_unique<FileMetadataView>();
  m_metadata = details.get();
  Flex* card = nullptr;
  // A short preview status ("Truncated", "File changed") rides in the Details heading, taking no row of its own.
  auto detailsCard = luciole::card(
      i18n::tr("common.details"), &card,
      ui::row(
          {.out = &m_statusPill,
           .align = FlexAlign::Center,
           .paddingH = Style::spaceSm,
           .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
           .radius = kStatusPillHeight / 2.0F,
           .height = kStatusPillHeight},
          ui::label({.out = &m_status, .fontSize = Style::fontSizeCaption, .maxLines = 1, .configure = literal})
      )
  );
  m_details = detailsCard.get();
  card->addChild(std::move(details));
  body->content()->addChild(std::move(detailsCard));
  addChild(std::move(body));
  if (quick) {
    addChild(
        ui::row(
            {.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
            ui::button(
                {.out = &m_openWith,
                 .text = i18n::tr("preview.panel.open-with"),
                 .variant = ButtonVariant::Default,
                 .onClick = std::move(openWith)}
            ),
            ui::button(
                {.out = &m_open,
                 .text = i18n::tr("common.open"),
                 .variant = ButtonVariant::Primary,
                 .minWidth = 88.0F,
                 .onClick = std::move(open)}
            )
        )
    );
    return;
  }
  // The pane is narrow: both actions share its width rather than huddling at one edge.
  addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          ui::button(
              {.out = &m_open,
               .text = i18n::tr("common.open"),
               .controlHeight = Style::controlHeightSm,
               .variant = ButtonVariant::Default,
               .paddingH = Style::spaceSm,
               .flexGrow = 1.0F,
               .onClick = std::move(open)}
          ),
          ui::button(
              {.out = &m_openWith,
               .text = i18n::tr("preview.panel.open-with"),
               .controlHeight = Style::controlHeightSm,
               .variant = ButtonVariant::Outline,
               .tooltip = i18n::tr("preview.panel.open-with"),
               .paddingH = Style::spaceSm,
               .flexGrow = 1.0F,
               .onClick = std::move(openWith)}
          )
      )
  );
}
void FilePreviewView::sync(
    const luciole::PreviewSnapshot& snapshot, float width, float height, std::string_view typeLabel,
    luciole::TimeFormat timeFormat, bool expanded
) {
  const float budget = std::max(40.0F, width - Style::spaceMd * 2 - Style::scrollbarWidth - Style::scrollbarGap);
  // Both headers hold a glyph ahead of the title.
  m_heading->setMaxWidth(
      std::max(1.0F, width - Style::spaceMd * 2 - Style::controlHeightSm - Style::spaceSm * 2 - Style::baseGlyphSize)
  );
  for (auto* button : {m_open, m_openWith}) {
    button->setMaxWidth(std::max(40.0F, width - Style::spaceMd * 2));
  }
  m_name->setMaxWidth(budget);
  // Half the card: the "Details" heading keeps its room beside the badge.
  m_status->setMaxWidth(std::max(40.0F, budget / 2.0F - Style::spaceSm * 2));
  const auto stage = luciole::previewStage(width, height, m_quick, expanded);
  // The stage holds the image box plus room for its shadow; the text page fills all of it.
  const float stageHeight = stage.height + luciole::kPreviewImageInset * 2;
  m_stage->setMinHeight(stageHeight);
  m_stage->setMaxHeight(stageHeight);
  m_page->setMinHeight(stageHeight);
  m_page->setMaxHeight(stageHeight);
  m_text->label().setMaxWidth(
      std::max(40.0F, budget - Style::spaceSm * 2 - Style::scrollbarWidth - Style::scrollbarGap)
  );
  const auto& entry = snapshot.entry;
  const std::string location = entry ? entry->location().uri() : "";
  if (location != m_location) {
    m_location = location;
    m_text->clearSelection();
    m_scroll->requestScrollToOffset(0);
    m_textScroll->requestScrollToOffset(0);
  }
  // The quick preview titles itself with the file name; the docked pane names it in the body. The empty-state hint
  // reads as plain secondary text.
  if (m_quick) {
    m_heading->setText(entry ? entry->displayName() : i18n::tr("preview.panel.title"));
  }
  const bool showName = !m_quick || !entry;
  m_name->setVisible(showName);
  m_name->setParticipatesInLayout(showName);
  m_name->setText(entry ? entry->displayName() : i18n::tr("preview.panel.empty"));
  m_name->setFontWeight(entry ? FontWeight::SemiBold : FontWeight::Normal);
  m_name->setColor(colorSpecFromRole(entry ? ColorRole::OnSurface : ColorRole::OnSurfaceVariant));
  luciole::MetadataFields metadata;
  luciole::MetadataFields fileFacts;
  if (entry) {
    const auto type = !typeLabel.empty()
        ? std::string(typeLabel)
        : luciole::fileTypeDescription(entry->type, entry->symlink, entry->contentType);
    metadata.push_back({i18n::tr("common.type"), type});
    if (entry->size && entry->type != luciole::FileType::Directory) {
      const luciole::GString size(g_format_size_full(*entry->size, G_FORMAT_SIZE_IEC_UNITS));
      metadata.push_back({i18n::tr("preview.panel.file-size"), size.get()});
    }
    if (snapshot.totals.phase != luciole::FolderTotalsPhase::Idle) {
      metadata.push_back({i18n::tr("preview.panel.contents"), folderContentsLine(snapshot.totals)});
    }
    if (entry->modifiedSeconds && *entry->modifiedSeconds <= G_MAXINT64) {
      fileFacts.push_back(
          {i18n::tr("common.modified"), luciole::formatExactTimestamp(entry->modifiedSeconds, timeFormat)}
      );
    }
    fileFacts.push_back(
        {.label = i18n::tr("common.location"),
         .value = luciole::locationEditText(entry->location()),
         .singleLine = true}
    );
    m_image->bind(luciole::iconSource(entry->icon), colorSpecFromRole(ColorRole::OnSurface));
  }
  const auto* pixels = snapshot.image && snapshot.image->pixels ? &*snapshot.image->pixels : nullptr;
  if (pixels) {
    // The image box is the whole stage; FileIcon contains the picture in it and rounds the fitted rect.
    m_image->setIconSize(stage.width);
    m_image->setPreviewHeight(stage.height);
    m_image->setPreparedImage(snapshot.image);
  } else {
    // Shrinks with a short stage, like the image and text page, instead of overflowing it.
    m_image->setIconSize(std::min(kFallbackIconSize, std::max(16.0F, stage.height)));
    m_image->setPreviewHeight(0);
    m_image->setPreparedImage(nullptr);
  }
  const bool page = !pixels && !snapshot.text.empty();
  if (m_expandPreview) {
    m_expandPreview->setVisible(page);
    m_expandPreview->setParticipatesInLayout(page);
    if (m_expanded != expanded) {
      m_expanded = expanded;
      m_expandPreview->setGlyph(expanded ? "arrows-minimize" : "arrows-maximize");
      m_expandPreview->setTooltip(
          expanded ? i18n::tr("preview.panel.collapse-text-preview") : i18n::tr("preview.panel.expand-text-preview")
      );
    }
  }
  m_stage->setVisible(entry.has_value());
  m_stage->setParticipatesInLayout(entry.has_value());
  m_image->setVisible(!page);
  m_image->setParticipatesInLayout(!page);
  m_page->setVisible(page);
  m_page->setParticipatesInLayout(page);
  m_details->setVisible(entry.has_value());
  m_details->setParticipatesInLayout(entry.has_value());
  metadata.insert(metadata.end(), snapshot.metadata.begin(), snapshot.metadata.end());
  metadata.insert(metadata.end(), fileFacts.begin(), fileFacts.end());
  // The table sits inside the Details card, which pads it on both sides.
  m_metadata->sync(metadata, std::max(40.0F, budget - Style::spaceMd * 2), true);
  m_status->setText(snapshot.message);
  m_status->setColor(colorSpecFromRole(
      snapshot.status == luciole::PreviewStatus::Error ? ColorRole::Error : ColorRole::OnSurfaceVariant
  ));
  const bool status = entry.has_value() && !snapshot.message.empty();
  m_statusPill->setVisible(status);
  m_statusPill->setParticipatesInLayout(status);
  if (m_sourceText != snapshot.text || m_highlights != snapshot.highlights) {
    m_sourceText = snapshot.text;
    m_highlights = snapshot.highlights;
    updateTextHighlights();
  }
  m_open->setEnabled(entry.has_value());
  m_openWith->setEnabled(
      entry
      && (entry->type == luciole::FileType::Regular || entry->type == luciole::FileType::Directory)
      && !entry->symlink
  );
}

bool FilePreviewView::selectionKey(std::uint32_t sym, std::uint32_t modifiers) {
  return visible() && m_page->visible() && m_text->selectionKey(sym, modifiers);
}

void FilePreviewView::updateTextHighlights() {
  if (!m_highlights) {
    m_text->setText(m_sourceText);
    return;
  }

  constexpr std::array roles{
      ColorRole::OnSurfaceVariant, ColorRole::Error,   ColorRole::Tertiary, ColorRole::Secondary,
      ColorRole::Primary,          ColorRole::Primary, ColorRole::Tertiary, ColorRole::OnSurface,
  };
  std::array<std::string, roles.size()> colors;
  std::ranges::transform(roles, colors.begin(), [](ColorRole role) { return formatRgbHex(colorForRole(role)); });

  const std::string_view text = m_sourceText;
  std::string markup;
  const auto appendEscaped = [&markup](std::string_view part) {
    const luciole::GString escaped(g_markup_escape_text(part.data(), static_cast<gssize>(part.size())));
    markup += escaped.get();
  };
  std::size_t offset = 0;
  for (const auto& span : *m_highlights) {
    appendEscaped(text.substr(offset, span.begin - offset));
    markup += "<span foreground=\"";
    markup += colors[span.color];
    markup += "\">";
    appendEscaped(text.substr(span.begin, span.end - span.begin));
    markup += "</span>";
    offset = span.end;
  }
  appendEscaped(text.substr(offset));
  m_text->setText(markup, true);
}

bool FilePreviewView::showsImage() const { return m_stage->visible() && m_image->visible(); }
void FilePreviewView::clear(Renderer& renderer) { m_image->releaseFile(renderer); }
