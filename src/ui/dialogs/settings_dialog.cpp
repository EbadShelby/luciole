#include "ui/dialogs/settings_dialog.h"

#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/card_style.h"
#include "ui/controls/input.h"
#include "ui/controls/select.h"
#include "ui/controls/side_list_metrics.h"
#include "ui/controls/slider.h"
#include "ui/controls/stepper.h"
#include "ui/dialogs/dialog_chrome.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace {
  using P = luciole::BrowserPreference;
  void showNode(Node* node, bool shown) {
    node->setVisible(shown);
    node->setParticipatesInLayout(shown);
  }
  // A row's title, with its description below when it has one.
  std::unique_ptr<Node> rowCopy(const std::string& title, const std::string& subtitle) {
    auto titleLabel = ui::label({.text = title, .fontWeight = FontWeight::SemiBold, .maxLines = 2, .flexGrow = 1.0F});
    if (subtitle.empty()) {
      return titleLabel;
    }
    return ui::column(
        {.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F}, std::move(titleLabel),
        ui::label(
            {.text = subtitle,
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 3}
        )
    );
  }
  std::vector<std::pair<std::string, luciole::SortField>> sortFields() {
    return {
        {i18n::tr("common.name"), luciole::SortField::Name},
        {i18n::tr("common.type"), luciole::SortField::Type},
        {i18n::tr("common.size"), luciole::SortField::Size},
        {i18n::tr("common.modified"), luciole::SortField::Modified},
        {i18n::tr("common.accessed"), luciole::SortField::Accessed},
        {i18n::tr("common.created"), luciole::SortField::Created},
        {i18n::tr("common.owner"), luciole::SortField::Owner},
        {i18n::tr("common.group"), luciole::SortField::Group},
        {i18n::tr("common.permissions"), luciole::SortField::Permissions},
        {i18n::tr("common.location"), luciole::SortField::Location},
        {i18n::tr("common.items"), luciole::SortField::Items}
    };
  }
  // Like Noctalia's settings rows: every row is at least one control tall, so toggle, slider, dropdown and stepper
  // rows share one height whatever their control measures; descriptions grow a row past it.
  constexpr float kRowPaddingV = 2.0F;
  std::vector<int> widths(int minimum, int maximum, bool automatic = false) {
    std::vector<int> result;
    if (automatic) {
      result.push_back(0);
    }
    for (int value = minimum; value <= maximum; value += 16) {
      result.push_back(value);
    }
    return result;
  }
  std::string keybindRejectionMessage(KeybindRejection reason) {
    switch (reason) {
    case KeybindRejection::Super:
      return i18n::tr("settings.keybind.super-reserved");
    case KeybindRejection::Modifier:
      return i18n::tr("settings.keybind.no-modifiers");
    case KeybindRejection::Printable:
      return i18n::tr("settings.keybind.needs-modifier");
    }
    return i18n::tr("settings.keybind.invalid");
  }
  std::string keybindScopeTitle(luciole::KeybindScope scope) {
    switch (scope) {
    case luciole::KeybindScope::Controls:
      return i18n::tr("settings.keybind-scope.controls");
    case luciole::KeybindScope::FileBrowser:
      return i18n::tr("settings.keybind-scope.file-browser");
    case luciole::KeybindScope::TabsAndWindows:
      return i18n::tr("settings.card.tabs-windows");
    }
    return {};
  }
  // Commands whose defaults include a bare printable key must stay recordable without a modifier.
  ModifierPolicy keybindModifierPolicy(luciole::KeybindCommand command) {
    return command == luciole::KeybindCommand::Validate || command == luciole::KeybindCommand::QuickPreview
        ? ModifierPolicy::Optional
        : ModifierPolicy::Required;
  }
  luciole::KeybindChord toKeybindChord(const KeyChord& chord) { return {chord.sym, chord.modifiers}; }
  std::optional<luciole::KeybindCommand> crossScopeConflict(
      const luciole::KeybindConfig& config, luciole::KeybindCommand command, const luciole::KeybindChord& chord
  ) {
    const auto target = luciole::normalizeKeybindChord(chord);
    for (const auto scope : luciole::kKeybindScopes) {
      if (scope == luciole::keybindCommandScope(command)) {
        continue;
      }
      for (const auto candidate : luciole::keybindCommands(scope)) {
        for (const auto& used : config.chords(candidate)) {
          if (used && luciole::normalizeKeybindChord(*used) == target) {
            return candidate;
          }
        }
      }
    }
    return std::nullopt;
  }
  std::optional<KeyChord> fromKeybindChord(std::optional<luciole::KeybindChord> chord) {
    if (!chord) {
      return std::nullopt;
    }
    return KeyChord{chord->sym, chord->modifiers};
  }
} // namespace

SettingsDialog::SettingsDialog(
    std::function<void(luciole::OverrideEdit)> change, std::function<void()> reset, std::function<void()> close,
    std::function<void()> clearThumbnails, bool compositorSupportsSSD
)
    : m_change(std::move(change)), m_resetAll(std::move(reset)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  auto actions = ui::row(
      {.align = FlexAlign::Center, .gap = Style::spaceSm},
      ui::label(
          {.out = &m_status,
           .fontSize = Style::fontSizeCaption,
           .maxWidth = 260.0F,
           .maxLines = 1,
           .configure =
               [](Label& label) {
                 label.setUseMarkup(false);
                 label.setEllipsize(TextEllipsize::End);
               }}
      ),
      ui::button(
          {.out = &m_reset,
           .text = i18n::tr("settings.reset.label"),
           .glyph = "restore",
           .controlHeight = Style::controlHeightSm,
           .variant = ButtonVariant::Default,
           .onClick = [this] { onResetClicked(); }}
      )
  );
  m_reset->setOnLeave([this] { disarmReset(); });
  addChild(
      luciole::dialogHeader(i18n::tr("common.settings"), "settings", std::move(close), &m_title, std::move(actions))
  );
  auto navigation = ui::column(
      {.out = &m_navigation, .align = FlexAlign::Stretch, .gap = Style::spaceSm, .width = 192.0F},
      ui::input(
          {.out = &m_search,
           .placeholder = i18n::tr("settings.search.placeholder"),
           .clearButtonEnabled = true,
           .width = 192.0F,
           .height = Style::controlHeight,
           .onChange = [this](const std::string& text) { applySearch(text); }}
      ),
      ui::scrollView(
          {.out = &m_navigationScroll,
           .viewportPaddingH = 0.0F,
           .viewportPaddingV = luciole::kSideListViewportPaddingV,
           .fillWidth = true,
           .flexGrow = 1.0F}
      )
  );
  m_navigationScroll->content()->setAlign(FlexAlign::Stretch);
  m_navigationScroll->content()->setGap(Style::spaceXs);
  auto body = ui::scrollView(
      {.out = &m_body,
       .viewportPaddingH = 0.0F,
       .viewportPaddingV = luciole::kSideListViewportPaddingV,
       .fillWidth = true,
       .flexGrow = 1.0F}
  );
  m_body->content()->setAlign(FlexAlign::Stretch);
  // Separates the pages that search results list one after another.
  m_body->content()->setGap(Style::spaceLg);
  m_body->content()->addChild(
      ui::label(
          {.out = &m_noResults,
           .text = i18n::tr("settings.search.no-results"),
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .visible = false,
           .participatesInLayout = false}
      )
  );
  addChild(
      ui::row(
          {.align = FlexAlign::Stretch, .gap = Style::spaceMd, .flexGrow = 1.0F}, std::move(navigation),
          ui::box({.fill = colorSpecFromRole(ColorRole::OutlineVariant), .width = Style::borderWidth}), std::move(body)
      )
  );
  addGeneralPage();
  addAppearancePage(compositorSupportsSSD);
  addViewsPage();
  addListColumnsPage();
  section(i18n::tr("settings.section.thumbnails"), "photo");
  card(i18n::tr("settings.card.generation"));
  addChoice(
      P::ThumbnailPolicy, i18n::tr("settings.thumbnails.label"),
      {{i18n::tr("settings.option.never"), luciole::ThumbnailPolicy::Never},
       {i18n::tr("settings.thumbnails.local-files"), luciole::ThumbnailPolicy::Local},
       {i18n::tr("settings.thumbnails.all-locations"), luciole::ThumbnailPolicy::All}},
      i18n::tr("settings.thumbnails.hint")
  );
  addNumber(
      P::ThumbnailMaxFileMib, i18n::tr("settings.thumbnail-size-limit.label"), {1, 1024}, "MiB",
      i18n::tr("settings.thumbnail-size-limit.hint")
  );
  card(i18n::tr("settings.card.cache"));
  addNumber(
      P::ThumbnailCacheMib, i18n::tr("settings.cache-limit.label"), {16, 8192}, "MiB",
      i18n::tr("settings.cache-limit.hint")
  );
  const std::string cachedTitle = i18n::tr("settings.cache-clear.label");
  const std::string cachedSubtitle = i18n::tr("settings.cache-clear.hint");
  auto cachedRow = ui::row(
      {.align = FlexAlign::Center, .gap = 8.0F, .paddingV = kRowPaddingV, .minHeight = Style::controlHeight},
      rowCopy(cachedTitle, cachedSubtitle),
      ui::button(
          {.out = &m_clearThumbnails,
           .text = i18n::tr("settings.cache-clear.button"),
           .variant = ButtonVariant::Default,
           .minWidth = 180.0F,
           .maxWidth = 180.0F,
           .onClick = std::move(clearThumbnails)}
      )
  );
  addSearchRow(cachedRow.get(), cachedTitle, cachedSubtitle);
  m_section->addChild(std::move(cachedRow));
  addFilePickerPage();
  section(i18n::tr("settings.section.keybinds"), "keyboard");
  addKeybinds();
  selectPage(0);
}

void SettingsDialog::addGeneralPage() {
  section(i18n::tr("settings.section.general"), "adjustments-horizontal");
  card(i18n::tr("settings.card.opening-typing"));
  addChoice(
      P::ActivationMode, i18n::tr("settings.open-items.label"),
      {{i18n::tr("settings.open-items.single-click"), luciole::ActivationMode::SingleClick},
       {i18n::tr("settings.open-items.double-click"), luciole::ActivationMode::DoubleClick}},
      i18n::tr("settings.open-items.hint")
  );
  addChoice(
      P::TypingMode, i18n::tr("settings.typing-mode.label"),
      {{i18n::tr("settings.typing-mode.search"), luciole::TypingMode::Search},
       {i18n::tr("settings.typing-mode.filter"), luciole::TypingMode::Filter},
       {i18n::tr("settings.typing-mode.select"), luciole::TypingMode::Typeahead}},
      i18n::tr("settings.typing-mode.hint")
  );
  addChoice(
      P::DropAction, i18n::tr("settings.drop-action.label"),
      {{i18n::tr("settings.drop-action.ask"), luciole::DropAction::Menu},
       {i18n::tr("settings.drop-action.copy"), luciole::DropAction::Copy},
       {i18n::tr("settings.drop-action.move"), luciole::DropAction::Move}},
      i18n::tr("settings.drop-action.hint")
  );
  addBool(P::AlwaysShowFullPath, i18n::tr("settings.full-path.label"), i18n::tr("settings.full-path.hint"));
  addBool(
      P::SingleClickLocationEdit, i18n::tr("settings.click-to-edit.label"), i18n::tr("settings.click-to-edit.hint")
  );
  addBool(P::BrowseArchives, i18n::tr("settings.browse-archives.label"), i18n::tr("settings.browse-archives.hint"));
  card(i18n::tr("settings.card.tabs-windows"));
  addBool(P::SwitchToNewTab, i18n::tr("settings.switch-new-tab.label"), i18n::tr("settings.switch-new-tab.hint"));
  addBool(P::RestoreLastWindow, i18n::tr("settings.restore-tabs.label"), i18n::tr("settings.restore-tabs.hint"));
  addBool(P::SingleWindow, i18n::tr("settings.single-window.label"), i18n::tr("settings.single-window.hint"));
  card(i18n::tr("settings.card.deletion-drives"));
  addBool(
      P::ConfirmPermanentDeletion, i18n::tr("settings.confirm-deletion.label"),
      i18n::tr("settings.confirm-deletion.hint")
  );
  addBool(P::ShowPermanentDeletion, i18n::tr("settings.show-delete.label"), i18n::tr("settings.show-delete.hint"));
  addBool(
      P::ConfirmDriveRemoval, i18n::tr("settings.confirm-removal.label"), i18n::tr("settings.confirm-removal.hint")
  );
  card(i18n::tr("settings.card.terminal"));
  addTerminal();
}

void SettingsDialog::addAppearancePage(bool compositorSupportsSSD) {
  section(i18n::tr("settings.section.appearance"), "paint");
  card(i18n::tr("settings.card.theme"));
  addChoice(
      P::ColorScheme, i18n::tr("settings.color-scheme.label"),
      {{i18n::tr("settings.option.automatic"), luciole::ColorScheme::Auto},
       {i18n::tr("settings.color-scheme.dark"), luciole::ColorScheme::Dark},
       {i18n::tr("settings.color-scheme.light"), luciole::ColorScheme::Light}},
      i18n::tr("settings.color-scheme.hint")
  );
  addFraction(P::BackgroundOpacity, i18n::tr("settings.opacity.label"), 1.0, 0.01, i18n::tr("settings.opacity.hint"));
  addFraction(
      P::CornerRadiusScale, i18n::tr("settings.corner-radius.label"), 2.0, 0.05,
      i18n::tr("settings.corner-radius.hint"),
      [](double value) { Style::setCornerRadiusScale(static_cast<float>(value)); }
  );
  addBool(
      P::ReduceAnimations, i18n::tr("settings.reduce-animations.label"), i18n::tr("settings.reduce-animations.hint")
  );
  card(i18n::tr("settings.card.window"));
  if (compositorSupportsSSD) {
    addBool(P::UseSSD, i18n::tr("settings.system-decorations.label"), i18n::tr("settings.system-decorations.hint"));
  }
  addBool(P::ShowFolderInTitle, i18n::tr("settings.folder-in-title.label"), i18n::tr("settings.folder-in-title.hint"));
  addBool(P::AlwaysShowTabBar, i18n::tr("settings.tab-bar.label"), i18n::tr("settings.tab-bar.hint"));
  addBool(P::CenterTabs, i18n::tr("settings.center-tabs.label"), i18n::tr("settings.center-tabs.hint"));
  addBool(P::AlwaysShowStatusBar, i18n::tr("settings.status-bar.label"), i18n::tr("settings.status-bar.hint"));
  addBool(P::ShowCloseButtons, i18n::tr("settings.close-buttons.label"), i18n::tr("settings.close-buttons.hint"));
  card(i18n::tr("settings.card.context-menus"));
  addBool(P::CompactMenus, i18n::tr("settings.compact-menus.label"), i18n::tr("settings.compact-menus.hint"));
  addBool(P::ContextMenuIcons, i18n::tr("settings.menu-icons.label"), i18n::tr("settings.menu-icons.hint"));
  addToolbar();
  card(i18n::tr("settings.card.sidebar"));
  addBool(P::ShowSidebar, i18n::tr("settings.show-sidebar.label"), i18n::tr("settings.show-sidebar.hint"));
  addBool(P::SidebarTree, i18n::tr("settings.folder-tree.label"), i18n::tr("settings.folder-tree.hint"));
  addBool(P::ShowDrives, i18n::tr("settings.show-drives.label"), i18n::tr("settings.show-drives.hint"));
  addBool(P::ShowNetwork, i18n::tr("settings.show-network.label"), i18n::tr("settings.show-network.hint"));
  addBool(P::ShowRecent, i18n::tr("settings.show-recent.label"), i18n::tr("settings.show-recent.hint"));
  addBool(P::RememberRecent, i18n::tr("settings.remember-recent.label"), i18n::tr("settings.remember-recent.hint"));
  addNumber(
      P::SidebarWidth, i18n::tr("settings.sidebar-width.label"),
      widths(luciole::kMinSidebarWidth, luciole::kMaxSidebarWidth), "px", i18n::tr("settings.sidebar-width.hint")
  );
  card(i18n::tr("settings.card.preview"));
  addBool(P::ShowPreview, i18n::tr("settings.show-preview.label"), i18n::tr("settings.show-preview.hint"));
  addNumber(
      P::PreviewWidth, i18n::tr("settings.preview-width.label"), widths(208, 800), "px",
      i18n::tr("settings.preview-width.hint")
  );
}

void SettingsDialog::addViewsPage() {
  section(i18n::tr("settings.section.views"), "layout-grid");
  card(i18n::tr("settings.view-mode.label"));
  addChoice(
      P::ViewMode, i18n::tr("settings.view-mode.label"),
      {{i18n::tr("settings.view-mode.grid"), luciole::ViewMode::Grid},
       {i18n::tr("settings.view-mode.list"), luciole::ViewMode::List},
       {i18n::tr("settings.view-mode.columns"), luciole::ViewMode::Miller}},
      i18n::tr("settings.view-mode.hint")
  );
  addChoice(
      P::Density, i18n::tr("settings.density.label"),
      {{i18n::tr("settings.density.compact"), luciole::ViewDensity::Compact},
       {i18n::tr("settings.density.comfortable"), luciole::ViewDensity::Comfortable}},
      i18n::tr("settings.density.hint")
  );
  addChoice(
      P::FilenameTruncation, i18n::tr("settings.long-filenames.label"),
      {{i18n::tr("settings.long-filenames.middle"), luciole::FilenameTruncation::Middle},
       {i18n::tr("settings.long-filenames.end"), luciole::FilenameTruncation::End}},
      i18n::tr("settings.long-filenames.hint")
  );
  addBool(P::RememberFolderViews, i18n::tr("settings.folder-views.label"), i18n::tr("settings.folder-views.hint"));
  addBool(P::ShowEmblems, i18n::tr("settings.emblems.label"), i18n::tr("settings.emblems.hint"));
  addBool(
      P::SelectionGutters, i18n::tr("settings.selection-gutters.label"), i18n::tr("settings.selection-gutters.hint")
  );
  card(i18n::tr("settings.card.dates-times"));
  addChoice(
      P::DateFormat, i18n::tr("settings.date-format.label"),
      {{i18n::tr("settings.date-format.iso"), luciole::DateFormat::Iso},
       {i18n::tr("settings.date-format.friendly"), luciole::DateFormat::Friendly},
       {i18n::tr("settings.date-format.relative"), luciole::DateFormat::Relative}},
      i18n::tr("settings.date-format.hint")
  );
  addChoice(
      P::TimeFormat, i18n::tr("settings.time-format.label"),
      {{i18n::tr("settings.time-format.24-hour"), luciole::TimeFormat::Hour24},
       {i18n::tr("settings.time-format.12-hour"), luciole::TimeFormat::Hour12}},
      i18n::tr("settings.time-format.hint")
  );
  card(i18n::tr("settings.card.files"));
  addBool(P::ShowHidden, i18n::tr("settings.show-hidden.label"), i18n::tr("settings.show-hidden.hint"));
  addBool(P::ShowBackups, i18n::tr("settings.show-backups.label"), i18n::tr("settings.show-backups.hint"));
  addBool(P::CalculateFolderSizes, i18n::tr("settings.folder-sizes.label"), i18n::tr("settings.folder-sizes.hint"));
  auto* limit = addChoice(
      P::FolderSizeLimit, i18n::tr("settings.folder-size-limit.label"),
      {{i18n::tr("settings.item-limit.10-thousand"), 10000},
       {i18n::tr("settings.item-limit.100-thousand"), 100000},
       {i18n::tr("settings.item-limit.1-million"), 1000000},
       {i18n::tr("settings.item-limit.10-million"), 10000000},
       {i18n::tr("settings.item-limit.none"), 0}},
      i18n::tr("settings.folder-size-limit.hint")
  );
  // The limit only applies while folder sizes are calculated in the background.
  m_rows[P::CalculateFolderSizes.id()] = [this, limit, show = std::move(m_rows.at(P::CalculateFolderSizes.id()))] {
    show();
    limit->setEnabled(m_current.calculateFolderSizes);
  };
  addChoice(
      P::DiskUsageLimit, i18n::tr("settings.disk-usage-limit.label"),
      {{i18n::tr("settings.item-limit.10-thousand"), 10000},
       {i18n::tr("settings.item-limit.100-thousand"), 100000},
       {i18n::tr("settings.item-limit.1-million"), 1000000},
       {i18n::tr("settings.item-limit.2-million"), 2000000},
       {i18n::tr("settings.item-limit.10-million"), 10000000},
       {i18n::tr("settings.item-limit.none"), 0}},
      i18n::tr("settings.disk-usage-limit.hint")
  );
  card(i18n::tr("settings.card.sorting"));
  addChoice<luciole::Grouping>(
      P::GroupBy, i18n::tr("actions.group.by"),
      {{i18n::tr("actions.group.none"), luciole::Grouping::None},
       {i18n::tr("common.type"), luciole::Grouping::Type},
       {i18n::tr("actions.group.modified"), luciole::Grouping::Modified}},
      i18n::tr("settings.grouping.hint")
  );
  addChoice(P::SortBy, i18n::tr("settings.sort-by.label"), sortFields(), i18n::tr("settings.sort-by.hint"));
  addBool(P::SortDescending, i18n::tr("settings.sort-descending.label"), i18n::tr("settings.sort-descending.hint"));
  addBool(P::DirectoriesFirst, i18n::tr("settings.folders-first.label"), i18n::tr("settings.folders-first.hint"));
  addBool(P::HiddenLast, i18n::tr("settings.hidden-last.label"), i18n::tr("settings.hidden-last.hint"));
  card(i18n::tr("settings.view-mode.grid"));
  addNumber(
      P::GridIconSize, i18n::tr("settings.grid-icon-size.label"),
      {luciole::kGridIconSizes.begin(), luciole::kGridIconSizes.end()}, "px", i18n::tr("settings.grid-icon-size.hint")
  );
  addBool(P::ShowSizeCaption, i18n::tr("settings.size-caption.label"), i18n::tr("settings.size-caption.hint"));
  addBool(P::ShowTypeCaption, i18n::tr("settings.type-caption.label"), i18n::tr("settings.type-caption.hint"));
  addBool(
      P::ShowModifiedCaption, i18n::tr("settings.modified-caption.label"), i18n::tr("settings.modified-caption.hint")
  );
  card(i18n::tr("settings.card.column-view"));
  addNumber(
      P::MillerColumnWidth, i18n::tr("settings.column-width.label"), {180, 208, 240, 260, 300, 360, 480, 640, 800},
      "px", i18n::tr("settings.column-width.hint")
  );
  addBool(P::MillerShowParents, i18n::tr("settings.show-parents.label"), i18n::tr("settings.show-parents.hint"));
}

void SettingsDialog::addListColumnsPage() {
  section(i18n::tr("settings.section.list-columns"), "list-details");
  card(i18n::tr("settings.view-mode.list"));
  addBool(
      P::ExpandableFolders, i18n::tr("settings.expandable-folders.label"), i18n::tr("settings.expandable-folders.hint")
  );
  auto orderLabel = ui::label({.fontSize = Style::fontSizeCaption, .maxWidth = 180.0F});
  auto* orderText = orderLabel.get();
  addRow<luciole::DetailsColumnOrder>(
      P::ColumnOrder, i18n::tr("settings.column-order.label"),
      [orderText](const auto& order) {
        orderText->setText(
            order == luciole::kDefaultDetailsColumnOrder ? i18n::tr("settings.order.default")
                                                         : i18n::tr("settings.order.custom")
        );
      },
      std::move(orderLabel), i18n::tr("settings.column-order.hint")
  );
  card(i18n::tr("settings.card.visible-columns"));
  addBool(P::ShowTypeColumn, i18n::tr("common.type"));
  addBool(P::ShowSizeColumn, i18n::tr("common.size"));
  addBool(P::ShowModifiedColumn, i18n::tr("common.modified"));
  addBool(P::ShowAccessedColumn, i18n::tr("common.accessed"));
  addBool(P::ShowCreatedColumn, i18n::tr("common.created"));
  addBool(P::ShowOwnerColumn, i18n::tr("common.owner"));
  addBool(P::ShowGroupColumn, i18n::tr("common.group"));
  addBool(P::ShowPermissionsColumn, i18n::tr("common.permissions"));
  addBool(P::ShowLocationColumn, i18n::tr("common.location"));
  addBool(P::ShowItemsColumn, i18n::tr("common.items"));
  card(i18n::tr("settings.card.column-widths"));
  addNumber(P::NameColumnWidth, i18n::tr("settings.column-widths.name"), widths(160, 16384, true));
  addNumber(P::TypeColumnWidth, i18n::tr("common.type"), widths(64, 2048));
  addNumber(P::SizeColumnWidth, i18n::tr("common.size"), widths(64, 2048));
  addNumber(P::ModifiedColumnWidth, i18n::tr("common.modified"), widths(64, 2048));
  addNumber(P::AccessedColumnWidth, i18n::tr("common.accessed"), widths(64, 2048));
  addNumber(P::CreatedColumnWidth, i18n::tr("common.created"), widths(64, 2048));
  addNumber(P::OwnerColumnWidth, i18n::tr("common.owner"), widths(64, 2048));
  addNumber(P::GroupColumnWidth, i18n::tr("common.group"), widths(64, 2048));
  addNumber(P::PermissionsColumnWidth, i18n::tr("common.permissions"), widths(64, 2048));
  addNumber(P::LocationColumnWidth, i18n::tr("common.location"), widths(64, 2048));
  addNumber(P::ItemsColumnWidth, i18n::tr("common.items"), widths(64, 2048));
}

void SettingsDialog::addFilePickerPage() {
  section(i18n::tr("settings.section.file-picker"), "folder-search");
  card(i18n::tr("settings.card.opening"));
  addChoice(
      P::ChooserStartFolder, i18n::tr("settings.start-folder.label"),
      {{i18n::tr("settings.start-folder.home"), luciole::ChooserStartFolder::Home},
       {i18n::tr("settings.start-folder.last-used"), luciole::ChooserStartFolder::Last}},
      i18n::tr("settings.start-folder.hint")
  );
  addBool(
      P::ChooserShowPreview, i18n::tr("settings.show-preview.label"), i18n::tr("settings.show-preview.picker-hint")
  );
  card(i18n::tr("settings.view-mode.label"));
  addChoice(
      P::ChooserViewMode, i18n::tr("settings.view-mode.label"),
      {{i18n::tr("settings.view-mode.grid"), luciole::ViewMode::Grid},
       {i18n::tr("settings.view-mode.list"), luciole::ViewMode::List},
       {i18n::tr("settings.view-mode.columns"), luciole::ViewMode::Miller}},
      i18n::tr("settings.view-mode.picker-hint")
  );
  addNumber(
      P::ChooserGridIconSize, i18n::tr("settings.picker-icon-size.label"),
      {luciole::kGridIconSizes.begin(), luciole::kGridIconSizes.end()}, "px", i18n::tr("settings.picker-icon-size.hint")
  );
  addBool(P::ChooserShowHidden, i18n::tr("settings.show-hidden.label"), i18n::tr("settings.show-hidden.picker-hint"));
  card(i18n::tr("settings.card.sorting"));
  addChoice(P::ChooserSortBy, i18n::tr("settings.sort-by.label"), sortFields(), i18n::tr("settings.picker-sort.hint"));
  addBool(
      P::ChooserSortDescending, i18n::tr("settings.sort-descending.label"), i18n::tr("settings.sort-descending.hint")
  );
  addBool(
      P::ChooserDirectoriesFirst, i18n::tr("settings.folders-first.label"), i18n::tr("settings.folders-first.hint")
  );
  addBool(P::ChooserHiddenLast, i18n::tr("settings.hidden-last.label"), i18n::tr("settings.hidden-last.hint"));
}

void SettingsDialog::section(const std::string& title, const std::string& glyph) {
  const auto index = m_pages.size();
  Button* button = nullptr;
  m_navigationScroll->content()->addChild(
      ui::button(
          {.out = &button,
           .text = title,
           .glyph = glyph,
           .controlHeight = luciole::kSideListRowHeight,
           .contentAlign = ButtonContentAlign::Start,
           .variant = ButtonVariant::Ghost,
           .paddingH = luciole::kSideListRowPaddingH,
           .gap = luciole::kSideListRowGap,
           .onClick = [this, index] { selectPage(index); }}
      )
  );
  m_navButtons.push_back(button);
  m_pageTitles.push_back(title);
  auto page = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm});
  // Only search results show page headings; the dialog title names the selected page.
  auto heading = ui::row(
      {.align = FlexAlign::Center, .gap = Style::spaceSm, .visible = false, .participatesInLayout = false},
      ui::glyph({.glyph = glyph, .glyphSize = Style::fontSizeTitle, .color = colorSpecFromRole(ColorRole::Primary)}),
      ui::label(
          {.text = title,
           .fontSize = Style::fontSizeTitle,
           .fontWeight = FontWeight::Bold,
           .color = colorSpecFromRole(ColorRole::Primary)}
      )
  );
  m_pageHeadings.push_back(heading.get());
  page->addChild(std::move(heading));
  m_section = nullptr;
  m_pages.push_back(page.get());
  m_body->content()->addChild(std::move(page));
}
void SettingsDialog::card(const std::string& title) {
  auto card = luciole::card(title, &m_section);
  m_section->setGap(Style::spaceSm);
  m_currentCard = card.get();
  m_currentCardTitle = title;
  m_cards.push_back(m_currentCard);
  m_cardPages.push_back(m_pages.size() - 1);
  m_pages.back()->addChild(std::move(card));
}
void SettingsDialog::selectPage(std::size_t selected) {
  clearSearch();
  m_selectedPage = selected;
  disarmReset();
  m_title->setText(i18n::tr("settings.dialog.title", "page", m_pageTitles[selected]));
  for (std::size_t index = 0; index < m_pages.size(); ++index) {
    m_pages[index]->setVisible(index == selected);
    m_pages[index]->setParticipatesInLayout(index == selected);
    m_navButtons[index]->setSelected(index == selected);
  }
  m_body->requestScrollToOffset(0);
  m_navigationScroll->requestScrollIntoView(m_navButtons[selected]);
}
void SettingsDialog::setCompact(bool compact) {
  const float width = compact ? 152.0F : 192.0F;
  m_navigation->setMinWidth(width);
  m_navigation->setMaxWidth(width);
  m_search->setSize(width, Style::controlHeight);
}
Node* SettingsDialog::navigation() const { return m_navigation; }
InputArea* SettingsDialog::searchArea() const { return m_search->inputArea(); }
void SettingsDialog::addSearchRow(Node* row, const std::string& title, const std::string& subtitle) {
  m_searchRows.push_back(
      {.node = row,
       .card = m_currentCard,
       .text = StringUtils::normalizeForSearch(
           std::format("{} {} {} {}", m_pageTitles.back(), m_currentCardTitle, title, subtitle)
       )}
  );
}
void SettingsDialog::applySearch(const std::string& text) {
  auto query = StringUtils::normalizeForSearch(StringUtils::trim(text));
  if (query.empty()) {
    selectPage(m_selectedPage);
    return;
  }
  m_query = std::move(query);
  for (auto* card : m_cards) {
    showNode(card, false);
  }
  bool matched = false;
  for (const auto& row : m_searchRows) {
    const bool match = row.text.contains(m_query);
    showNode(row.node, match);
    if (match) {
      showNode(row.card, true);
      matched = true;
    }
  }
  for (std::size_t page = 0; page < m_pages.size(); ++page) {
    bool any = false;
    for (std::size_t index = 0; index < m_cards.size(); ++index) {
      any = any || (m_cardPages[index] == page && m_cards[index]->visible());
    }
    showNode(m_pages[page], any);
    showNode(m_pageHeadings[page], true);
    m_navButtons[page]->setSelected(false);
  }
  showNode(m_keybindScopeBar, false);
  for (auto* scopePage : m_keybindScopePages) {
    // Each scope page holds only its card; an empty page would still add a gap.
    showNode(scopePage, scopePage->children().front()->visible());
  }
  showNode(m_noResults, !matched);
  m_title->setText(i18n::tr("settings.search.title"));
  disarmReset();
  m_body->requestScrollToOffset(0);
}
void SettingsDialog::clearSearch() {
  if (m_query.empty()) {
    return;
  }
  m_query.clear();
  m_search->setValue({});
  for (const auto& row : m_searchRows) {
    showNode(row.node, true);
  }
  for (auto* card : m_cards) {
    showNode(card, true);
  }
  for (auto* heading : m_pageHeadings) {
    showNode(heading, false);
  }
  showNode(m_noResults, false);
  showNode(m_keybindScopeBar, true);
  selectKeybindScope(m_keybindScope);
}
template <class T>
void SettingsDialog::addRow(
    luciole::PreferenceKey<T> key, const std::string& title, std::function<void(const T&)> show,
    std::unique_ptr<Node> control, const std::string& subtitle
) {
  auto copy = rowCopy(title, subtitle);
  auto row = ui::row(
      {.align = FlexAlign::Center,
       .gap = 8.0F,
       .paddingV = kRowPaddingV,
       // Subtitle-less rows (visible columns) stay compact.
       .minHeight = subtitle.empty() ? 0.0F : Style::controlHeight},
      std::move(copy), std::move(control)
  );
  addSearchRow(row.get(), title, subtitle);
  m_section->addChild(std::move(row));
  m_rows[key.id()] = [this, key, show = std::move(show)] { show(luciole::preferenceValue(m_current, key)); };
}

template <class T>
Select* SettingsDialog::addChoice(
    luciole::PreferenceKey<T> key, const std::string& title, const Choices<T>& choices, const std::string& subtitle
) {
  auto control = std::make_unique<Select>();
  auto* select = control.get();
  std::vector<std::string> options;
  options.reserve(choices.size());
  for (const auto& choice : choices) {
    options.push_back(choice.first);
  }
  select->setOptions(std::move(options));
  select->setMinWidth(180.0F);
  select->setMaxWidth(180.0F);
  select->setFontSize(Style::fontSizeCaption);
  select->setOnSelectionChanged([this, key, choices](std::size_t index, std::string_view) {
    send(key, std::optional<T>(choices[index].second));
  });
  const auto show = [select, choices](const T& value) {
    const auto found = std::ranges::find(choices, value, &Choices<T>::value_type::second);
    select->setSelectedIndexSilently(static_cast<std::size_t>(found - choices.begin()));
  };
  addRow<T>(key, title, show, std::move(control), subtitle);
  return select;
}

void SettingsDialog::addToolbar() {
  using P = luciole::BrowserPreference;
  card(i18n::tr("settings.card.toolbar"));
  addBool(P::ShowSidebarButton, i18n::tr("settings.sidebar-button.label"), i18n::tr("settings.sidebar-button.hint"));
  addBool(P::ShowParentButton, i18n::tr("settings.parent-button.label"), i18n::tr("settings.parent-button.hint"));
  addBool(
      P::ShowNewFolderButton, i18n::tr("settings.new-folder-button.label"), i18n::tr("settings.new-folder-button.hint")
  );
  addBool(P::ShowSortButton, i18n::tr("settings.sort-button.label"), i18n::tr("settings.sort-button.hint"));
  addBool(P::ShowViewSwitch, i18n::tr("settings.view-switch.label"), i18n::tr("settings.view-switch.hint"));
  addChoice(
      P::OperationsButton, i18n::tr("settings.operations-button.label"),
      {{i18n::tr("settings.option.always"), luciole::OperationsButton::Always},
       {i18n::tr("settings.operations-button.while-busy"), luciole::OperationsButton::Busy},
       {i18n::tr("settings.option.never"), luciole::OperationsButton::Never}},
      i18n::tr("settings.operations-button.hint")
  );
  auto orderLabel = ui::label({.fontSize = Style::fontSizeCaption, .maxWidth = 180.0F});
  auto* orderText = orderLabel.get();
  addRow<luciole::ToolbarOrder>(
      P::ToolbarOrder, i18n::tr("settings.toolbar-order.label"),
      [orderText](const auto& order) {
        orderText->setText(
            order == luciole::kDefaultToolbarOrder ? i18n::tr("settings.order.default")
                                                   : i18n::tr("settings.order.custom")
        );
      },
      std::move(orderLabel), i18n::tr("settings.toolbar-order.hint")
  );
}

void SettingsDialog::addTerminal() {
  auto control = std::make_unique<Input>();
  auto* input = control.get();
  input->setMinLayoutWidth(180.0F);
  input->setSize(180.0F, Style::controlHeight);
  input->setPlaceholder(i18n::tr("settings.option.automatic"));
  const auto commit = [this, input] {
    const auto value = input->value();
    if (value != m_current.terminalCommand) {
      send(P::TerminalCommand, std::optional(value));
    }
  };
  input->setOnSubmit([commit](const std::string&) { commit(); });
  input->setOnFocusLoss(commit);
  addRow<std::string>(
      P::TerminalCommand, i18n::tr("settings.terminal-command.label"),
      [input](const std::string& value) {
        if (!input->inputArea()->focused()) {
          input->setValue(value);
        }
      },
      std::move(control), i18n::tr("settings.terminal-command.hint")
  );
}

void SettingsDialog::addKeybinds() {
  Flex* page = m_pages.back();
  std::vector<ui::SegmentedOption> scopes;
  scopes.reserve(luciole::kKeybindScopes.size());
  for (const auto scope : luciole::kKeybindScopes) {
    scopes.push_back({.label = std::string(keybindScopeTitle(scope)), .glyph = {}, .tooltip = {}});
  }
  page->addChild(
      ui::row(
          {.out = &m_keybindScopeBar, .justify = FlexJustify::Center},
          ui::segmented({.options = std::move(scopes), .selectedIndex = 0, .onChange = [this](std::size_t index) {
                           selectKeybindScope(index);
                         }})
      )
  );

  m_keybindBlocks.reserve(luciole::kKeybindCommandCount);
  for (const auto scope : luciole::kKeybindScopes) {
    auto scopePage = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceMd});
    Flex* scopePointer = scopePage.get();
    page->addChild(std::move(scopePage));
    m_keybindScopePages.push_back(scopePointer);
    m_section = nullptr;
    auto scopeCard = luciole::card(std::string(keybindScopeTitle(scope)), &m_section);
    m_section->setGap(Style::spaceMd);
    m_currentCard = scopeCard.get();
    m_currentCardTitle = keybindScopeTitle(scope);
    m_cards.push_back(m_currentCard);
    m_cardPages.push_back(m_pages.size() - 1);
    scopePointer->addChild(std::move(scopeCard));

    for (const auto command : luciole::keybindCommands(scope)) {
      const std::size_t blockIndex = m_keybindBlocks.size();
      auto slots = ui::column(
          {.align = FlexAlign::Start, .gap = 2.0F, .minWidth = 220.0F + Style::spaceXs + Style::controlHeightSm}
      );
      KeybindBlock entry{.command = command, .slots = {}};
      entry.slots.reserve(luciole::kMaxKeybindChords);
      for (std::size_t slot = 0; slot < luciole::kMaxKeybindChords; ++slot) {
        KeybindRecorder* recorder = nullptr;
        Button* remove = nullptr;
        auto row = ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceXs},
            ui::keybindRecorder(
                {.out = &recorder,
                 .scale = 1.0F,
                 .unsetPlaceholder = i18n::tr("settings.keybind.unset-placeholder"),
                 .recordingPlaceholder = i18n::tr("settings.keybind.recording-placeholder"),
                 .modifierPolicy = keybindModifierPolicy(command),
                 .onCommit =
                     [this, blockIndex, slot, command](KeyChord chord) {
                       auto& target = m_keybindBlocks[blockIndex].slots[slot];
                       const auto keybindChord = toKeybindChord(chord);
                       std::optional<luciole::KeybindChord> original;
                       if (slot < m_current.keybinds.chords(command).size()) {
                         original = m_current.keybinds.chords(command)[slot];
                       }
                       if (const auto conflict =
                               luciole::keybindConflict(m_current.keybinds, command, slot, keybindChord)) {
                         target.recorder->setChord(fromKeybindChord(original));
                         m_pendingStatus = i18n::tr(
                             "settings.keybind.conflict", "shortcut", luciole::keybindChordLabel(keybindChord),
                             "command", luciole::keybindCommandLabel(*conflict)
                         );
                         m_pendingStatusError = true;
                         setStatus(m_pendingStatus, true);
                         return;
                       }
                       m_pendingStatus.clear();
                       m_pendingStatusError = false;
                       auto next = m_current.keybinds;
                       luciole::setKeybindChord(next, command, slot, keybindChord);
                       if (!luciole::keybindConfigValid(next)) {
                         target.recorder->setChord(fromKeybindChord(original));
                         m_pendingStatus = keybindRejectionMessage(KeybindRejection::Printable);
                         m_pendingStatusError = true;
                         setStatus(m_pendingStatus, true);
                         return;
                       }
                       if (const auto other = crossScopeConflict(m_current.keybinds, command, keybindChord)) {
                         m_pendingStatus = i18n::tr(
                             "settings.keybind.conflict-other-scope", "shortcut",
                             luciole::keybindChordLabel(keybindChord), "command", luciole::keybindCommandLabel(*other)
                         );
                         setStatus(m_pendingStatus, false);
                       }
                       send(P::Keybinds, std::optional(next));
                     },
                 .onReject =
                     [this](KeybindRejection reason) {
                       m_pendingStatus = keybindRejectionMessage(reason);
                       m_pendingStatusError = true;
                       setStatus(m_pendingStatus, true);
                     }}
            ),
            ui::button(
                {.out = &remove,
                 .glyph = "close",
                 .glyphSize = Style::fontSizeCaption,
                 .controlHeight = Style::controlHeightSm,
                 .variant = ButtonVariant::Ghost,
                 .tooltip = i18n::tr("settings.keybind.clear-tooltip"),
                 .minWidth = Style::controlHeightSm,
                 .onClick = [this, command, slot] {
                   m_pendingStatus.clear();
                   m_pendingStatusError = false;
                   auto next = m_current.keybinds;
                   luciole::setKeybindChord(next, command, slot, std::nullopt);
                   send(P::Keybinds, std::optional(next));
                 }}
            )
        );
        auto* rowPointer = row.get();
        slots->addChild(std::move(row));
        entry.slots.push_back({.recorder = recorder, .remove = remove, .row = rowPointer});
      }
      auto block = ui::row(
          {.align = FlexAlign::Start,
           .justify = FlexJustify::SpaceBetween,
           .gap = Style::spaceMd,
           .paddingV = kRowPaddingV},
          ui::label(
              {.text = std::string(luciole::keybindCommandLabel(command)),
               .fontSize = Style::fontSizeBody,
               .fontWeight = FontWeight::SemiBold,
               .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
               .minWidth = 200.0F,
               .maxLines = 1,
               .ellipsize = TextEllipsize::End}
          ),
          std::move(slots)
      );
      addSearchRow(block.get(), std::string(luciole::keybindCommandLabel(command)), {});
      m_section->addChild(std::move(block));
      m_keybindBlocks.push_back(std::move(entry));
    }
  }
  m_rows[P::Keybinds.id()] = [this] { syncKeybinds(); };
  selectKeybindScope(0);
  syncKeybinds();
}

void SettingsDialog::syncKeybinds() {
  for (auto& block : m_keybindBlocks) {
    const auto& chords = m_current.keybinds.chords(block.command);
    std::size_t count = 0;
    while (count < chords.size() && chords[count]) {
      ++count;
    }
    for (std::size_t slot = 0; slot < block.slots.size(); ++slot) {
      auto& widgets = block.slots[slot];
      const bool used = slot < count;
      const bool shown = used || slot == count;
      widgets.row->setVisible(shown);
      widgets.row->setParticipatesInLayout(shown);
      widgets.remove->setVisible(used);
      std::optional<KeyChord> chord;
      if (used) {
        chord = fromKeybindChord(chords[slot]);
      }
      widgets.recorder->setChord(chord);
      widgets.recorder->setEnabled(shown);
    }
  }
}

void SettingsDialog::selectKeybindScope(std::size_t selected) {
  m_keybindScope = selected;
  for (std::size_t index = 0; index < m_keybindScopePages.size(); ++index) {
    const bool active = index == selected;
    m_keybindScopePages[index]->setVisible(active);
    m_keybindScopePages[index]->setParticipatesInLayout(active);
  }
  m_body->requestScrollToOffset(0);
}

void SettingsDialog::addBool(luciole::PreferenceKey<bool> key, const std::string& title, const std::string& subtitle) {
  Toggle* control = nullptr;
  auto row = ui::row(
      {.justify = FlexJustify::End, .width = 180.0F},
      ui::toggle({.out = &control, .onChange = [this, key](bool value) { send(key, std::optional(value)); }})
  );
  addRow<bool>(key, title, [control](bool value) { control->setCheckedImmediate(value); }, std::move(row), subtitle);
}

void SettingsDialog::addNumber(
    luciole::PreferenceKey<int> key, const std::string& title, const std::vector<int>& values, std::string suffix,
    const std::string& subtitle
) {
  auto control = std::make_unique<Stepper>();
  auto* stepper = control.get();
  stepper->setMinWidth(180.0F);
  stepper->setMaxWidth(180.0F);
  stepper->setRange(values.front(), values.back());
  stepper->setStep(16);
  stepper->setValueSuffix(std::move(suffix));
  stepper->setOnValueChanged([this, key, stepper, values](int value) {
    const int previous = luciole::preferenceValue(m_current, key);
    if (key == P::GridIconSize && !std::ranges::contains(values, value)) {
      const auto next =
          value > previous ? std::ranges::upper_bound(values, value) : std::ranges::lower_bound(values, value);
      stepper->setValue(
          value > previous ? (next == values.end() ? values.back() : *next)
                           : (next == values.begin() ? values.front() : *std::prev(next))
      );
    } else if (key == P::NameColumnWidth && value > 0 && value < 160) {
      stepper->setValue(value > previous ? 160 : 0);
    }
  });
  stepper->setOnValueCommitted([this, key](int value) { send(key, std::optional(value)); });
  const auto show = [stepper](int value) {
    if (stepper->value() != value || !stepper->valueField()->inputArea()->focused()) {
      stepper->setValue(value);
    }
  };
  addRow<int>(key, title, show, std::move(control), subtitle);
}

void SettingsDialog::addFraction(
    luciole::PreferenceKey<double> key, const std::string& title, double maximum, double step,
    const std::string& subtitle, std::function<void(double)> onPreview
) {
  Label* percent = nullptr;
  auto slider = std::make_unique<Slider>();
  auto* control = slider.get();
  control->setRange(0.0, maximum);
  control->setStep(step);
  control->setFlexGrow(1.0F);
  const auto showPercent = [](Label* label, double value) {
    label->setText(std::format("{}%", std::lround(value * 100)));
  };
  auto row = ui::row(
      {.align = FlexAlign::Center, .gap = Style::spaceSm, .width = 180.0F}, std::move(slider),
      ui::label({.out = &percent, .fontSize = Style::fontSizeCaption, .minWidth = 36.0F})
  );
  control->setOnValueChanged([percent, showPercent, onPreview = std::move(onPreview)](double value) {
    showPercent(percent, value);
    if (onPreview) {
      onPreview(value);
    }
  });
  // Whole percents, so a snapped 0.6000000000000001 matches an inherited 0.6.
  control->setOnDragEnd([this, key, control] {
    send(key, std::optional(std::round(control->value() * 100.0) / 100.0));
  });
  const auto show = [control, percent, showPercent](double value) {
    if (!control->dragging()) {
      control->setValue(value);
      showPercent(percent, value);
    }
  };
  addRow<double>(key, title, show, std::move(row), subtitle);
}

template <class T> void SettingsDialog::send(luciole::PreferenceKey<T> key, std::optional<T> value) {
  // Choosing the inherited value stores no override.
  if (value && *value == luciole::preferenceValue(m_inherited, key)) {
    value.reset();
  }
  luciole::preferenceValue(m_current, key) = value.value_or(luciole::preferenceValue(m_inherited, key));
  m_rows.at(key.id())();
  setStatus(i18n::tr("common.saving"), false);
  m_change(value ? luciole::OverrideEdit(key, *value) : luciole::OverrideEdit(key, std::nullopt));
}
void SettingsDialog::sync(
    const luciole::BrowserSettings& settings, const luciole::BrowserSettings& inherited, bool busy,
    const std::string& error, bool clearingThumbnails
) {
  m_clearThumbnails->setEnabled(!clearingThumbnails);
  m_clearThumbnails->setText(
      clearingThumbnails ? i18n::tr("settings.cache-clear.busy") : i18n::tr("settings.cache-clear.button")
  );
  m_current = settings;
  m_inherited = inherited;
  for (const auto& [id, show] : m_rows) {
    show();
  }
  const bool transient = !error.empty() || clearingThumbnails || busy;
  const std::string text = !error.empty() ? error
      : clearingThumbnails                ? i18n::tr("settings.cache-clear.busy-status")
      : busy                              ? i18n::tr("common.saving")
                                          : m_pendingStatus;
  setStatus(text, !error.empty() || (!transient && m_pendingStatusError));
}
void SettingsDialog::setStatus(const std::string& text, bool error) {
  // One line in the header: the tooltip shows an ellipsized error in full.
  m_status->setText(text);
  m_status->setTooltip(text);
  m_status->setColor(colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurfaceVariant));
}
void SettingsDialog::onResetClicked() {
  if (!m_resetArmed) {
    m_resetArmed = true;
    m_reset->setText(i18n::tr("settings.reset.confirm"));
    m_reset->setVariant(ButtonVariant::Destructive);
    return;
  }
  disarmReset();
  m_resetAll();
}
void SettingsDialog::disarmReset() {
  if (!std::exchange(m_resetArmed, false)) {
    return;
  }
  m_reset->setText(i18n::tr("settings.reset.label"));
  m_reset->setVariant(ButtonVariant::Default);
}
void SettingsDialog::reveal(const Node* node) {
  m_navigationScroll->requestScrollIntoView(node);
  m_body->requestScrollIntoView(node);
}
