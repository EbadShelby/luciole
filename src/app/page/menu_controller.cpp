#include "app/page/menu_controller.h"

#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/create_controller.h"
#include "app/page/details_header_controller.h"
#include "app/page/location_bar_controller.h"
#include "app/page/page_context.h"
#include "app/page/program_controller.h"
#include "app/page/properties_controller.h"
#include "app/page/rename_controller.h"
#include "app/page/submenu_controller.h"
#include "app/page/transfer_controller.h"
#include "browser/browser_controller.h"
#include "browser/location_presentation.h"
#include "browser/path_completion.h"
#include "browser/places.h"
#include "clipboard/text_clipboard.h"
#include "config/keybinds.h"
#include "config/settings.h"
#include "config/view_preference_writer.h"
#include "core/deferred_call.h"
#include "fs/archive_type.h"
#include "fs/entry_access.h"
#include "i18n/i18n.h"
#include "platform/desktop_integration.h"
#include "platform/terminal_launcher.h"
#include "render/scene/input_dispatcher.h"
#include "ui/browser/action_shortcuts.h"
#include "ui/builders.h"
#include "ui/controls/scroll_view.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/popup_surface.h"
#include "wayland/wayland_seat.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using Action = luciole::BrowserAction;

namespace {
  // File menu entries that are not browser actions.
  enum FileMenuId : std::uint16_t {
    NewTab = 9000,
    OtherPane,
    NewWindow,
    CopyToOther,
    MoveToOther,
    ClosePane,
    PasteInto,
    OpenIn,
    CopyLocation,
    DiskUsageTarget,
  };

  constexpr float kShortSubmenuWidth = 200.0F;
  // Fits a glyph, "Other Pane" and "Ctrl+Alt+Enter" without clipping the shortcut.
  constexpr float kOpenInSubmenuWidth = 240.0F;

  // Appends a separator unless `entries` is empty or already ends with one.
  void addSeparator(std::vector<ContextMenuControlEntry>& entries) {
    if (!entries.empty() && !entries.back().separator) {
      entries.push_back({.label = "", .separator = true});
    }
  }
} // namespace

MenuController::MenuController(
    PageContext& page, luciole::PinService& pins, luciole::ViewPreferenceWriter& preferences,
    TransferController& transferController, luciole::TerminalLauncher& terminal,
    luciole::PathCompletion& siblingCompletion, CreateController& creator, SubmenuController& submenus,
    RenameController& renamer, PropertiesController& properties, DetailsHeaderController& columns,
    LocationBarController& locationBar, ProgramController& programs
)
    : m_page(page), m_pins(pins), m_preferences(preferences), m_transferController(transferController),
      m_terminal(terminal), m_siblingCompletion(siblingCompletion), m_creator(creator), m_submenus(submenus),
      m_renamer(renamer), m_properties(properties), m_columns(columns), m_locationBar(locationBar),
      m_programs(programs) {}

ContextMenuControlEntry
MenuController::actionEntry(Action action, const luciole::ActionRequest& request, bool radio) const {
  const auto& definition = luciole::ActionRegistry::definition(action);
  const auto state = m_page.actionState(action, request);
  auto shortcut = luciole::actionShortcutLabel(action);
  return {
      .id = luciole::ActionRegistry::menuId(action),
      .label = action == Action::Undo ? std::string(m_page.jobs().historyLabel(false))
          : action == Action::Redo    ? std::string(m_page.jobs().historyLabel(true))
                                      : i18n::tr(definition.labelKey),
      .enabled = state.enabled,
      .checkmark = !radio && state.checked != -1,
      .radio = radio,
      .toggleState = state.checked,
      .glyph = std::string(definition.glyph),
      .shortcut = shortcut.empty() ? std::nullopt : std::optional(std::move(shortcut)),
      .destructive = definition.destructive
  };
}

std::vector<ContextMenuControlEntry> MenuController::folderMenuEntries(const luciole::ActionRequest& request) const {
  std::vector<ContextMenuControlEntry> entries;
  const auto add = [&](Action action) { entries.push_back(actionEntry(action, request)); };
  if (request.folder == luciole::Location::trash()) {
    add(Action::EmptyTrash);
    addSeparator(entries);
  }
  if (request.folder == luciole::Location::recent()) {
    add(Action::ClearRecent);
    addSeparator(entries);
  }
  if (m_page.hasOtherPane()) {
    auto shortcut = luciole::keybindShortcutLabel(luciole::KeybindCommand::ClosePane);
    entries.push_back(
        {.id = ClosePane,
         .label = i18n::tr("app.menu-controller.close-pane"),
         .glyph = "layout-sidebar-right",
         .shortcut = shortcut.empty() ? std::nullopt : std::optional(std::move(shortcut))}
    );
  }
  add(Action::Terminal);
  add(Action::DiskUsage);
  if (request.folder && (request.folder->isAdmin() || request.folder->administratorLocation())) {
    add(request.folder->isAdmin() ? Action::LeaveAdmin : Action::OpenCurrentAdmin);
  }
  addSeparator(entries);
  add(Action::CreateFolder);
  add(Action::NewDocument);
  entries.back().hasSubmenu = true;
  add(Action::PasteFiles);
  add(Action::Undo);
  add(Action::Redo);
  addSeparator(entries);
  add(Action::SelectAll);
  add(Action::InvertSelection);
  add(Action::SelectPattern);
  addSeparator(entries);
  add(Action::SortMenu);
  entries.back().label = i18n::tr("app.menu-controller.sort");
  entries.back().hasSubmenu = true;
  if (!m_page.choosing()) {
    add(Action::GroupMenu);
    entries.back().hasSubmenu = true;
  }
  add(Action::Refresh);
  if (request.folder
      && !request.folder->isTrash()
      && !request.folder->isRecent()
      && *request.folder != luciole::Location::network()) {
    add(m_pins.contains(*request.folder) ? Action::UnpinCurrent : Action::PinCurrent);
  }
  add(Action::ReloadPins);
  addSeparator(entries);
  entries.push_back(
      {.id = CopyLocation,
       .label = i18n::tr("app.menu-controller.copy-location"),
       .hasSubmenu = true,
       .glyph = "file-text"}
  );
  add(Action::Scripts);
  entries.back().hasSubmenu = true;
  return entries;
}

// Run entries for a native program, launcher or script with execute permission; others are opened instead.
void MenuController::addRunEntries(
    std::vector<ContextMenuControlEntry>& entries, const luciole::ActionRequest& request,
    const luciole::DirectoryEntry& file
) const {
  const auto location = file.location();
  if (!location.isNative() || (file.type != luciole::FileType::Regular && !file.symlink)) {
    return;
  }
  const bool launcher = location.basename().value_or("").ends_with(".desktop");
  const auto execute = luciole::entryAccess(file).execute;
  if (execute == true || (!execute && file.details.mode && (*file.details.mode & 0111U) != 0) || launcher) {
    entries.push_back(actionEntry(Action::RunProgram, request));
    if (!launcher) {
      entries.push_back(actionEntry(Action::RunInTerminal, request));
    }
  }
}

// Recent items stand for files elsewhere: the menu works on those files, or removes items from the list.
std::vector<ContextMenuControlEntry>
MenuController::recentItemMenuEntries(const luciole::ActionRequest& request) const {
  std::vector<ContextMenuControlEntry> entries;
  const auto add = [&](Action action) { entries.push_back(actionEntry(action, request)); };
  const auto* single =
      request.targets.size() == 1 ? m_page.browser().model().entry(request.targets.front().id) : nullptr;
  add(Action::Open);
  add(Action::OpenWith);
  if (single != nullptr && single->recentTarget()) {
    addRunEntries(entries, request, single->atRecentTarget());
  }
  if (single != nullptr) {
    add(Action::QuickPreview);
    if (single->isFolderLink()) {
      entries.push_back(
          {.id = OpenIn, .label = i18n::tr("app.menu-controller.open-in"), .hasSubmenu = true, .glyph = "folders"}
      );
    }
  }
  addSeparator(entries);
  add(Action::CopyFiles);
  entries.push_back(
      {.id = CopyLocation,
       .label = i18n::tr("app.menu-controller.copy-location"),
       .hasSubmenu = true,
       .glyph = "file-text"}
  );
  if (single != nullptr) {
    add(Action::ContainingFolder);
  }
  addSeparator(entries);
  // Archives extract beside their file, as they do in its own folder.
  if (m_page.actionState(Action::ExtractHere, request).enabled) {
    if (single != nullptr) {
      add(Action::BrowseArchive);
    }
    add(Action::ExtractHere);
    add(Action::ExtractTo);
  }
  add(Action::Compress);
  addSeparator(entries);
  add(Action::RemoveFromRecent);
  addSeparator(entries);
  add(Action::Properties);
  return entries;
}

std::vector<ContextMenuControlEntry> MenuController::itemMenuEntries(const luciole::ActionRequest& request) const {
  if (request.folder && request.folder->isRecent()) {
    return recentItemMenuEntries(request);
  }
  std::vector<ContextMenuControlEntry> entries;
  const auto add = [&](Action action) { entries.push_back(actionEntry(action, request)); };
  const auto& model = m_page.browser().model();
  const bool one = request.targets.size() == 1;
  const auto* single = one ? model.entry(request.targets.front().id) : nullptr;
  const auto singleLocation = single ? std::optional(single->location()) : std::nullopt;
  const bool singleFolder = single != nullptr && single->isFolderLink();
  const bool trash = request.targets.front().location.isTrash();

  add(Action::Open);
  if (singleFolder && !single->symlink && singleLocation->administratorLocation()) {
    add(Action::OpenAdmin);
  }
  add(Action::OpenWith);
  if (single && !trash) {
    addRunEntries(entries, request, *single);
  }
  if (!trash && m_page.actionState(Action::Scripts, request).enabled) {
    add(Action::Scripts);
    entries.back().hasSubmenu = true;
  }
  if (one) {
    add(Action::QuickPreview);
  }
  if (singleFolder) {
    entries.push_back(
        {.id = OpenIn, .label = i18n::tr("app.menu-controller.open-in"), .hasSubmenu = true, .glyph = "folders"}
    );
    if (!trash) {
      add(Action::TargetTerminal);
    }
  }
  addSeparator(entries);
  add(Action::CutFiles);
  add(Action::CopyFiles);
  if (singleFolder && !trash && m_page.clipboard().available() && m_page.clipboard().hasFiles()) {
    entries.push_back(
        {.id = PasteInto,
         .label = i18n::tr("app.menu-controller.paste-into-folder"),
         .enabled = !m_page.operationsBusy()
             && luciole::transferDestinationSupported(*singleLocation)
             && luciole::entryAccess(*single).write != false,
         .glyph = "clipboard"}
    );
  }
  if (m_page.hasOtherPane()) {
    entries.push_back(
        {.id = CopyToOther,
         .label = i18n::tr("app.menu-controller.copy-to-other-pane"),
         .enabled = !m_page.operationsBusy(),
         .glyph = "copy"}
    );
    entries.push_back(
        {.id = MoveToOther,
         .label = i18n::tr("app.menu-controller.move-to-other-pane"),
         .enabled = !m_page.operationsBusy(),
         .glyph = "arrow-right"}
    );
  }
  entries.push_back(
      {.id = CopyLocation,
       .label = i18n::tr("app.menu-controller.copy-location"),
       .hasSubmenu = true,
       .glyph = "file-text"}
  );
  addSeparator(entries);
  const bool archives = std::ranges::all_of(request.targets, [&model](const auto& target) {
    const auto* entry = model.entry(target.id);
    return entry
        && entry->type == luciole::FileType::Regular
        && !entry->symlink
        && luciole::isSupportedArchive(entry->location(), entry->contentType.value_or(""));
  });
  if (archives) {
    if (one) {
      add(Action::BrowseArchive);
    }
    add(Action::ExtractHere);
    add(Action::ExtractTo);
  }
  if (single != nullptr) {
    // Only useful when the item lives outside the shown folder (search results); otherwise it reopens this one.
    if (singleLocation->parent() != model.snapshot().location) {
      add(Action::ContainingFolder);
    }
    if (single->trashInfo().original) {
      add(Action::OriginalLocation);
    }
    if (single->symlink && !trash) {
      add(Action::ShowLinkTarget);
    }
  }
  addSeparator(entries);
  const bool folders = std::ranges::all_of(request.targets, [&model](const auto& target) {
    const auto* entry = model.entry(target.id);
    return entry->type == luciole::FileType::Directory && !entry->location().isTrash();
  });
  if (folders) {
    if (std::ranges::any_of(request.targets, [this](const auto& target) {
          return !m_pins.contains(target.location);
        })) {
      add(Action::Pin);
    }
    if (std::ranges::any_of(request.targets, [this](const auto& target) { return m_pins.contains(target.location); })) {
      add(Action::Unpin);
    }
    if (single != nullptr && !single->symlink && single->location().isNative() && !single->location().isTrash()) {
      entries.push_back(
          {.id = DiskUsageTarget, .label = i18n::tr("browser.action-registry.disk-usage"), .glyph = "chart-pie"}
      );
    }
  }
  addSeparator(entries);
  if (!trash) {
    add(Action::Rename);
    entries.back().label = one ? i18n::tr("common.rename") : i18n::tr("app.menu-controller.rename-ellipsis");
    add(Action::CreateLink);
    add(Action::Compress);
    addSeparator(entries);
  }
  const auto deletion = request.targets.front().location.isAdmin()
      ? std::vector<Action>{Action::DeletePermanently}
      : luciole::itemMenuDeletionActions(trash, m_page.settings().showPermanentDeletion);
  for (const auto action : deletion) {
    add(action);
  }
  addSeparator(entries);
  add(Action::Properties);
  return entries;
}

void MenuController::openFileMenu(std::optional<luciole::EntryId> id, float x, float y) {
  if (m_page.choosing()) {
    return;
  }
  m_page.setActionMessage({});
  const auto request = m_page.actionRequest(id.has_value());
  if (id && request.targets.empty()) {
    return;
  }
  if (id) {
    const auto ids = m_page.browser().model().selectedIds();
    const std::weak_ptr<int> lifetime = m_lifetime;
    if (m_page.browser().whenMetadataReady(ids, [this, lifetime, request, ids, id, x, y] {
          if (!lifetime.expired()
              && m_page.requestCurrent(request, luciole::ActionScope::Targets)
              && m_page.browser().model().selectedIds() == ids) {
            openFileMenu(id, x, y);
          }
        })) {
      return;
    }
  }
  auto entries = id ? itemMenuEntries(request) : folderMenuEntries(request);
  const bool administratorShortcut = std::ranges::any_of(entries, [](const auto& entry) {
    return entry.shortcut
        && (entry.id == luciole::ActionRegistry::menuId(Action::OpenAdmin)
            || entry.id == luciole::ActionRegistry::menuId(Action::OpenCurrentAdmin)
            || entry.id == luciole::ActionRegistry::menuId(Action::LeaveAdmin));
  });
  std::vector<std::pair<std::size_t, int>> submenus;
  for (std::size_t row = 0; row < entries.size(); ++row) {
    if (entries[row].hasSubmenu) {
      submenus.emplace_back(row, entries[row].id);
    }
  }
  showContextMenu(
      std::move(entries),
      [this, request](int action) {
        if (action == ClosePane) {
          m_page.requestWorkspace(WorkspaceCommand::ClosePane, std::nullopt, std::nullopt);
        } else if (action == PasteInto) {
          if (m_page.requestCurrent(request, luciole::ActionScope::Targets) && !m_page.operationsBusy()) {
            m_transferController.pasteInto(request);
          }
        } else if (action == CopyToOther || action == MoveToOther) {
          if (m_page.requestCurrent(request, luciole::ActionScope::Targets)) {
            m_page.requestWorkspace(
                action == CopyToOther ? WorkspaceCommand::CopyOther : WorkspaceCommand::MoveOther, std::nullopt, request
            );
          }
        } else if (action == DiskUsageTarget) {
          if (request.targets.size() == 1 && m_page.requestCurrent(request, luciole::ActionScope::Targets)) {
            m_page.openDiskUsage(request.targets.front().location);
          }
        } else if (const auto browserAction = luciole::ActionRegistry::fromMenuId(action)) {
          m_page.dispatchAction(*browserAction, request);
        }
      },
      {x, y, 1, 1}, false, administratorShortcut ? 352.0F : 264.0F
  );
  if (!m_menu) {
    return;
  }
  for (const auto& [row, entryId] : submenus) {
    if (entryId == luciole::ActionRegistry::menuId(Action::NewDocument)) {
      m_submenus.attach(
          row, entryId, [this, request] { m_creator.openDocumentMenu(request); },
          [this] { m_creator.documentMenuClosed(); }
      );
    } else if (entryId == luciole::ActionRegistry::menuId(Action::Scripts)) {
      m_submenus.attach(
          row, entryId, [this, request] { m_programs.scripts(request); }, [this] { m_programs.closeScripts(); }
      );
    } else if (entryId == OpenIn) {
      m_submenus.attach(row, entryId, [this, request] { showOpenInMenu(request); });
    } else if (entryId == CopyLocation) {
      m_submenus.attach(row, entryId, [this, request, targets = id.has_value()] {
        showCopyLocationMenu(request, targets);
      });
    } else if (
        entryId == luciole::ActionRegistry::menuId(Action::SortMenu)
        || entryId == luciole::ActionRegistry::menuId(Action::GroupMenu)
    ) {
      m_submenus.attach(row, entryId, [this, request, entryId] {
        m_submenus.show(
            entryId == luciole::ActionRegistry::menuId(Action::GroupMenu) ? groupEntries(request)
                                                                          : sortEntries(request),
            [this, request](int id) {
              if (const auto action = luciole::ActionRegistry::fromMenuId(id)) {
                m_page.dispatchAction(*action, request);
              }
            },
            264.0F
        );
      });
    }
  }
}

void MenuController::showOpenInMenu(const luciole::ActionRequest& request) {
  const bool singleWindow = m_page.settings().singleWindow;
  std::vector<ContextMenuControlEntry> entries{
      {.id = NewTab,
       .label = i18n::tr("app.menu-controller.new-tab"),
       .glyph = "plus",
       .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::OpenInNewTab)},
      // Without a second pane, the workspace splits the window to open one.
      {.id = OtherPane,
       .label = m_page.hasOtherPane() ? i18n::tr("app.menu-controller.other-pane")
                                      : i18n::tr("app.menu-controller.new-pane"),
       .glyph = "layout-sidebar-right",
       .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::OpenInOtherPane)},
  };
  if (!singleWindow) {
    entries.push_back(
        {.id = NewWindow,
         .label = i18n::tr("app.menu-controller.new-window"),
         .glyph = "device-desktop",
         .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::OpenInNewWindow)}
    );
  }
  m_submenus.show(
      std::move(entries),
      [this, request](int id) {
        if (const auto action = luciole::ActionRegistry::fromMenuId(id)) {
          m_page.dispatchAction(*action, request);
          return;
        }
        if (!m_page.requestCurrent(request, luciole::ActionScope::Targets)) {
          return;
        }
        const auto* entry = m_page.browser().model().entry(request.targets.front().id);
        if (!entry || !entry->isFolderLink()) {
          return;
        }
        m_page.requestWorkspace(
            id == NewTab          ? WorkspaceCommand::OpenTab
                : id == NewWindow ? WorkspaceCommand::NewWindow
                                  : WorkspaceCommand::OpenOther,
            entry->navigationLocation(), std::nullopt
        );
      },
      kOpenInSubmenuWidth
  );
}

void MenuController::showCopyLocationMenu(const luciole::ActionRequest& request, bool targets) {
  auto path = actionEntry(targets ? Action::CopyTargetPath : Action::CopyPath, request);
  path.label = i18n::tr("app.menu-controller.path");
  auto uri = actionEntry(targets ? Action::CopyTargetUri : Action::CopyUri, request);
  uri.label = "URI";
  m_submenus.show(
      {std::move(path), std::move(uri)},
      [this, request](int id) {
        if (const auto action = luciole::ActionRegistry::fromMenuId(id)) {
          m_page.dispatchAction(*action, request);
        }
      },
      kShortSubmenuWidth
  );
}

void MenuController::openSeparatorMenu(std::size_t before, float x, float y) {
  if (m_page.choosing()) {
    return;
  }
  // The gap above or below the one this separator is drawn in, among the rows Places shows.
  const auto neighbor = [this, before](bool up) -> std::optional<std::size_t> {
    const luciole::SeparatorGaps gaps(m_pins);
    const auto gap = gaps.gap(before);
    const auto target = !gap ? std::nullopt : up ? gaps.previousShown(*gap) : gaps.nextShown(*gap);
    return target && gaps.free(*target) ? target : std::nullopt;
  };
  const bool titled = !m_pins.separatorHeading(before).empty();
  std::vector<ContextMenuControlEntry> entries{
      {.id = 2,
       .label = i18n::tr("app.menu-controller.move-up"),
       .enabled = m_pins.editable() && neighbor(true).has_value(),
       .glyph = "arrow-up"},
      {.id = 3,
       .label = i18n::tr("app.menu-controller.move-down"),
       .enabled = m_pins.editable() && neighbor(false).has_value(),
       .glyph = "arrow-down"},
      {.label = "", .separator = true},
      {.id = 4,
       .label = titled ? i18n::tr("app.menu-controller.rename-heading") : i18n::tr("app.menu-controller.add-heading"),
       .enabled = m_pins.editable(),
       .glyph = titled ? "pencil" : "heading"},
  };
  if (titled) {
    entries.push_back(
        {.id = 5,
         .label = i18n::tr("app.menu-controller.remove-heading"),
         .enabled = m_pins.editable(),
         .glyph = "heading-off"}
    );
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(
      {.id = 1, .label = i18n::tr("app.menu-controller.remove-separator"), .enabled = m_pins.editable(), .glyph = "x"}
  );
  showContextMenu(
      std::move(entries),
      [this, before, neighbor](int action) {
        if (!std::ranges::contains(m_pins.separators(), before)) {
          m_page.actionError(i18n::tr("app.menu-controller.separator-no-longer-available"));
          return;
        }
        if (action == 1) {
          m_pins.removeSeparator(before);
        } else if (action == 4) {
          m_renamer.openSeparatorHeading(before);
        } else if (action == 5) {
          m_pins.setSeparatorHeading(before, {});
        } else if (action == 2 || action == 3) {
          if (const auto target = neighbor(action == 2)) {
            m_pins.moveSeparatorTo(before, *target);
          }
        }
      },
      {x, y, 1, 1}
  );
}

void MenuController::openPlaceMenu(const luciole::Bookmark& bookmark, float x, float y) {
  if (m_page.choosing()) {
    return;
  }
  std::vector<ContextMenuControlEntry> entries{{.id = 1, .label = i18n::tr("common.open"), .glyph = "folder-open"}};
  if (bookmark.location == luciole::Location::recent()) {
    entries.push_back({.label = "", .separator = true});
    entries.push_back({.id = 9, .label = i18n::tr("app.menu-controller.hide-recent"), .glyph = "eye-off"});
    showContextMenu(
        std::move(entries),
        [this](int action) {
          if (action == 1) {
            m_page.browser().open(luciole::Location::recent());
          } else if (action == 9) {
            m_preferences.submit({{luciole::BrowserPreference::ShowRecent, false}});
          }
        },
        {x, y, 1, 1}
    );
    return;
  }
  if (bookmark.location == luciole::Location::network()) {
    entries.push_back({.label = "", .separator = true});
    entries.push_back({.id = 9, .label = i18n::tr("app.menu-controller.hide-network"), .glyph = "eye-off"});
    showContextMenu(
        std::move(entries),
        [this](int action) {
          if (action == 1) {
            m_page.browser().open(luciole::Location::network());
          } else if (action == 9) {
            m_preferences.submit({{luciole::BrowserPreference::ShowNetwork, false}});
          }
        },
        {x, y, 1, 1}
    );
    return;
  }
  if (!m_pins.contains(bookmark.location)) {
    showContextMenu(
        std::move(entries), [this, location = bookmark.location](int) { m_page.browser().open(location); }, {x, y, 1, 1}
    );
    return;
  }
  const auto adjacent = [this, location = bookmark.location](bool previous) -> std::optional<std::size_t> {
    const auto& pins = m_pins.bookmarks();
    const auto found = std::ranges::find(pins, location, &luciole::Bookmark::location);
    if (found == pins.end()) {
      return std::nullopt;
    }
    const auto index = static_cast<std::size_t>(found - pins.begin());
    return previous ? (index > 0 ? std::optional(index - 1) : std::nullopt)
                    : (index + 1 < pins.size() ? std::optional(index + 1) : std::nullopt);
  };
  // The gap under this place, above the next row Places shows, if a separator can go there.
  const auto below = [this, location = bookmark.location] -> std::optional<std::size_t> {
    const auto& pins = m_pins.bookmarks();
    const auto found = std::ranges::find(pins, location, &luciole::Bookmark::location);
    if (found == pins.end()) {
      return std::nullopt;
    }
    const luciole::SeparatorGaps gaps(m_pins);
    const auto next = gaps.nextShown(static_cast<std::size_t>(found - pins.begin()));
    return next && gaps.free(*next) ? next : std::nullopt;
  };
  {
    entries.push_back({.label = "", .separator = true});
    if (!bookmark.location.isTrash()) {
      entries.push_back(
          {.id = 2, .label = i18n::tr("app.menu-controller.unpin"), .enabled = m_pins.editable(), .glyph = "pinned-off"}
      );
      entries.push_back(
          {.id = 6,
           .label = i18n::tr("app.menu-controller.rename-place"),
           .enabled = m_pins.editable(),
           .glyph = "pencil"}
      );
      entries.push_back(
          {.id = 8,
           .label = i18n::tr("app.menu-controller.change-icon"),
           .enabled = m_pins.editable(),
           .glyph = "paint"}
      );
    }
    entries.push_back(
        {.id = 3,
         .label = i18n::tr("app.menu-controller.move-up"),
         .enabled = m_pins.editable() && adjacent(true).has_value(),
         .glyph = "arrow-up"}
    );
    entries.push_back(
        {.id = 4,
         .label = i18n::tr("app.menu-controller.move-down"),
         .enabled = m_pins.editable() && adjacent(false).has_value(),
         .glyph = "arrow-down"}
    );
    // A line under this row; the last row has nothing below it to separate.
    entries.push_back(
        {.id = 10,
         .label = i18n::tr("app.menu-controller.add-separator-below"),
         .enabled = m_pins.editable() && below().has_value(),
         .glyph = "separator"}
    );
  }
  entries.push_back({.label = "", .separator = true});
  if (bookmark.location == luciole::Location::trash()) {
    entries.push_back(
        {.id = 7,
         .label = i18n::tr("app.menu-controller.empty-trash"),
         .enabled = false,
         .glyph = "trash-x",
         .destructive = true}
    );
    entries.push_back({.label = "", .separator = true});
  }
  if (bookmark.location.isNative() && !bookmark.location.isTrash()) {
    entries.push_back({.id = 11, .label = i18n::tr("browser.action-registry.disk-usage"), .glyph = "chart-pie"});
  }
  entries.push_back({.id = 5, .label = i18n::tr("common.properties"), .glyph = "info-circle"});
  showContextMenu(
      entries,
      [this, bookmark, adjacent, below](int action) {
        if (!m_pins.contains(bookmark.location)) {
          m_page.actionError(i18n::tr("app.menu-controller.pin-no-longer-available"));
          return;
        }
        if (action == 1) {
          m_page.browser().open(bookmark.location);
        } else if (action == 2) {
          m_pins.remove(bookmark.location);
        } else if (action == 7 && bookmark.location == luciole::Location::trash()) {
          m_page.dispatchAction(Action::EmptyTrash);
        } else if (action == 6) {
          m_renamer.openPlaceRename(bookmark);
        } else if (action == 8) {
          m_renamer.openPlaceIconPicker(bookmark);
        } else if (action == 3 || action == 4) {
          if (const auto index = adjacent(action == 3)) {
            m_pins.move(bookmark.location, *index);
          }
        } else if (action == 10) {
          if (const auto target = below()) {
            m_pins.addSeparator(*target);
          }
        } else if (action == 11) {
          m_page.openDiskUsage(bookmark.location);
        } else if (action == 5) {
          luciole::DirectoryEntry entry{
              .place = bookmark.location,
              .name = bookmark.label,
              .type = luciole::FileType::Directory,
              .size = std::nullopt,
              .modifiedSeconds = std::nullopt
          };
          entry.setDisplayName(bookmark.label);
          m_properties.show({std::move(entry)}, true);
        }
      },
      {x, y, 1, 1}
  );
  if (bookmark.location == luciole::Location::trash() && m_menu) {
    const auto generation = m_page.activePopup().generation();
    const std::weak_ptr<int> lifetime = m_lifetime;
    m_trashAvailability.query([this, lifetime, generation, entries = std::move(entries)](auto count) mutable {
      if (lifetime.expired() || generation != m_page.activePopup().generation() || !m_menu || !m_page.popupSurface()) {
        return;
      }
      const auto empty = std::ranges::find(entries, 7, &ContextMenuControlEntry::id);
      if (empty != entries.end()) {
        empty->enabled =
            count && *count > 0 && m_page.actionState(Action::EmptyTrash, m_page.actionRequest(false)).enabled;
      }
      applyContextMenuIconPreference(entries, m_page.settings().contextMenuIcons);
      m_menu->setEntries(std::move(entries));
      m_page.popupSurface()->requestLayout();
    });
  }
}

void MenuController::openBreadcrumbMenu(const luciole::Location& target, LayoutRect anchor) {
  if (m_page.choosing()) {
    return;
  }
  const auto context = m_page.browser().contextSerial();
  auto targets = std::make_shared<std::vector<luciole::Location>>();
  std::vector<ContextMenuControlEntry> entries;
  for (const auto& crumb : luciole::locationBreadcrumbs(target)) {
    const auto index = targets->size();
    targets->push_back(crumb.location);
    entries.push_back({.id = static_cast<int>(index), .label = crumb.label, .glyph = "folder"});
  }
  entries.push_back({.label = "", .separator = true});
  const auto request = m_page.actionRequest(false);
  for (const auto action : {Action::CopyPath, Action::CopyUri, Action::Terminal}) {
    auto entry = actionEntry(action, request);
    entry.id = -1 - luciole::ActionRegistry::menuId(action);
    if (action == Action::Terminal) {
      entry.enabled = target.nativePath().has_value() && m_terminal.available();
    }
    entries.push_back(std::move(entry));
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back({.label = i18n::tr("app.menu-controller.sibling-folders"), .header = true});
  entries.push_back({.label = i18n::tr("app.menu-controller.loading-folders"), .enabled = false});
  const auto activate = [this, context, target, targets](int id) {
    if (context != m_page.browser().contextSerial()) {
      return;
    }
    if (id >= 0) {
      if (static_cast<std::size_t>(id) < targets->size()) {
        m_locationBar.openBreadcrumb((*targets)[static_cast<std::size_t>(id)]);
      }
      return;
    }
    const auto action = luciole::ActionRegistry::fromMenuId(-1 - id);
    if (!action) {
      return;
    }
    if (*action == Action::Terminal) {
      if (!target.nativePath() || !m_terminal.available()) {
        return;
      }
      const std::weak_ptr<int> lifetime = m_lifetime;
      m_terminal.open(target, [this, lifetime, context](std::string error) {
        if (!lifetime.expired() && context == m_page.browser().contextSerial() && !error.empty()) {
          m_page.actionError(std::move(error));
        }
      });
    } else if (m_page.clipboard().available()) {
      m_page.clipboard().setClipboardText(
          *action == Action::CopyUri ? target.uri() : luciole::locationEditText(target)
      );
    }
  };
  showContextMenu(entries, activate, anchor);
  const auto generation = m_page.activePopup().generation();
  const auto siblingParent = target.parent().value_or(target);
  m_siblingCompletion.children(
      siblingParent, m_page.browser().model().filter().showHidden,
      [this, context, generation, anchor, targets, entries = std::move(entries),
       activate](const luciole::PathSuggestions& suggestions) mutable {
        if (context != m_page.browser().contextSerial()
            || generation != m_page.activePopup().generation()
            || !m_page.popupSurface()) {
          return;
        }
        entries.pop_back();
        for (const auto& item : suggestions.items) {
          entries.push_back({.id = static_cast<int>(targets->size()), .label = item.label, .glyph = "folder"});
          targets->push_back(item.location);
        }
        if (suggestions.items.empty()) {
          entries.push_back(
              {.label = suggestions.error.empty() ? i18n::tr("app.menu-controller.no-sibling-folders")
                                                  : i18n::tr("app.menu-controller.folders-unavailable"),
               .enabled = false}
          );
        }
        if (suggestions.truncated) {
          entries.push_back({.label = i18n::tr("app.menu-controller.first-256-folders-open-parent"), .enabled = false});
        }
        showContextMenu(std::move(entries), activate, anchor);
      }
  );
}

void MenuController::revealHighlight() {
  if (!m_scroll || !m_menu) {
    return;
  }
  const auto index = m_menu->highlightedIndex();
  const float top = m_menu->rowTop(index), bottom = m_menu->rowBottom(index);
  const float offset = m_scroll->scrollOffset();
  if (top < offset) {
    m_scroll->requestScrollToOffset(top);
  } else if (bottom > offset + m_scroll->height()) {
    m_scroll->requestScrollToOffset(bottom - m_scroll->height());
  }
  m_page.popupSurface()->requestLayout();
}

void MenuController::key(const KeyboardEvent& event) {
  using K = luciole::KeybindCommand;
  const bool cancel = luciole::keybindMatches(K::Cancel, event.sym, event.modifiers);
  const bool focusNext = luciole::keybindMatches(K::FocusNext, event.sym, event.modifiers);
  const bool focusPrevious = luciole::keybindMatches(K::FocusPrevious, event.sym, event.modifiers);
  if (m_menu == nullptr) {
    if (event.pressed && cancel) {
      m_page.dismissPopup();
    } else if (event.pressed && (focusNext || focusPrevious)) {
      (void)m_page.popupDispatcher().cycleTabFocus(focusPrevious);
    } else {
      m_page.popupDispatcher().keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
    }
    return;
  }
  if (m_submenus.key(event)) {
    return;
  }
  if (!event.pressed || event.preedit) {
    return;
  }
  if (cancel) {
    m_page.dismissPopup();
  } else if (luciole::keybindMatches(K::MoveUp, event.sym, event.modifiers)) {
    if (m_menu->moveHighlight(-1)) {
      revealHighlight();
      m_page.popupSurface()->requestRedraw();
    }
  } else if (luciole::keybindMatches(K::MoveDown, event.sym, event.modifiers)) {
    if (m_menu->moveHighlight(1)) {
      revealHighlight();
      m_page.popupSurface()->requestRedraw();
    }
  } else if (luciole::keybindMatches(K::MoveRight, event.sym, event.modifiers)) {
    m_submenus.openHighlighted();
  } else if (luciole::keybindMatches(K::Validate, event.sym, event.modifiers) && !m_submenus.openHighlighted()) {
    (void)m_menu->activateHighlighted();
  }
}

void MenuController::menuClosed() {
  m_trashAvailability.cancel();
  m_menu = nullptr;
  m_scroll = nullptr;
}

void MenuController::showContextMenu(
    std::vector<ContextMenuControlEntry> entries, std::function<void(int)> action, LayoutRect anchor, bool alignLeft,
    float preferredWidth
) {
  m_columns.cancelGesture();
  m_page.cancelDrag();
  applyContextMenuIconPreference(entries, m_page.settings().contextMenuIcons);
  auto menu = std::make_unique<ContextMenuControl>();
  auto* control = menu.get();
  const bool compact = m_page.settings().compactMenus;
  const float contentHeight = ContextMenuControl::preferredHeight(entries, entries.size(), 1.0F, compact);
  const float height = std::min(contentHeight, m_page.popupMaxHeight());
  control->setCompact(compact);
  control->setBodyText(!compact);
  control->setMaxVisible(entries.size());
  const float width = std::min(preferredWidth, static_cast<float>(m_page.surface().width()) - 32.0F);
  control->setEntries(std::move(entries));
  const bool overflowing = contentHeight > height + 0.5F;
  const float gutter = overflowing ? Style::scrollbarWidth + Style::scrollbarGap : 0.0F;
  // The menu has an intrinsic width; reserve the scroller's lane explicitly.
  control->setMenuWidth(width - gutter);
  const auto activate = [this, action = std::move(action)](const ContextMenuControlEntry& entry) {
    const int id = entry.id;
    const std::weak_ptr<int> lifetime = m_lifetime;
    // The action runs before the close: clipboard actions need the menu's keyboard focus for their serial.
    DeferredCall::callLater([lifetime, action, id] {
      if (!lifetime.expired()) {
        action(id);
      }
    });
    m_page.dismissPopup();
  };
  control->setOnActivate(activate);
  ScrollView* scroll = nullptr;
  auto scrolling = ui::scrollView(
      {.out = &scroll,
       .viewportPaddingH = 0.0F,
       .viewportPaddingV = 0.0F,
       .fillWidth = true,
       .height = height,
       .flexGrow = 1.0F}
  );
  scrolling->setReserveScrollbarGutter(overflowing);
  scrolling->content()->addChild(std::move(menu));
  auto root = ui::column(
      {.align = FlexAlign::Stretch,
       .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
       .styleRadius = Style::radiusLg},
      std::move(scrolling)
  );
  m_page.showPopup(std::move(root), control, anchor, width, height, alignLeft);
  m_scroll = scroll;
}

void MenuController::openToolbarMenu(const LayoutRect& anchor, luciole::ToolbarItem item) {
  using luciole::ToolbarItem;
  using P = luciole::BrowserPreference;
  constexpr int kMoveLeft = 1, kMoveRight = 2, kResetOrder = 3, kFirstToggle = 10;
  const auto& settings = m_page.settings();
  const int left = Style::rtl() ? 1 : -1;
  const auto shown = [this](ToolbarItem candidate) { return m_page.toolbarItemShown(candidate); };
  const auto moved = [&settings, item, shown](int direction) {
    return luciole::moveToolbarItem(settings.toolbarOrder, item, direction, shown);
  };
  // The buttons Settings can hide, each with its Settings label key and the preference that shows it.
  const std::array<std::pair<std::string_view, luciole::PreferenceKey<bool>>, 5> toggles{
      {{"app.menu-controller.sidebar-button", P::ShowSidebarButton},
       {"app.menu-controller.parent-folder-button", P::ShowParentButton},
       {"app.menu-controller.new-folder-button", P::ShowNewFolderButton},
       {"app.menu-controller.sort-button", P::ShowSortButton},
       {"app.menu-controller.view-switch", P::ShowViewSwitch}}
  };
  std::vector<ContextMenuControlEntry> entries{
      {.id = kMoveLeft,
       .label = i18n::tr("app.menu-controller.move-left"),
       .enabled = moved(left).has_value(),
       .glyph = "arrow-left"},
      {.id = kMoveRight,
       .label = i18n::tr("app.menu-controller.move-right"),
       .enabled = moved(-left).has_value(),
       .glyph = "arrow-right"},
      {.label = "", .separator = true}
  };
  for (std::size_t index = 0; index < toggles.size(); ++index) {
    const auto& [labelKey, key] = toggles[index];
    entries.push_back(
        {.id = kFirstToggle + static_cast<int>(index),
         .label = i18n::tr(labelKey),
         .checkmark = true,
         .toggleState = luciole::preferenceValue(settings, key) ? 1 : 0}
    );
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(
      {.id = kResetOrder,
       .label = i18n::tr("app.menu-controller.reset-button-order"),
       .enabled = settings.toolbarOrder != luciole::kDefaultToolbarOrder,
       .glyph = "refresh"}
  );
  showContextMenu(
      std::move(entries),
      [this, toggles, moved, left](int id) {
        if (id == kMoveLeft || id == kMoveRight) {
          if (const auto order = moved(id == kMoveLeft ? left : -left)) {
            m_preferences.submit({{P::ToolbarOrder, *order}});
          }
        } else if (id == kResetOrder) {
          m_preferences.submit({{P::ToolbarOrder, luciole::kDefaultToolbarOrder}});
        } else if (id >= kFirstToggle && id < kFirstToggle + static_cast<int>(toggles.size())) {
          const auto key = toggles[static_cast<std::size_t>(id - kFirstToggle)].second;
          m_preferences.submit({{key, !luciole::preferenceValue(m_page.settings(), key)}});
        }
      },
      anchor
  );
}

void MenuController::openColumnsMenu(const LayoutRect& anchor, std::optional<luciole::DetailsColumn> column) {
  std::vector<ContextMenuControlEntry> entries{
      {.label = i18n::tr("common.name"), .enabled = false, .checkmark = true, .toggleState = 1, .glyph = "text-caption"}
  };
  for (const auto candidate : m_columns.columnOrder()) {
    entries.push_back(
        {.id = static_cast<int>(candidate) + 1,
         .label = i18n::tr(luciole::detailsColumnLabelKey(candidate)),
         .checkmark = true,
         .toggleState = luciole::detailsColumnVisible(m_columns.columnVisibility(), candidate) ? 1 : 0,
         .glyph = std::string(luciole::detailsColumnGlyph(candidate))}
    );
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(
      {.id = 100,
       .label = i18n::tr("app.menu-controller.show-all-columns"),
       .enabled = m_columns.columnVisibility() != luciole::allDetailsColumns(),
       .glyph = "select-all"}
  );
  entries.push_back(
      {.id = 106,
       .label = i18n::tr("app.menu-controller.reset-column-visibility"),
       .enabled = m_columns.columnVisibility() != luciole::DetailsColumnVisibility{},
       .glyph = "eye"}
  );
  const int left = Style::rtl() ? 1 : -1;
  if (column) {
    entries.push_back({.label = "", .separator = true});
    entries.push_back(
        {.id = 101,
         .label = i18n::tr("app.menu-controller.move-left"),
         .enabled = m_columns.movedColumnOrder(*column, left).has_value(),
         .glyph = "arrow-left"}
    );
    entries.push_back(
        {.id = 102,
         .label = i18n::tr("app.menu-controller.move-right"),
         .enabled = m_columns.movedColumnOrder(*column, -left).has_value(),
         .glyph = "arrow-right"}
    );
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(
      {.id = 103,
       .label = i18n::tr("app.menu-controller.reset-column-order"),
       .enabled = m_columns.columnOrder() != luciole::kDefaultDetailsColumnOrder,
       .glyph = "refresh"}
  );
  const std::size_t widthIndex = column ? static_cast<std::size_t>(*column) + 1 : 0;
  entries.push_back(
      {.id = 104,
       .label = i18n::tr("app.menu-controller.reset-column-width"),
       .enabled = m_columns.columnWidths()[widthIndex] != luciole::kDefaultDetailsColumnWidths[widthIndex],
       .glyph = "text-size"}
  );
  entries.push_back(
      {.id = 105,
       .label = i18n::tr("app.menu-controller.reset-all-column-widths"),
       .enabled = m_columns.columnWidths() != luciole::kDefaultDetailsColumnWidths,
       .glyph = "clear-all"}
  );
  showContextMenu(
      std::move(entries),
      [this, column, left, widthIndex](int id) {
        if (id == 104 || id == 105) {
          auto widths = id == 105 ? luciole::kDefaultDetailsColumnWidths : m_columns.columnWidths();
          widths[widthIndex] = luciole::kDefaultDetailsColumnWidths[widthIndex];
          m_columns.setDetailsColumnWidths(widths);
        } else if ((id == 101 || id == 102) && column) {
          if (const auto order = m_columns.movedColumnOrder(*column, id == 101 ? left : -left)) {
            m_columns.setDetailsColumnOrder(*order);
          }
        } else if (id == 103) {
          m_columns.setDetailsColumnOrder(luciole::kDefaultDetailsColumnOrder);
        } else {
          auto visibility = m_columns.columnVisibility();
          if (id >= 1 && id <= static_cast<int>(luciole::kDetailsColumnCount)) {
            auto& flag = luciole::detailsColumnFlag(visibility, static_cast<luciole::DetailsColumn>(id - 1));
            flag = !flag;
          } else if (id == 100) {
            visibility = luciole::allDetailsColumns();
          } else if (id == 106) {
            visibility = {};
          }
          m_columns.setDetailsColumnVisibility(visibility);
        }
        m_page.focusFileList();
      },
      anchor
  );
}

std::vector<ContextMenuControlEntry> MenuController::sortEntries(const luciole::ActionRequest& request) const {
  std::vector<ContextMenuControlEntry> entries;
  const auto add = [&](Action action, bool radio) { entries.push_back(actionEntry(action, request, radio)); };
  for (const auto action :
       {Action::SortName, Action::SortType, Action::SortSize, Action::SortModified, Action::SortAccessed,
        Action::SortCreated, Action::SortOwner, Action::SortGroup, Action::SortPermissions, Action::SortLocation,
        Action::SortItems}) {
    add(action, true);
  }
  addSeparator(entries);
  add(Action::Ascending, true);
  add(Action::Descending, true);
  addSeparator(entries);
  add(Action::FoldersFirst, false);
  add(Action::HiddenLast, false);
  if (!m_page.choosing()) {
    addSeparator(entries);
    entries.push_back({.label = i18n::tr("browser.action-registry.group-by"), .header = true});
    auto groups = groupEntries(request);
    entries.insert(entries.end(), groups.begin(), groups.end());
  }
  if (m_page.browser().folderView()) {
    addSeparator(entries);
    add(Action::ResetFolderView, false);
  }
  return entries;
}

std::vector<ContextMenuControlEntry> MenuController::groupEntries(const luciole::ActionRequest& request) const {
  std::vector<ContextMenuControlEntry> entries;
  for (const auto action : {Action::GroupNone, Action::GroupType, Action::GroupModified}) {
    entries.push_back(actionEntry(action, request, true));
  }
  return entries;
}

void MenuController::openGroupMenu() {
  const auto request = m_page.actionRequest(false);
  showActionMenu(groupEntries(request), request, true, std::nullopt);
}

void MenuController::showActionMenu(
    std::vector<ContextMenuControlEntry> entries, const luciole::ActionRequest& request, bool back,
    std::optional<LayoutRect> anchor
) {
  if (back) {
    entries.insert(entries.begin(), {actionEntry(Action::MenuBack, request), {.label = "", .separator = true}});
  }
  showContextMenu(
      std::move(entries),
      [this, request](int id) {
        const auto action = luciole::ActionRegistry::fromMenuId(id);
        if (!action) {
          return;
        }
        // Closed first: Back reopens the main menu, and the check below must only see popups the action opened.
        m_page.closePopup();
        m_page.dispatchAction(*action, request);
        if (!m_page.popupSurface() && *action != Action::Search && *action != Action::EditLocation) {
          m_page.focusFileList();
        }
      },
      anchor.value_or(m_page.menuAnchor()), true
  );
}

void MenuController::openSortMenu(std::optional<LayoutRect> anchor) {
  const auto request = m_page.actionRequest(false);
  showActionMenu(sortEntries(request), request, !anchor.has_value(), anchor);
}

void MenuController::openSelectionMenu() {
  const auto request = m_page.actionRequest(false);
  std::vector<ContextMenuControlEntry> entries;
  for (const auto action :
       {Action::SelectAll, Action::InvertSelection, Action::SelectPattern, Action::ClearSelection}) {
    entries.push_back(actionEntry(action, request));
  }
  showActionMenu(std::move(entries), request, true);
}

void MenuController::openMenu() {
  if (m_page.choosing()) {
    return;
  }
  if (m_page.popupSurface() != nullptr) {
    m_page.dismissPopup();
    return;
  }
  std::vector<ContextMenuControlEntry> entries{
      {.id = 9000,
       .label = i18n::tr("app.menu-controller.new-tab"),
       .glyph = "plus",
       .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::NewTab)},
  };
  if (!m_page.settings().singleWindow) {
    entries.push_back(
        {.id = 9001,
         .label = i18n::tr("app.menu-controller.new-window"),
         .glyph = "device-desktop",
         .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::NewWindow)}
    );
  }
  entries.push_back(
      {.id = 9002,
       .label = i18n::tr("app.menu-controller.split-view"),
       .glyph = "columns",
       .shortcut = luciole::keybindShortcutOptionalLabel(luciole::KeybindCommand::SplitView)}
  );
  entries.push_back({.label = "", .separator = true});
  const auto request = m_page.actionRequest(true);
  entries.push_back(actionEntry(Action::Undo, request));
  entries.push_back(actionEntry(Action::Redo, request));
  addSeparator(entries);
  entries.push_back(actionEntry(Action::Search, request));
  for (const auto action : {Action::Grid, Action::List, Action::Miller}) {
    entries.push_back(actionEntry(action, request, true));
  }
  if (m_page.browser().folderView()) {
    entries.push_back(actionEntry(Action::ResetFolderView, request));
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(actionEntry(
      m_page.browser().model().snapshot().status == luciole::DirectoryStatus::Loading ? Action::Stop : Action::Refresh,
      request
  ));
  for (const auto action :
       {Action::SortMenu, Action::GroupMenu, Action::SelectionMenu, Action::ShowHidden, Action::ShowSidebar,
        Action::ShowPreview}) {
    entries.push_back(actionEntry(action, request));
  }
  entries.push_back({.label = "", .separator = true});
  entries.push_back(actionEntry(Action::DiskUsage, request));
  entries.push_back(actionEntry(Action::Operations, request));
  entries.push_back(actionEntry(Action::Settings, request));
  entries.push_back(actionEntry(Action::KeyboardShortcuts, request));
  entries.push_back(actionEntry(Action::About, request));
  showContextMenu(
      std::move(entries),
      [this, request](int id) {
        if (id >= 9000) {
          m_page.requestWorkspace(
              id == 9000       ? WorkspaceCommand::NewTab
                  : id == 9001 ? WorkspaceCommand::NewWindow
                               : WorkspaceCommand::Split,
              std::nullopt, std::nullopt
          );
        } else if (const auto action = luciole::ActionRegistry::fromMenuId(id)) {
          m_page.dispatchAction(*action, request);
        }
      },
      m_page.menuAnchor(), true
  );
}
