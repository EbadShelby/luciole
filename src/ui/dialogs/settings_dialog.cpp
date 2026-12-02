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
      return i18n::tr("ui.settings-dialog.super-shortcuts-are-reserved-by-compositor");
    case KeybindRejection::Modifier:
      return i18n::tr("ui.settings-dialog.this-shortcut-does-not-accept-modifiers");
    case KeybindRejection::Printable:
      return i18n::tr("ui.settings-dialog.printable-keys-need-ctrl-alt-or");
    }
    return i18n::tr("ui.settings-dialog.this-shortcut-cannot-be-used");
  }
  std::string keybindScopeTitle(luciole::KeybindScope scope) {
    switch (scope) {
    case luciole::KeybindScope::Controls:
      return i18n::tr("ui.settings-dialog.controls");
    case luciole::KeybindScope::FileBrowser:
      return i18n::tr("ui.settings-dialog.file-browser");
    case luciole::KeybindScope::TabsAndWindows:
      return i18n::tr("ui.settings-dialog.tabs-and-windows");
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
           .text = i18n::tr("ui.settings-dialog.reset-all-settings"),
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
           .placeholder = i18n::tr("ui.settings-dialog.search-settings"),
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
           .text = i18n::tr("ui.settings-dialog.no-settings-match-your-search"),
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
  section(i18n::tr("ui.settings-dialog.thumbnails"), "photo");
  card(i18n::tr("ui.settings-dialog.generation"));
  addChoice(
      P::ThumbnailPolicy, i18n::tr("ui.settings-dialog.show-thumbnails"),
      {{i18n::tr("ui.settings-dialog.never"), luciole::ThumbnailPolicy::Never},
       {i18n::tr("ui.settings-dialog.local-files"), luciole::ThumbnailPolicy::Local},
       {i18n::tr("ui.settings-dialog.all-locations"), luciole::ThumbnailPolicy::All}},
      i18n::tr("ui.settings-dialog.all-locations-can-generate-thumbnails-on")
  );
  addNumber(
      P::ThumbnailMaxFileMib, i18n::tr("ui.settings-dialog.thumbnail-source-size-limit"), {1, 1024}, "MiB",
      i18n::tr("ui.settings-dialog.larger-files-get-no-thumbnail-video")
  );
  card(i18n::tr("ui.settings-dialog.cache"));
  addNumber(
      P::ThumbnailCacheMib, i18n::tr("ui.settings-dialog.disk-cache-limit"), {16, 8192}, "MiB",
      i18n::tr("ui.settings-dialog.bounds-shared-cache-oldest-thumbnails-go")
  );
  const std::string cachedTitle = i18n::tr("ui.settings-dialog.cached-thumbnails");
  const std::string cachedSubtitle = i18n::tr("ui.settings-dialog.thumbnails-are-made-again-when-needed");
  auto cachedRow = ui::row(
      {.align = FlexAlign::Center, .gap = 8.0F, .paddingV = kRowPaddingV, .minHeight = Style::controlHeight},
      rowCopy(cachedTitle, cachedSubtitle),
      ui::button(
          {.out = &m_clearThumbnails,
           .text = i18n::tr("ui.settings-dialog.clear-cache"),
           .variant = ButtonVariant::Default,
           .minWidth = 180.0F,
           .maxWidth = 180.0F,
           .onClick = std::move(clearThumbnails)}
      )
  );
  addSearchRow(cachedRow.get(), cachedTitle, cachedSubtitle);
  m_section->addChild(std::move(cachedRow));
  addFilePickerPage();
  section(i18n::tr("ui.settings-dialog.keybinds"), "keyboard");
  addKeybinds();
  selectPage(0);
}

void SettingsDialog::addGeneralPage() {
  section(i18n::tr("ui.settings-dialog.general"), "adjustments-horizontal");
  card(i18n::tr("ui.settings-dialog.opening-and-typing"));
  addChoice(
      P::ActivationMode, i18n::tr("ui.settings-dialog.open-items"),
      {{i18n::tr("ui.settings-dialog.single-click"), luciole::ActivationMode::SingleClick},
       {i18n::tr("ui.settings-dialog.double-click"), luciole::ActivationMode::DoubleClick}},
      i18n::tr("ui.settings-dialog.how-click-opens-files-and-folders")
  );
  addChoice(
      P::TypingMode, i18n::tr("ui.settings-dialog.when-typing"),
      {{i18n::tr("ui.settings-dialog.search-subfolders"), luciole::TypingMode::Search},
       {i18n::tr("ui.settings-dialog.filter-current-folder"), luciole::TypingMode::Filter},
       {i18n::tr("ui.settings-dialog.select-names"), luciole::TypingMode::Typeahead}},
      i18n::tr("ui.settings-dialog.what-typing-in-folder-does")
  );
  addChoice(
      P::DropAction, i18n::tr("ui.settings-dialog.when-dropping-files"),
      {{i18n::tr("ui.settings-dialog.ask-what-to-do"), luciole::DropAction::Menu},
       {i18n::tr("ui.settings-dialog.copy-here"), luciole::DropAction::Copy},
       {i18n::tr("ui.settings-dialog.move-here"), luciole::DropAction::Move}},
      i18n::tr("ui.settings-dialog.without-modifier-key")
  );
  addBool(
      P::AlwaysShowFullPath, i18n::tr("ui.settings-dialog.always-show-full-path"),
      i18n::tr("ui.settings-dialog.use-editable-path-in-location-bar")
  );
  addBool(
      P::SingleClickLocationEdit, i18n::tr("ui.settings-dialog.single-click-location-bar-to-edit"),
      i18n::tr("ui.settings-dialog.with-breadcrumbs-shown-click-current-folder")
  );
  addBool(
      P::BrowseArchives, i18n::tr("ui.settings-dialog.browse-archives-in-luciole"),
      i18n::tr("ui.settings-dialog.otherwise-open-uses-default-application-browse")
  );
  card(i18n::tr("ui.settings-dialog.tabs-and-windows"));
  addBool(
      P::SwitchToNewTab, i18n::tr("ui.settings-dialog.switch-to-new-folder-tabs"),
      i18n::tr("ui.settings-dialog.otherwise-keep-browsing-current-tab")
  );
  addBool(
      P::RestoreLastWindow, i18n::tr("ui.settings-dialog.restore-tabs-from-last-closed-window"),
      i18n::tr("ui.settings-dialog.reopens-them-once-in-next-new")
  );
  addBool(
      P::SingleWindow, i18n::tr("ui.settings-dialog.single-window"),
      i18n::tr("ui.settings-dialog.launches-and-show-items-requests-open")
  );
  card(i18n::tr("ui.settings-dialog.deletion-and-drives"));
  addBool(
      P::ConfirmPermanentDeletion, i18n::tr("ui.settings-dialog.confirm-permanent-deletion"),
      i18n::tr("ui.settings-dialog.ask-before-deleting-without-trash-empty")
  );
  addBool(
      P::ShowPermanentDeletion, i18n::tr("ui.settings-dialog.show-delete-permanently-in-context-menus"),
      i18n::tr("ui.settings-dialog.shift-delete-works-either-way")
  );
  addBool(
      P::ConfirmDriveRemoval, i18n::tr("ui.settings-dialog.confirm-drive-removal"),
      i18n::tr("ui.settings-dialog.ask-before-safely-removing-ejecting-or")
  );
  card(i18n::tr("ui.settings-dialog.terminal"));
  addTerminal();
}

void SettingsDialog::addAppearancePage(bool compositorSupportsSSD) {
  section(i18n::tr("ui.settings-dialog.appearance"), "paint");
  card(i18n::tr("ui.settings-dialog.theme"));
  addChoice(
      P::ColorScheme, i18n::tr("ui.settings-dialog.color-scheme"),
      {{i18n::tr("ui.settings-dialog.automatic"), luciole::ColorScheme::Auto},
       {i18n::tr("ui.settings-dialog.dark"), luciole::ColorScheme::Dark},
       {i18n::tr("ui.settings-dialog.light"), luciole::ColorScheme::Light}},
      i18n::tr("ui.settings-dialog.automatic-follows-noctalias-theme-mode")
  );
  addFraction(
      P::BackgroundOpacity, i18n::tr("ui.settings-dialog.background-opacity"), 1.0, 0.01,
      i18n::tr("ui.settings-dialog.menus-and-dialogs-stay-opaque")
  );
  addFraction(
      P::CornerRadiusScale, i18n::tr("ui.settings-dialog.corner-roundness"), 2.0, 0.05,
      i18n::tr("ui.settings-dialog.scales-every-rounded-corner"),
      [](double value) { Style::setCornerRadiusScale(static_cast<float>(value)); }
  );
  addBool(
      P::ReduceAnimations, i18n::tr("ui.settings-dialog.reduce-animations"),
      i18n::tr("ui.settings-dialog.skip-fades-smooth-scrolling-and-drawer")
  );
  card(i18n::tr("ui.settings-dialog.window"));
  if (compositorSupportsSSD) {
    addBool(
        P::UseSSD, i18n::tr("ui.settings-dialog.use-system-title-bar-and-borders"),
        i18n::tr("ui.settings-dialog.let-compositor-draw-window-frame")
    );
  }
  addBool(
      P::ShowFolderInTitle, i18n::tr("ui.settings-dialog.show-folder-in-window-title"),
      i18n::tr("ui.settings-dialog.taskbars-and-window-lists-show-folder")
  );
  addBool(
      P::AlwaysShowTabBar, i18n::tr("ui.settings-dialog.always-show-tab-bar"),
      i18n::tr("ui.settings-dialog.even-with-single-tab")
  );
  addBool(
      P::CenterTabs, i18n::tr("ui.settings-dialog.center-tabs"),
      i18n::tr("ui.settings-dialog.group-tabs-in-middle-of-tab")
  );
  addBool(
      P::AlwaysShowStatusBar, i18n::tr("ui.settings-dialog.always-show-status-bar"),
      i18n::tr("ui.settings-dialog.item-count-and-free-space-even")
  );
  addBool(
      P::ShowCloseButtons, i18n::tr("ui.settings-dialog.show-close-buttons"),
      i18n::tr("ui.settings-dialog.on-tabs-dialogs-panes-and-preview")
  );
  card(i18n::tr("ui.settings-dialog.context-menus"));
  addBool(
      P::CompactMenus, i18n::tr("ui.settings-dialog.compact-context-menus"),
      i18n::tr("ui.settings-dialog.shorter-rows-without-smaller-text")
  );
  addBool(
      P::ContextMenuIcons, i18n::tr("ui.settings-dialog.icons-in-context-menus"),
      i18n::tr("ui.settings-dialog.action-icons-at-start-of-each")
  );
  addToolbar();
  card(i18n::tr("ui.settings-dialog.sidebar"));
  addBool(
      P::ShowSidebar, i18n::tr("ui.settings-dialog.show-sidebar"),
      i18n::tr("ui.settings-dialog.docked-in-wide-windows-narrow-windows")
  );
  addBool(
      P::SidebarTree, i18n::tr("ui.settings-dialog.show-folder-tree"),
      i18n::tr("ui.settings-dialog.browse-folders-as-expandable-tree")
  );
  addBool(
      P::ShowDrives, i18n::tr("ui.settings-dialog.show-drives"),
      i18n::tr("ui.settings-dialog.drives-removable-devices-and-network-shares")
  );
  addBool(
      P::ShowNetwork, i18n::tr("ui.settings-dialog.show-network"),
      i18n::tr("ui.settings-dialog.entry-for-browsing-network-locations")
  );
  addBool(
      P::ShowRecent, i18n::tr("ui.settings-dialog.show-recent"),
      i18n::tr("ui.settings-dialog.files-you-used-last-in-any")
  );
  addBool(
      P::RememberRecent, i18n::tr("ui.settings-dialog.remember-opened-files"),
      i18n::tr("ui.settings-dialog.add-files-opened-or-picked-here")
  );
  addNumber(
      P::SidebarWidth, i18n::tr("ui.settings-dialog.sidebar-width"),
      widths(luciole::kMinSidebarWidth, luciole::kMaxSidebarWidth), "px",
      i18n::tr("ui.settings-dialog.width-of-docked-sidebar")
  );
  card(i18n::tr("ui.settings-dialog.preview"));
  addBool(
      P::ShowPreview, i18n::tr("ui.settings-dialog.show-preview"),
      i18n::tr("ui.settings-dialog.side-preview-of-selection-when-space")
  );
  addNumber(
      P::PreviewWidth, i18n::tr("ui.settings-dialog.preview-width"), widths(208, 800), "px",
      i18n::tr("ui.settings-dialog.width-of-side-preview")
  );
}

void SettingsDialog::addViewsPage() {
  section(i18n::tr("ui.settings-dialog.views"), "layout-grid");
  card(i18n::tr("ui.settings-dialog.view"));
  addChoice(
      P::ViewMode, i18n::tr("ui.settings-dialog.view"),
      {{i18n::tr("ui.settings-dialog.grid"), luciole::ViewMode::Grid},
       {i18n::tr("ui.settings-dialog.list"), luciole::ViewMode::List},
       {i18n::tr("ui.settings-dialog.columns"), luciole::ViewMode::Miller}},
      i18n::tr("ui.settings-dialog.layout-for-browsing-folders")
  );
  addChoice(
      P::Density, i18n::tr("ui.settings-dialog.density"),
      {{i18n::tr("ui.settings-dialog.compact"), luciole::ViewDensity::Compact},
       {i18n::tr("ui.settings-dialog.comfortable"), luciole::ViewDensity::Comfortable}},
      i18n::tr("ui.settings-dialog.spacing-of-rows-and-items")
  );
  addChoice(
      P::FilenameTruncation, i18n::tr("ui.settings-dialog.long-filenames"),
      {{i18n::tr("ui.settings-dialog.shorten-in-middle"), luciole::FilenameTruncation::Middle},
       {i18n::tr("ui.settings-dialog.shorten-at-end"), luciole::FilenameTruncation::End}},
      i18n::tr("ui.settings-dialog.grid-view-wraps-names-over-two")
  );
  addBool(
      P::RememberFolderViews, i18n::tr("ui.settings-dialog.remember-view-and-sort-per-folder"),
      i18n::tr("ui.settings-dialog.view-and-sort-changes-apply-to")
  );
  addBool(
      P::ShowEmblems, i18n::tr("ui.settings-dialog.link-and-read-only-emblems"),
      i18n::tr("ui.settings-dialog.badges-on-links-and-read-only")
  );
  addBool(
      P::SelectionGutters, i18n::tr("ui.settings-dialog.selection-gutters"),
      i18n::tr("ui.settings-dialog.keep-visible-gaps-between-adjacent")
  );
  card(i18n::tr("ui.settings-dialog.files"));
  addBool(
      P::ShowHidden, i18n::tr("ui.settings-dialog.show-hidden-files"),
      i18n::tr("ui.settings-dialog.names-starting-with-dot")
  );
  addBool(
      P::ShowBackups, i18n::tr("ui.settings-dialog.show-backup-files"),
      i18n::tr("ui.settings-dialog.files-whose-names-end-in")
  );
  addBool(
      P::CalculateFolderSizes, i18n::tr("ui.settings-dialog.calculate-folder-sizes"),
      i18n::tr("ui.settings-dialog.in-size-column-preview-and-properties")
  );
  auto* limit = addChoice(
      P::FolderSizeLimit, i18n::tr("ui.settings-dialog.folder-size-limit"),
      {{i18n::tr("ui.settings-dialog.10-thousand-items"), 10000},
       {i18n::tr("ui.settings-dialog.100-thousand-items"), 100000},
       {i18n::tr("ui.settings-dialog.1-million-items"), 1000000},
       {i18n::tr("ui.settings-dialog.10-million-items"), 10000000},
       {i18n::tr("ui.settings-dialog.no-limit"), 0}},
      i18n::tr("ui.settings-dialog.larger-folders-show-a-partial-size")
  );
  // The limit only applies while folder sizes are calculated in the background.
  m_rows[P::CalculateFolderSizes.id()] = [this, limit, show = std::move(m_rows.at(P::CalculateFolderSizes.id()))] {
    show();
    limit->setEnabled(m_current.calculateFolderSizes);
  };
  addChoice(
      P::DiskUsageLimit, i18n::tr("ui.settings-dialog.disk-usage-limit"),
      {{i18n::tr("ui.settings-dialog.10-thousand-items"), 10000},
       {i18n::tr("ui.settings-dialog.100-thousand-items"), 100000},
       {i18n::tr("ui.settings-dialog.1-million-items"), 1000000},
       {i18n::tr("ui.settings-dialog.2-million-items"), 2000000},
       {i18n::tr("ui.settings-dialog.10-million-items"), 10000000},
       {i18n::tr("ui.settings-dialog.no-limit"), 0}},
      i18n::tr("ui.settings-dialog.items-disk-usage-scans-larger-folders")
  );
  card(i18n::tr("ui.settings-dialog.sorting"));
  addChoice<luciole::Grouping>(
      P::GroupBy, i18n::tr("browser.action-registry.group-by"),
      {{i18n::tr("browser.action-registry.group-none"), luciole::Grouping::None},
       {i18n::tr("common.type"), luciole::Grouping::Type},
       {i18n::tr("browser.action-registry.group-modified"), luciole::Grouping::Modified}},
      i18n::tr("ui.settings-dialog.grouping-description")
  );
  addChoice(
      P::SortBy, i18n::tr("ui.settings-dialog.sort-by"), sortFields(),
      i18n::tr("ui.settings-dialog.list-headers-also-sort-by-their")
  );
  addBool(
      P::SortDescending, i18n::tr("ui.settings-dialog.reverse-order"),
      i18n::tr("ui.settings-dialog.descending-instead-of-ascending")
  );
  addBool(
      P::DirectoriesFirst, i18n::tr("ui.settings-dialog.folders-first"),
      i18n::tr("ui.settings-dialog.folders-and-links-to-them-before")
  );
  addBool(
      P::HiddenLast, i18n::tr("ui.settings-dialog.hidden-last"),
      i18n::tr("ui.settings-dialog.hidden-items-after-visible-ones")
  );
  card(i18n::tr("ui.settings-dialog.grid"));
  addNumber(
      P::GridIconSize, i18n::tr("ui.settings-dialog.icon-size"),
      {luciole::kGridIconSizes.begin(), luciole::kGridIconSizes.end()}, "px",
      i18n::tr("ui.settings-dialog.size-of-icons-in-grid-view")
  );
  addBool(
      P::ShowSizeCaption, i18n::tr("ui.settings-dialog.file-size-caption"),
      i18n::tr("ui.settings-dialog.each-files-size-below-its-name")
  );
  addBool(
      P::ShowTypeCaption, i18n::tr("ui.settings-dialog.file-type-caption"),
      i18n::tr("ui.settings-dialog.each-files-type-below-its-name")
  );
  addBool(
      P::ShowModifiedCaption, i18n::tr("ui.settings-dialog.modified-date-caption"),
      i18n::tr("ui.settings-dialog.when-each-file-changed-below-its")
  );
  card(i18n::tr("ui.settings-dialog.column-view"));
  addNumber(
      P::MillerColumnWidth, i18n::tr("ui.settings-dialog.column-width"), {180, 208, 240, 260, 300, 360, 480, 640, 800},
      "px", i18n::tr("ui.settings-dialog.preferred-width-resized-columns-keep-their")
  );
  addBool(
      P::MillerShowParents, i18n::tr("ui.settings-dialog.show-parent-folders"),
      i18n::tr("ui.settings-dialog.include-parent-folders-when-entering-column")
  );
}

void SettingsDialog::addListColumnsPage() {
  section(i18n::tr("ui.settings-dialog.list-columns"), "list-details");
  card(i18n::tr("ui.settings-dialog.list"));
  addBool(
      P::ExpandableFolders, i18n::tr("ui.settings-dialog.expandable-folders"),
      i18n::tr("ui.settings-dialog.expand-folders-in-place-in-list")
  );
  auto orderLabel = ui::label({.fontSize = Style::fontSizeCaption, .maxWidth = 180.0F});
  auto* orderText = orderLabel.get();
  addRow<luciole::DetailsColumnOrder>(
      P::ColumnOrder, i18n::tr("ui.settings-dialog.column-order"),
      [orderText](const auto& order) {
        orderText->setText(
            order == luciole::kDefaultDetailsColumnOrder ? i18n::tr("ui.settings-dialog.default")
                                                         : i18n::tr("ui.settings-dialog.custom")
        );
      },
      std::move(orderLabel), i18n::tr("ui.settings-dialog.drag-column-header-to-move-it")
  );
  card(i18n::tr("ui.settings-dialog.visible-columns"));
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
  card(i18n::tr("ui.settings-dialog.column-widths"));
  addNumber(P::NameColumnWidth, i18n::tr("ui.settings-dialog.name-0-auto"), widths(160, 16384, true));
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
  section(i18n::tr("ui.settings-dialog.file-picker"), "folder-search");
  card(i18n::tr("ui.settings-dialog.opening"));
  addChoice(
      P::ChooserStartFolder, i18n::tr("ui.settings-dialog.start-folder"),
      {{i18n::tr("ui.settings-dialog.home"), luciole::ChooserStartFolder::Home},
       {i18n::tr("ui.settings-dialog.last-used-folder"), luciole::ChooserStartFolder::Last}},
      i18n::tr("ui.settings-dialog.when-application-suggests-no-folder")
  );
  addBool(
      P::ChooserShowPreview, i18n::tr("ui.settings-dialog.show-preview"),
      i18n::tr("ui.settings-dialog.side-preview-in-file-picker-windows")
  );
  card(i18n::tr("ui.settings-dialog.view"));
  addChoice(
      P::ChooserViewMode, i18n::tr("ui.settings-dialog.view"),
      {{i18n::tr("ui.settings-dialog.grid"), luciole::ViewMode::Grid},
       {i18n::tr("ui.settings-dialog.list"), luciole::ViewMode::List},
       {i18n::tr("ui.settings-dialog.columns"), luciole::ViewMode::Miller}},
      i18n::tr("ui.settings-dialog.kept-apart-from-browsers-view")
  );
  addNumber(
      P::ChooserGridIconSize, i18n::tr("ui.settings-dialog.grid-icon-size"),
      {luciole::kGridIconSizes.begin(), luciole::kGridIconSizes.end()}, "px",
      i18n::tr("ui.settings-dialog.kept-apart-from-browsers-icon-size")
  );
  addBool(
      P::ChooserShowHidden, i18n::tr("ui.settings-dialog.show-hidden-files"),
      i18n::tr("ui.settings-dialog.names-starting-with-dot-in-file")
  );
  card(i18n::tr("ui.settings-dialog.sorting"));
  addChoice(
      P::ChooserSortBy, i18n::tr("ui.settings-dialog.sort-by"), sortFields(),
      i18n::tr("ui.settings-dialog.kept-apart-from-browsers-sorting")
  );
  addBool(
      P::ChooserSortDescending, i18n::tr("ui.settings-dialog.reverse-order"),
      i18n::tr("ui.settings-dialog.descending-instead-of-ascending")
  );
  addBool(
      P::ChooserDirectoriesFirst, i18n::tr("ui.settings-dialog.folders-first"),
      i18n::tr("ui.settings-dialog.folders-and-links-to-them-before")
  );
  addBool(
      P::ChooserHiddenLast, i18n::tr("ui.settings-dialog.hidden-last"),
      i18n::tr("ui.settings-dialog.hidden-items-after-visible-ones")
  );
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
  m_title->setText(i18n::tr("ui.settings-dialog.settings-page", "page", m_pageTitles[selected]));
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
  m_title->setText(i18n::tr("ui.settings-dialog.settings-search"));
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
  card(i18n::tr("ui.settings-dialog.toolbar"));
  addBool(
      P::ShowSidebarButton, i18n::tr("ui.settings-dialog.sidebar-button"),
      i18n::tr("ui.settings-dialog.main-menu-still-toggles-sidebar")
  );
  addBool(
      P::ShowParentButton, i18n::tr("ui.settings-dialog.parent-folder-button"),
      i18n::tr("ui.settings-dialog.breadcrumbs-still-go-up")
  );
  addBool(
      P::ShowNewFolderButton, i18n::tr("ui.settings-dialog.new-folder-button"),
      i18n::tr("ui.settings-dialog.file-pickers-always-show-it")
  );
  addBool(
      P::ShowSortButton, i18n::tr("ui.settings-dialog.sort-button"),
      i18n::tr("ui.settings-dialog.main-menu-still-sorts")
  );
  addBool(
      P::ShowViewSwitch, i18n::tr("ui.settings-dialog.view-switch"),
      i18n::tr("ui.settings-dialog.main-menu-still-switches-views")
  );
  addChoice(
      P::OperationsButton, i18n::tr("ui.settings-dialog.file-operations-button"),
      {{i18n::tr("ui.settings-dialog.always"), luciole::OperationsButton::Always},
       {i18n::tr("ui.settings-dialog.while-busy"), luciole::OperationsButton::Busy},
       {i18n::tr("ui.settings-dialog.never"), luciole::OperationsButton::Never}},
      i18n::tr("ui.settings-dialog.main-menu-still-opens-file-operations")
  );
  auto orderLabel = ui::label({.fontSize = Style::fontSizeCaption, .maxWidth = 180.0F});
  auto* orderText = orderLabel.get();
  addRow<luciole::ToolbarOrder>(
      P::ToolbarOrder, i18n::tr("ui.settings-dialog.button-order"),
      [orderText](const auto& order) {
        orderText->setText(
            order == luciole::kDefaultToolbarOrder ? i18n::tr("ui.settings-dialog.default")
                                                   : i18n::tr("ui.settings-dialog.custom")
        );
      },
      std::move(orderLabel), i18n::tr("ui.settings-dialog.right-click-toolbar-button-to-move")
  );
}

void SettingsDialog::addTerminal() {
  auto control = std::make_unique<Input>();
  auto* input = control.get();
  input->setMinLayoutWidth(180.0F);
  input->setSize(180.0F, Style::controlHeight);
  input->setPlaceholder(i18n::tr("ui.settings-dialog.automatic"));
  const auto commit = [this, input] {
    const auto value = input->value();
    if (value != m_current.terminalCommand) {
      send(P::TerminalCommand, std::optional(value));
    }
  };
  input->setOnSubmit([commit](const std::string&) { commit(); });
  input->setOnFocusLoss(commit);
  addRow<std::string>(
      P::TerminalCommand, i18n::tr("ui.settings-dialog.terminal-command"),
      [input](const std::string& value) {
        if (!input->inputArea()->focused()) {
          input->setValue(value);
        }
      },
      std::move(control), i18n::tr("ui.settings-dialog.for-example-foot-or-kitty-leave")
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
                 .unsetPlaceholder = i18n::tr("ui.settings-dialog.add-shortcut"),
                 .recordingPlaceholder = i18n::tr("ui.settings-dialog.press-keys"),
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
                             "ui.settings-dialog.shortcut-already-used-by", "shortcut",
                             luciole::keybindChordLabel(keybindChord), "command",
                             luciole::keybindCommandLabel(*conflict)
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
                             "ui.settings-dialog.shortcut-also-used-by-another-scope", "shortcut",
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
                 .tooltip = i18n::tr("ui.settings-dialog.clear-shortcut"),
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
      clearingThumbnails ? i18n::tr("ui.settings-dialog.clearing") : i18n::tr("ui.settings-dialog.clear-cache")
  );
  m_current = settings;
  m_inherited = inherited;
  for (const auto& [id, show] : m_rows) {
    show();
  }
  const bool transient = !error.empty() || clearingThumbnails || busy;
  const std::string text = !error.empty() ? error
      : clearingThumbnails                ? i18n::tr("ui.settings-dialog.clearing-cache")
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
    m_reset->setText(i18n::tr("ui.settings-dialog.confirm-reset"));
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
  m_reset->setText(i18n::tr("ui.settings-dialog.reset-all-settings"));
  m_reset->setVariant(ButtonVariant::Default);
}
void SettingsDialog::reveal(const Node* node) {
  m_navigationScroll->requestScrollIntoView(node);
  m_body->requestScrollIntoView(node);
}
