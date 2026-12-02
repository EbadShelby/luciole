#include "browser/action_registry.h"

#include "fs/archive_type.h"
#include "fs/entry_access.h"
#include "fs/transfer_types.h"

#include <algorithm>
#include <array>

namespace {
  using A = luciole::BrowserAction;
  using K = luciole::KeybindCommand;
  using S = luciole::ActionScope;
  using C = luciole::ActionContext;
  using R = luciole::ActionRequest;
  using State = luciole::ActionState;
  using luciole::DirectoryEntry;
  using luciole::FileType;

  State unavailable(std::string_view reason) { return {.enabled = false, .reasonKey = reason}; }
  State require(bool ok, std::string_view reason) { return ok ? State{} : unavailable(reason); }
  State checked(bool on) { return {.enabled = true, .reasonKey = {}, .checked = on ? 1 : 0}; }

  bool single(const R& r) { return r.targets.size() == 1; }
  // Rules run after ActionRegistry::current() verified every target still resolves.
  template <class Predicate> bool all(const C& c, const R& r, Predicate predicate) {
    return std::ranges::all_of(r.targets, [&](const auto& target) { return predicate(*c.model.entry(target.id)); });
  }
  bool ready(const C& c) {
    const auto status = c.model.snapshot().status;
    return status == luciole::DirectoryStatus::Ready || status == luciole::DirectoryStatus::Loading;
  }
  bool native(const R& r) { return r.folder && r.folder->nativePath().has_value(); }
  State writable(const C& c) {
    if (c.operationsBusy) {
      return unavailable("browser.action-registry.another-file-operation-is-still-finishing");
    }
    if (c.model.snapshot().metadata.filesystem.readOnly == true) {
      return unavailable("browser.action-registry.filesystem-is-read-only");
    }
    return {};
  }
  State openFolder(const C& c, const R&) {
    return require(c.model.snapshot().location.has_value(), "browser.action-registry.open-folder-first");
  }
  State resetFolderView(const C& c, const R& r) {
    if (!c.folderViews) {
      return unavailable("browser.action-registry.per-folder-views-are-off-in");
    }
    if (!r.folder) {
      return unavailable("browser.action-registry.open-folder-first");
    }
    return require(c.folderViewCustomized, "browser.action-registry.this-folder-already-uses-default-view");
  }
  State groupingState(const C& c, luciole::Grouping grouping) {
    if (c.viewMode == luciole::ViewMode::Miller) {
      return unavailable("browser.action-registry.grouping-requires-list-or-grid");
    }
    return checked(c.model.sort().grouping == grouping);
  }
  State visibleRows(const C& c, const R&) {
    return require(!c.model.rows().empty(), "browser.action-registry.there-are-no-visible-items");
  }
  State clipboard(const C& c, const R&) {
    return require(c.clipboardAvailable, "browser.action-registry.application-clipboard-is-unavailable");
  }
  State folderClipboard(const C& c, const R& r) {
    if (!r.folder) {
      return unavailable("browser.action-registry.open-folder-first");
    }
    return clipboard(c, r);
  }
  State trashItems(const C& c, const R& r, bool restore);
  State fileClipboard(const C& c, const R& r, bool cut) {
    if (!c.clipboardAvailable) {
      return unavailable("browser.action-registry.application-clipboard-is-unavailable");
    }
    if (cut && r.folder && r.folder->isTrash()) {
      return trashItems(c, r, false);
    }
    if (!all(c, r, [&](const DirectoryEntry& entry) {
          const auto location = entry.location();
          return (transferLocationSupported(location) || transferDeviceSource(location))
              && ((entry.symlink && location.isNative()) || entry.access.read.value_or(true))
              && (entry.type == FileType::Directory || entry.type == FileType::Regular || entry.symlink)
              && (!cut || (entry.access.rename != false && entry.access.remove != false));
        })) {
      return unavailable("browser.action-registry.select-accessible-local-or-supported-remote");
    }
    return {};
  }
  State createItem(const C& c, const R& r) {
    if ((!native(r) && !(r.folder && r.folder->isAdmin())) || !c.query.empty() || !ready(c)) {
      return unavailable("browser.action-registry.open-available-native-folder-first");
    }
    if (c.model.snapshot().metadata.access.write == false) {
      return unavailable("browser.action-registry.writing-to-this-folder-is-not");
    }
    return writable(c);
  }
  State paste(const C& c, const R& r) {
    if (!c.clipboardAvailable || (!c.clipboardHasFiles && !c.clipboardHasImage)) {
      return unavailable("browser.action-registry.clipboard-has-no-files-or-image");
    }
    if (r.folder && r.folder->isDeviceRoot() && r.folder->uri().starts_with("mtp:")) {
      return unavailable("browser.action-registry.open-storage-on-phone-first");
    }
    if (!r.folder || !transferDestinationSupported(*r.folder) || !c.query.empty() || !ready(c)) {
      return unavailable("browser.action-registry.open-available-local-or-supported-remote");
    }
    // A pasted image is saved through local files only.
    if (transferDeviceDestination(*r.folder) && !c.clipboardHasFiles) {
      return unavailable("browser.action-registry.images-can-only-be-pasted-into");
    }
    if (c.model.snapshot().metadata.access.write == false || c.model.snapshot().metadata.filesystem.readOnly == true) {
      return unavailable("browser.action-registry.writing-to-this-folder-is-not");
    }
    return writable(c);
  }
  State renameOrTrash(const C& c, const R& r, bool rename) {
    if (const auto state = writable(c); !state.enabled) {
      return state;
    }
    if (rename && !single(r)) {
      if (r.targets.size() > 4096) {
        return unavailable("browser.action-registry.select-at-most-4096-items-for");
      }
      const auto parent = r.targets.front().location.parent();
      if (!parent || !all(c, r, [&](const DirectoryEntry& entry) {
            const auto other = entry.location().parent();
            return entry.identity().has_value() && other && *parent == *other;
          })) {
        return unavailable("browser.action-registry.batch-rename-requires-identified-items-from");
      }
    }
    if (!all(c, r, [&](const DirectoryEntry& entry) {
          return entry.location().nativePath().has_value() || (rename && single(r) && entry.location().isAdmin());
        })) {
      return unavailable("browser.action-registry.this-operation-currently-supports-native-files");
    }
    if (!rename && (!ready(c) || r.targets.size() > 4096)) {
      return unavailable("browser.action-registry.select-at-most-4096-native-items");
    }
    if (!all(c, r, [&](const DirectoryEntry& entry) {
          return (rename ? entry.access.rename : entry.access.trash).value_or(true);
        })) {
      return unavailable("browser.action-registry.provider-does-not-permit-this-operation");
    }
    return {};
  }
  State emptyTrash(const C& c, const R&) {
    if (!c.canEmptyTrash || c.operationsBusy) {
      return unavailable("browser.action-registry.trash-is-unavailable-or-another-operation");
    }
    const auto& snapshot = c.model.snapshot();
    // Search results and other folders cannot establish whether the whole Trash is empty.
    if (snapshot.location == luciole::Location::trash() && c.query.empty()) {
      if (snapshot.status == luciole::DirectoryStatus::Loading) {
        return unavailable("browser.action-registry.wait-until-trash-has-finished-loading");
      }
      if (snapshot.status != luciole::DirectoryStatus::Ready) {
        return unavailable("browser.action-registry.trash-is-unavailable");
      }
      return require(!snapshot.entries.empty(), "browser.action-registry.trash-is-already-empty");
    }
    return {};
  }
  State trashItems(const C& c, const R& r, bool restore) {
    if (const auto state = writable(c); !state.enabled) {
      return state;
    }
    if (r.folder != luciole::Location::trash() || !c.query.empty() || !ready(c)) {
      return unavailable("browser.action-registry.select-items-directly-in-trash-first");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) {
          const auto location = entry.location();
          const auto parent = location.parent();
          return location.isTrash()
              && parent
              && *parent == luciole::Location::trash()
              && entry.identity().has_value()
              && entry.access.remove.value_or(true);
        })) {
      return unavailable("browser.action-registry.these-items-cannot-be-changed-by");
    }
    if (restore && !all(c, r, [](const DirectoryEntry& entry) {
          return entry.trashInfo().original && entry.trashInfo().original->nativePath().has_value();
        })) {
      return unavailable("browser.action-registry.original-location-is-unavailable-for-one");
    }
    return {};
  }
  bool extractableArchive(const DirectoryEntry& entry) {
    return entry.type == FileType::Regular
        && !entry.symlink
        && entry.location().nativePath().has_value()
        && entry.access.read.value_or(true)
        && luciole::isSupportedArchive(entry.location(), entry.contentType.value_or(""));
  }
  bool compressible(const DirectoryEntry& entry) {
    return entry.location().nativePath().has_value()
        && entry.access.read.value_or(true)
        && (entry.type == FileType::Regular || entry.type == FileType::Directory || entry.symlink);
  }
  bool extractableArchives(const C& c, const R& r) { return !r.targets.empty() && all(c, r, extractableArchive); }
  // A Recent item counts as the archive it stands for, so opening one browses it as in its own folder.
  bool browsableArchive(const C& c, const R& r) {
    return single(r) && all(c, r, [](const DirectoryEntry& entry) {
             return extractableArchive(entry.recentTarget() ? entry.atRecentTarget() : entry);
           });
  }
  State archive(const C& c, const R& r, bool compress) {
    if (c.operationsBusy) {
      return unavailable("browser.action-registry.another-file-operation-is-still-finishing");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return entry.location().nativePath().has_value() && entry.access.read.value_or(true);
        })) {
      return unavailable("browser.action-registry.archives-require-readable-native-items");
    }
    if (compress) {
      if (!all(c, r, [](const DirectoryEntry& entry) {
            return entry.type == FileType::Regular || entry.type == FileType::Directory || entry.symlink;
          })) {
        return unavailable("browser.action-registry.special-files-cannot-be-compressed");
      }
    } else if (!extractableArchives(c, r)) {
      return unavailable("browser.action-registry.select-readable-native-archives");
    }
    return {};
  }
  State extract(const C& c, const R& r) { return archive(c, r, false); }
  State open(const C& c, const R& r) {
    if (!single(r) && !all(c, r, [](const DirectoryEntry& entry) { return entry.type == FileType::Regular; })) {
      return unavailable("browser.action-registry.open-folders-individually");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return !entry.location().isTrash() || (entry.type == FileType::Directory && !entry.symlink);
        })) {
      return unavailable("browser.action-registry.restore-this-item-before-opening-it");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) { return entry.access.read.value_or(true); })) {
      return unavailable("browser.action-registry.reading-this-item-is-not-permitted");
    }
    return {};
  }
  State runProgram(const C& c, const R& r) {
    if (!single(r) || c.operationsBusy) {
      return unavailable("browser.action-registry.select-one-program-and-wait-for");
    }
    const auto* item = c.model.entry(r.targets.front().id);
    // A Recent item runs the file it stands for.
    const auto standIn = item->recentTarget() ? std::optional(item->atRecentTarget()) : std::nullopt;
    const auto* entry = standIn ? &*standIn : item;
    const auto location = entry->location();
    if (!location.isNative() || location.isTrash() || (entry->type != FileType::Regular && !entry->symlink)) {
      return unavailable("browser.action-registry.run-requires-native-program-outside-trash");
    }
    return require(
        location.basename().value_or("").ends_with(".desktop") || entry->access.execute != false,
        "browser.action-registry.allow-executing-this-file-in-properties"
    );
  }
  State scripts(const C& c, const R& r) {
    if (!r.folder || !r.folder->isNative() || r.folder->isTrash() || c.operationsBusy) {
      return unavailable("browser.action-registry.scripts-require-native-folder-outside-trash");
    }
    return require(
        std::ranges::all_of(
            r.targets, [](const auto& target) { return target.location.isNative() && !target.location.isTrash(); }
        ),
        "browser.action-registry.scripts-currently-accept-native-files-outside"
    );
  }
  State containing(const C&, const R& r) {
    return require(single(r), "browser.action-registry.select-exactly-one-item");
  }
  State linkTarget(const C& c, const R& r) {
    return require(
        single(r) && c.model.entry(r.targets.front().id)->symlink && !r.targets.front().location.isTrash(),
        "browser.action-registry.select-one-link"
    );
  }
  State originalLocation(const C& c, const R& r) {
    if (!single(r)) {
      return unavailable("browser.action-registry.select-exactly-one-item");
    }
    return require(
        c.model.entry(r.targets.front().id)->trashInfo().original.has_value(),
        "browser.action-registry.original-location-is-unavailable"
    );
  }
  State pin(const C& c, const R& r, bool unpin) {
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return entry.type == FileType::Directory
              && !entry.location().isTrash()
              && entry.location() != luciole::Location::network();
        })) {
      return unavailable("browser.action-registry.only-folders-outside-trash-can-be");
    }
    if (!c.pinsEditable) {
      return unavailable("browser.action-registry.reload-valid-pins-before-editing-them");
    }
    const bool any = c.pinned
        && std::ranges::any_of(r.targets, [&](const auto& target) { return c.pinned(target.location) == unpin; });
    return require(
        any,
        unpin ? "browser.action-registry.these-folders-are-not-pinned"
              : "browser.action-registry.these-folders-are-already-pinned"
    );
  }
  State pinCurrent(const C& c, const R& r, bool unpin) {
    if (!r.folder || r.folder->isTrash() || *r.folder == luciole::Location::network()) {
      return unavailable("browser.action-registry.this-location-cannot-be-pinned");
    }
    if (!c.pinsEditable) {
      return unavailable("browser.action-registry.reload-valid-pins-before-editing-them");
    }
    return require(c.pinned && c.pinned(*r.folder) == unpin, "browser.action-registry.pin-state-changed");
  }
  State terminal(const C& c, const R& r) {
    if (!c.terminalAvailable) {
      return unavailable("browser.action-registry.no-terminal-is-available-check-settings");
    }
    if (!native(r) || r.folder->isTrash()) {
      return unavailable("browser.action-registry.terminals-require-native-folder");
    }
    return require(
        c.model.snapshot().metadata.access.execute != false, "browser.action-registry.access-to-this-folder-is-not"
    );
  }
  State targetTerminal(const C& c, const R& r) {
    if (!c.terminalAvailable) {
      return unavailable("browser.action-registry.no-terminal-is-available-check-settings");
    }
    return require(
        single(r)
            && all(
                c, r,
                [](const DirectoryEntry& entry) {
                  return entry.type == FileType::Directory
                      && entry.location().nativePath().has_value()
                      && entry.access.execute.value_or(true);
                }
            ),
        "browser.action-registry.select-one-accessible-native-folder"
    );
  }
  State createLink(const C& c, const R& r) {
    if (c.operationsBusy) {
      return unavailable("browser.action-registry.another-file-operation-is-still-finishing");
    }
    return require(
        single(r)
            && all(
                c, r,
                [](const DirectoryEntry& entry) {
                  const auto location = entry.location();
                  return location.nativePath().has_value()
                      && !location.isTrash()
                      && entry.identity().has_value()
                      && (entry.type == FileType::Regular
                          || entry.type == FileType::Directory
                          || entry.type == FileType::Symlink);
                }
            ),
        "browser.action-registry.select-one-native-file-folder-or"
    );
  }
  State openWith(const C& c, const R& r) {
    return require(
        !r.targets.empty()
            && all(
                c, r,
                [](const DirectoryEntry& entry) {
                  return (entry.type == FileType::Regular || entry.type == FileType::Directory)
                      && !entry.symlink
                      && entry.access.read != false;
                }
            ),
        "browser.action-registry.select-readable-files-or-folders"
    );
  }
  State recentList(const C& c, const R& r) {
    if (!r.folder || *r.folder != luciole::Location::recent()) {
      return unavailable("browser.action-registry.open-recent-first");
    }
    return require(c.canEditRecent, "browser.action-registry.recent-list-is-still-being-updated");
  }
  State removeFromRecent(const C& c, const R& r) {
    if (const auto state = recentList(c, r); !state.enabled) {
      return state;
    }
    return require(
        r.query.empty() && all(c, r, [](const DirectoryEntry& entry) { return entry.recentTarget() != nullptr; }),
        "browser.action-registry.select-recent-items"
    );
  }
  State clearRecent(const C& c, const R& r) {
    if (const auto state = recentList(c, r); !state.enabled) {
      return state;
    }
    return require(!c.model.snapshot().entries.empty(), "browser.action-registry.recent-is-already-empty");
  }
  // In Recent, archive actions judge each item's file, which is what they then read and write beside.
  State recentArchive(A action, const C& c, const R& r) {
    if (c.operationsBusy) {
      return unavailable("browser.action-registry.another-file-operation-is-still-finishing");
    }
    const auto files = [&](bool (*predicate)(const DirectoryEntry&)) {
      return all(c, r, [&](const DirectoryEntry& entry) { return predicate(entry.atRecentTarget()); });
    };
    if (action == A::Compress) {
      return require(files(compressible), "browser.action-registry.archives-require-readable-native-items");
    }
    if (action == A::BrowseArchive && !single(r)) {
      return unavailable("browser.action-registry.select-one-archive-to-browse");
    }
    return require(files(extractableArchive), "browser.action-registry.select-readable-native-archives");
  }
  // Recent lists files kept elsewhere: these actions work on each item's file, and the rest would act on the list.
  State recentFiles(A action, const C& c, const R& r) {
    if (!all(c, r, [](const DirectoryEntry& entry) { return entry.recentTarget() != nullptr; })) {
      return unavailable("browser.action-registry.this-recent-item-no-longer-names");
    }
    const auto files = [&](auto predicate) {
      return all(c, r, [&](const DirectoryEntry& entry) { return predicate(*entry.recentTarget(), entry); });
    };
    switch (action) {
    case A::Open:
      return open(c, r);
    case A::OpenWith:
      return openWith(c, r);
    case A::ContainingFolder:
      return containing(c, r);
    case A::CopyFiles:
      if (!c.clipboardAvailable) {
        return unavailable("browser.action-registry.application-clipboard-is-unavailable");
      }
      return require(
          files([](const luciole::Location& file, const DirectoryEntry& entry) {
            return transferLocationSupported(file)
                && (entry.type == FileType::Directory || entry.type == FileType::Regular);
          }),
          "browser.action-registry.select-local-or-supported-remote-files"
      );
    case A::CopyTargetPath:
    case A::CopyTargetUri:
      return clipboard(c, r);
    case A::Compress:
    case A::ExtractHere:
    case A::ExtractTo:
    case A::BrowseArchive:
      return recentArchive(action, c, r);
    case A::RunProgram:
      return runProgram(c, r);
    case A::RunInTerminal:
      if (const auto state = runProgram(c, r); !state.enabled) {
        return state;
      }
      return require(
          c.terminalAvailable && !files([](const luciole::Location& file, const DirectoryEntry&) {
            return file.basename().value_or("").ends_with(".desktop");
          }),
          "browser.action-registry.run-in-terminal-requires-xdg-terminal"
      );
    default:
      return {};
    }
  }
  bool sortField(const C& c, luciole::SortField field) { return c.model.sort().field == field; }

  constexpr auto kActions = std::to_array<luciole::ActionDefinition>({
      {.action = A::Back,
       .labelKey = "common.back",
       .glyph = "arrow-left",
       .keybind = K::Back,
       .rule = [](const C& c,
                  const R&) { return require(c.canBack, "browser.action-registry.there-is-no-previous-folder"); }},
      {.action = A::Forward,
       .labelKey = "common.forward",
       .glyph = "arrow-right",
       .keybind = K::Forward,
       .rule = [](const C& c,
                  const R&) { return require(c.canForward, "browser.action-registry.there-is-no-next-folder"); }},
      {.action = A::Up,
       .labelKey = "browser.action-registry.parent-folder",
       .glyph = "arrow-up",
       .keybind = K::Up,
       .rule = [](const C& c,
                  const R&) { return require(c.canUp, "browser.action-registry.this-location-has-no-parent-folder"); }},
      {.action = A::Home, .labelKey = "browser.action-registry.home", .glyph = "home", .keybind = K::HomeFolder},
      {.action = A::Root, .labelKey = "common.file-system", .glyph = "folders"},
      {.action = A::Refresh,
       .labelKey = "browser.action-registry.refresh",
       .glyph = "refresh",
       .keybind = K::Refresh,
       .rule = openFolder},
      {.action = A::Stop,
       .labelKey = "browser.action-registry.stop-loading",
       .glyph = "player-stop",
       .rule =
           [](const C& c, const R&) {
             return require(
                 c.model.snapshot().status == luciole::DirectoryStatus::Loading,
                 "browser.action-registry.nothing-is-loading"
             );
           }},
      {.action = A::EditLocation,
       .labelKey = "browser.action-registry.edit-location",
       .glyph = "pencil",
       .keybind = K::EditLocation},
      {.action = A::Search,
       .labelKey = "browser.action-registry.search-files",
       .glyph = "search",
       .keybind = K::Search,
       .rule = openFolder},
      {.action = A::Grid,
       .labelKey = "browser.action-registry.grid-view",
       .glyph = "layout-grid",
       .keybind = K::ViewGrid,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::Grid); }},
      {.action = A::List,
       .labelKey = "browser.action-registry.list-view",
       .glyph = "layout-list",
       .keybind = K::ViewList,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::List); }},
      {.action = A::Miller,
       .labelKey = "browser.action-registry.column-view",
       .glyph = "columns-3",
       .keybind = K::ViewMiller,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::Miller); }},
      {.action = A::ShowHidden,
       .labelKey = "browser.action-registry.show-hidden-files",
       .glyph = "eye",
       .keybind = K::ToggleHidden,
       .rule = [](const C& c, const R&) { return checked(c.model.filter().showHidden); }},
      {.action = A::ShowSidebar,
       .labelKey = "browser.action-registry.show-sidebar",
       .glyph = "layout-sidebar",
       .keybind = K::ToggleSidebar,
       .rule = [](const C& c, const R&) { return checked(c.showSidebar); }},
      {.action = A::ShowPreview,
       .labelKey = "browser.action-registry.show-preview",
       .glyph = "eye-filled",
       .keybind = K::TogglePreview,
       .rule = [](const C& c, const R&) { return checked(c.showPreview); }},
      {.action = A::QuickPreview,
       .labelKey = "browser.action-registry.preview",
       .glyph = "eye",
       .keybind = K::QuickPreview,
       .scope = S::Targets,
       .rule = [](const C&,
                  const R& r) { return require(single(r), "browser.action-registry.select-one-item-to-preview"); }},
      {.action = A::OpenWith,
       .labelKey = "browser.action-registry.open-with",
       .glyph = "external-link",
       .scope = S::Targets,
       .rule = openWith},
      {.action = A::SortName,
       .labelKey = "common.name",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Name),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Name)); }},
      {.action = A::SortType,
       .labelKey = "common.type",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Type),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Type)); }},
      {.action = A::SortSize,
       .labelKey = "common.size",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Size),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Size)); }},
      {.action = A::SortModified,
       .labelKey = "common.modified",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Modified),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Modified)); }},
      {.action = A::SortAccessed,
       .labelKey = "common.accessed",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Accessed),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Accessed)); }},
      {.action = A::SortCreated,
       .labelKey = "common.created",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Created),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Created)); }},
      {.action = A::SortOwner,
       .labelKey = "common.owner",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Owner),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Owner)); }},
      {.action = A::SortGroup,
       .labelKey = "common.group",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Group),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Group)); }},
      {.action = A::SortPermissions,
       .labelKey = "common.permissions",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Permissions),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Permissions)); }},
      {.action = A::SortLocation,
       .labelKey = "common.location",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Location),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Location)); }},
      {.action = A::SortItems,
       .labelKey = "common.items",
       .glyph = luciole::sortFieldGlyph(luciole::SortField::Items),
       .rule = [](const C& c, const R&) { return checked(sortField(c, luciole::SortField::Items)); }},
      {.action = A::Ascending,
       .labelKey = "browser.action-registry.ascending",
       .glyph = "sort-ascending",
       .rule = [](const C& c, const R&) { return checked(!c.model.sort().descending); }},
      {.action = A::Descending,
       .labelKey = "browser.action-registry.descending",
       .glyph = "sort-descending",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().descending); }},
      {.action = A::FoldersFirst,
       .labelKey = "browser.action-registry.folders-first",
       .glyph = "folders",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().directoriesFirst); }},
      {.action = A::HiddenLast,
       .labelKey = "browser.action-registry.hidden-last",
       .glyph = "eye-off",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().hiddenLast); }},
      {.action = A::GroupNone,
       .labelKey = "browser.action-registry.group-none",
       .glyph = "list",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::None); }},
      {.action = A::GroupType,
       .labelKey = "common.type",
       .glyph = "category",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::Type); }},
      {.action = A::GroupModified,
       .labelKey = "browser.action-registry.group-modified",
       .glyph = "calendar",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::Modified); }},
      {.action = A::ResetFolderView,
       .labelKey = "browser.action-registry.use-default-view-for-this-folder",
       .glyph = "refresh",
       .scope = S::Location,
       .rule = resetFolderView},
      {.action = A::Open,
       .labelKey = "common.open",
       .glyph = "folder-open",
       .keybind = K::Open,
       .scope = S::Targets,
       .rule = open},
      {.action = A::ContainingFolder,
       .labelKey = "browser.action-registry.show-in-containing-folder",
       .glyph = "focus-2",
       .scope = S::Targets,
       .rule = containing},
      {.action = A::OriginalLocation,
       .labelKey = "browser.action-registry.show-original-location",
       .glyph = "arrow-back",
       .scope = S::Targets,
       .rule = originalLocation},
      {.action = A::ShowLinkTarget,
       .labelKey = "browser.action-registry.show-link-target",
       .glyph = "link",
       .scope = S::Targets,
       .rule = linkTarget},
      {.action = A::Pin,
       .labelKey = "browser.action-registry.pin-to-sidebar",
       .glyph = "pin",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return pin(c, r, false); }},
      {.action = A::Unpin,
       .labelKey = "browser.action-registry.unpin",
       .glyph = "pinned-off",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return pin(c, r, true); }},
      {.action = A::CutFiles,
       .labelKey = "browser.action-registry.cut",
       .glyph = "scissors",
       .keybind = K::Cut,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return fileClipboard(c, r, true); }},
      {.action = A::CopyFiles,
       .labelKey = "browser.action-registry.copy",
       .glyph = "copy",
       .keybind = K::Copy,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return fileClipboard(c, r, false); }},
      {.action = A::PasteFiles,
       .labelKey = "browser.action-registry.paste",
       .glyph = "clipboard",
       .keybind = K::Paste,
       .scope = S::Location,
       .rule = paste},
      {.action = A::Rename,
       .labelKey = "browser.action-registry.rename",
       .glyph = "pencil",
       .keybind = K::Rename,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return renameOrTrash(c, r, true); }},
      {.action = A::CreateLink,
       .labelKey = "browser.action-registry.create-link",
       .glyph = "link-plus",
       .scope = S::Targets,
       .rule = createLink},
      {.action = A::Trash,
       .labelKey = "browser.action-registry.move-to-trash",
       .glyph = "trash",
       .keybind = K::Trash,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return renameOrTrash(c, r, false); }},
      {.action = A::Restore,
       .labelKey = "browser.action-registry.restore",
       .glyph = "restore",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return trashItems(c, r, true); }},
      {.action = A::DeletePermanently,
       .labelKey = "browser.action-registry.delete-permanently",
       .glyph = "trash-x",
       .keybind = K::DeletePermanently,
       .scope = S::Targets,
       .destructive = true,
       .rule =
           [](const C& c, const R& r) {
             if (r.folder && r.folder->isTrash()) {
               return trashItems(c, r, false);
             }
             if (const auto state = writable(c); !state.enabled) {
               return state;
             }
             return require(
                 ready(c)
                     && r.targets.size() <= 4096
                     && all(
                         c, r,
                         [](const DirectoryEntry& entry) {
                           const auto location = entry.location();
                           return (location.isNative() || location.isAdmin())
                               && location.parent().has_value()
                               && entry.access.remove != false;
                         }
                     ),
                 "browser.action-registry.select-deletable-native-items-outside-trash"
             );
           }},
      {.action = A::Properties,
       .labelKey = "common.properties",
       .glyph = "info-circle",
       .keybind = K::Properties,
       .scope = S::Targets},
      {.action = A::Compress,
       .labelKey = "browser.action-registry.compress",
       .glyph = "archive",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return archive(c, r, true); }},
      {.action = A::ExtractHere,
       .labelKey = "browser.action-registry.extract-here",
       .glyph = "file-export",
       .scope = S::Targets,
       .rule = extract},
      {.action = A::ExtractTo,
       .labelKey = "browser.action-registry.extract-to",
       .glyph = "file-export",
       .scope = S::Targets,
       .rule = extract},
      {.action = A::BrowseArchive,
       .labelKey = "browser.action-registry.browse-archive",
       .glyph = "folder-open",
       .scope = S::Targets,
       .rule =
           [](const C& c, const R& r) {
             return single(r) ? extract(c, r) : unavailable("browser.action-registry.select-one-archive-to-browse");
           }},
      {.action = A::CreateFolder,
       .labelKey = "browser.action-registry.new-folder",
       .glyph = "folder-plus",
       .keybind = K::CreateFolder,
       .scope = S::Location,
       .rule = createItem},
      {.action = A::CreateFile,
       .labelKey = "browser.action-registry.empty-file",
       .glyph = "file-plus",
       .keybind = K::CreateFile,
       .scope = S::Location,
       .rule = createItem},
      {.action = A::NewDocument,
       .labelKey = "browser.action-registry.new-document",
       .glyph = "template",
       .scope = S::Location,
       .rule = createItem},
      {.action = A::PinCurrent,
       .labelKey = "browser.action-registry.pin-this-folder-to-sidebar",
       .glyph = "pin",
       .scope = S::Location,
       .rule = [](const C& c, const R& r) { return pinCurrent(c, r, false); }},
      {.action = A::UnpinCurrent,
       .labelKey = "browser.action-registry.unpin-this-folder",
       .glyph = "pinned-off",
       .scope = S::Location,
       .rule = [](const C& c, const R& r) { return pinCurrent(c, r, true); }},
      {.action = A::ReloadPins,
       .labelKey = "browser.action-registry.reload-pins",
       .glyph = "refresh",
       .rule = [](const C& c,
                  const R&) { return require(!c.pinsBusy, "browser.action-registry.pins-are-being-saved"); }},
      {.action = A::EmptyTrash,
       .labelKey = "browser.action-registry.empty-trash",
       .glyph = "trash-x",
       .destructive = true,
       .rule = emptyTrash},
      {.action = A::RemoveFromRecent,
       .labelKey = "browser.action-registry.remove-from-recent",
       .glyph = "eraser",
       .scope = S::Targets,
       .rule = removeFromRecent},
      {.action = A::ClearRecent,
       .labelKey = "browser.action-registry.clear-recent",
       .glyph = "clear-all",
       .scope = S::Location,
       .destructive = true,
       .rule = clearRecent},
      {.action = A::SelectAll,
       .labelKey = "browser.action-registry.select-all",
       .glyph = "select-all",
       .keybind = K::SelectAll,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::InvertSelection,
       .labelKey = "browser.action-registry.invert-selection",
       .glyph = "arrows-cross",
       .keybind = K::InvertSelection,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::SelectPattern,
       .labelKey = "browser.action-registry.select-by-pattern",
       .glyph = "filter",
       .keybind = K::SelectPattern,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::ClearSelection,
       .labelKey = "browser.action-registry.clear-selection",
       .glyph = "clear-all",
       .keybind = K::ClearSelection,
       .scope = S::Selection},
      {.action = A::Settings,
       .labelKey = "browser.action-registry.settings",
       .glyph = "settings",
       .keybind = K::Settings},
      {.action = A::About, .labelKey = "browser.action-registry.about-luciole", .glyph = "info-circle"},
      {.action = A::MenuBack, .labelKey = "common.back", .glyph = "arrow-left"},
      {.action = A::SortMenu, .labelKey = "browser.action-registry.sort", .glyph = "arrows-sort"},
      {.action = A::GroupMenu,
       .labelKey = "browser.action-registry.group-by",
       .glyph = "category",
       .rule =
           [](const C& c, const R&) {
             return c.viewMode == luciole::ViewMode::Miller
                 ? unavailable("browser.action-registry.grouping-requires-list-or-grid")
                 : State{};
           }},
      {.action = A::SelectionMenu, .labelKey = "browser.action-registry.selection", .glyph = "select-all"},
      {.action = A::CopyPath,
       .labelKey = "browser.action-registry.copy-folder-path",
       .glyph = "file-text",
       .scope = S::Location,
       .rule = folderClipboard},
      {.action = A::CopyUri,
       .labelKey = "browser.action-registry.copy-folder-uri",
       .glyph = "link",
       .scope = S::Location,
       .rule = folderClipboard},
      {.action = A::Terminal,
       .labelKey = "browser.action-registry.open-terminal-here",
       .glyph = "terminal-2",
       .keybind = K::Terminal,
       .scope = S::Location,
       .rule = terminal},
      {.action = A::CopyTargetPath,
       .labelKey = "browser.action-registry.copy-path",
       .glyph = "file-text",
       .keybind = K::CopyTargetPath,
       .scope = S::Targets,
       .rule = clipboard},
      {.action = A::CopyTargetUri,
       .labelKey = "browser.action-registry.copy-uri",
       .glyph = "link",
       .keybind = K::CopyTargetUri,
       .scope = S::Targets,
       .rule = clipboard},
      {.action = A::RunProgram,
       .labelKey = "browser.action-registry.run-as-program",
       .glyph = "player-play",
       .scope = S::Targets,
       .rule = runProgram},
      {.action = A::RunInTerminal,
       .labelKey = "browser.action-registry.run-in-terminal",
       .glyph = "terminal-2",
       .scope = S::Targets,
       .rule =
           [](const C& c, const R& r) {
             const auto state = runProgram(c, r);
             if (!state.enabled) {
               return state;
             }
             return require(
                 c.terminalAvailable && !r.targets.front().location.basename().value_or("").ends_with(".desktop"),
                 "browser.action-registry.run-in-terminal-requires-xdg-terminal"
             );
           }},
      {.action = A::Scripts,
       .labelKey = "browser.action-registry.scripts",
       .glyph = "script",
       .scope = S::Selection,
       .rule = scripts},
      {.action = A::Undo,
       .labelKey = "common.undo",
       .glyph = "rotate",
       .keybind = K::Undo,
       .rule =
           [](const C& c, const R&) {
             return require(c.canUndo && !c.operationsBusy, "browser.action-registry.no-file-operation-can-be-undone");
           }},
      {.action = A::Redo,
       .labelKey = "common.redo",
       .glyph = "rotate-clockwise",
       .keybind = K::Redo,
       .rule =
           [](const C& c, const R&) {
             return require(c.canRedo && !c.operationsBusy, "browser.action-registry.no-file-operation-can-be-redone");
           }},
      {.action = A::Operations, .labelKey = "browser.action-registry.file-operations", .glyph = "list-check"},
      {.action = A::TargetTerminal,
       .labelKey = "browser.action-registry.open-in-terminal",
       .glyph = "terminal-2",
       .scope = S::Targets,
       .rule = targetTerminal},
      {.action = A::OpenAdmin,
       .labelKey = "browser.action-registry.open-as-administrator",
       .glyph = "shield-lock",
       .keybind = K::AdministratorAccess,
       .scope = S::Targets,
       .rule =
           [](const C& c, const R& r) {
             return require(
                 single(r)
                     && !c.operationsBusy
                     && all(
                         c, r,
                         [](const DirectoryEntry& entry) {
                           return entry.type == FileType::Directory
                               && !entry.symlink
                               && entry.location().administratorLocation().has_value();
                         }
                     ),
                 "browser.action-registry.select-one-local-folder-and-wait"
             );
           }},
      {.action = A::OpenCurrentAdmin,
       .labelKey = "browser.action-registry.open-as-administrator",
       .glyph = "shield-lock",
       .keybind = K::AdministratorAccess,
       .scope = S::Location,
       .rule =
           [](const C& c, const R& r) {
             return require(
                 r.folder && r.folder->administratorLocation() && !c.operationsBusy,
                 "browser.action-registry.open-local-folder-and-wait-for"
             );
           }},
      {.action = A::LeaveAdmin,
       .labelKey = "browser.action-registry.return-to-normal-access",
       .glyph = "shield-off",
       .keybind = K::AdministratorAccess,
       .scope = S::Location,
       .rule =
           [](const C&, const R& r) {
             return require(
                 r.folder && r.folder->isAdmin(), "browser.action-registry.this-folder-is-already-open-with"
             );
           }},
      {.action = A::DiskUsage,
       .labelKey = "browser.action-registry.disk-usage",
       .glyph = "chart-pie",
       .scope = S::Location,
       .rule =
           [](const C&, const R& r) {
             return require(
                 r.folder
                     && r.folder->isNative()
                     && !r.folder->isTrash()
                     && !r.folder->isRecent()
                     && *r.folder != luciole::Location::network(),
                 "browser.action-registry.disk-usage-requires-local-folder"
             );
           }},
      {.action = A::KeyboardShortcuts,
       .labelKey = "browser.action-registry.keyboard-shortcuts",
       .glyph = "keyboard",
       .keybind = K::KeyboardShortcuts},
  });
  static_assert(luciole::actionTableInOrder(kActions));
} // namespace

std::span<const luciole::ActionDefinition> luciole::ActionRegistry::definitions() { return kActions; }
const luciole::ActionDefinition& luciole::ActionRegistry::definition(BrowserAction action) {
  return kActions[std::to_underlying(action)];
}
std::optional<luciole::BrowserAction> luciole::ActionRegistry::fromMenuId(int id) {
  if (id < 0 || static_cast<std::size_t>(id) >= kActions.size()) {
    return std::nullopt;
  }
  return kActions[static_cast<std::size_t>(id)].action;
}
luciole::ActionRequest luciole::ActionRegistry::capture(const ActionContext& context) {
  ActionRequest request{context.context, context.model.snapshot().location, std::string(context.query), {}};
  for (const auto id : context.model.selectedIds()) {
    if (auto location = context.model.location(id)) {
      request.targets.push_back({id, std::move(*location)});
    }
  }
  return request;
}
bool luciole::ActionRegistry::current(const ActionContext& context, const ActionRequest& request, ActionScope scope) {
  if (scope == ActionScope::Global) {
    return true;
  }
  if (request.context != context.context
      || request.folder != context.model.snapshot().location
      || request.query != context.query) {
    return false;
  }
  // A Recent item's actions name the file it stands for.
  return scope != ActionScope::Targets || std::ranges::all_of(request.targets, [&](const auto& target) {
           const auto* entry = context.model.entry(target.id);
           const auto* file = entry != nullptr ? entry->recentTarget() : nullptr;
           return (context.model.location(target.id) == target.location
                   || (file != nullptr && *file == target.location))
               && context.model.visible(target.id);
         });
}
luciole::BrowserAction luciole::ActionRegistry::openAction(const ActionContext& context, const ActionRequest& request) {
  return !context.chooser
          && context.browseArchives
          && current(context, request, ActionScope::Targets)
          && browsableArchive(context, request)
      ? A::BrowseArchive
      : A::Open;
}
bool luciole::chooserAction(BrowserAction action) {
  switch (action) {
  case A::Back:
  case A::Forward:
  case A::Up:
  case A::Home:
  case A::Root:
  case A::Refresh:
  case A::Stop:
  case A::EditLocation:
  case A::Search:
  case A::Grid:
  case A::List:
  case A::Miller:
  case A::ShowHidden:
  case A::ShowSidebar:
  case A::ShowPreview:
  case A::QuickPreview:
  case A::SortName:
  case A::SortType:
  case A::SortSize:
  case A::SortModified:
  case A::SortAccessed:
  case A::SortCreated:
  case A::SortOwner:
  case A::SortGroup:
  case A::SortPermissions:
  case A::SortLocation:
  case A::SortItems:
  case A::Ascending:
  case A::Descending:
  case A::FoldersFirst:
  case A::HiddenLast:
  case A::Open:
  case A::SelectAll:
  case A::InvertSelection:
  case A::SelectPattern:
  case A::ClearSelection:
  case A::SortMenu:
  case A::SelectionMenu:
  case A::CopyPath:
  case A::CopyUri:
  case A::KeyboardShortcuts:
  case A::CreateFolder:
    return true;
  case A::GroupNone:
  case A::GroupType:
  case A::GroupModified:
  case A::GroupMenu:
  case A::ResetFolderView:
  case A::OpenWith:
  case A::ContainingFolder:
  case A::OriginalLocation:
  case A::ShowLinkTarget:
  case A::Pin:
  case A::Unpin:
  case A::CutFiles:
  case A::CopyFiles:
  case A::PasteFiles:
  case A::Rename:
  case A::CreateLink:
  case A::Trash:
  case A::Restore:
  case A::DeletePermanently:
  case A::Properties:
  case A::Compress:
  case A::ExtractHere:
  case A::ExtractTo:
  case A::BrowseArchive:
  case A::CreateFile:
  case A::NewDocument:
  case A::PinCurrent:
  case A::UnpinCurrent:
  case A::ReloadPins:
  case A::EmptyTrash:
  case A::RemoveFromRecent:
  case A::ClearRecent:
  case A::Settings:
  case A::About:
  case A::MenuBack:
  case A::Terminal:
  case A::CopyTargetPath:
  case A::CopyTargetUri:
  case A::RunProgram:
  case A::RunInTerminal:
  case A::Scripts:
  case A::Undo:
  case A::Redo:
  case A::Operations:
  case A::TargetTerminal:
  case A::OpenAdmin:
  case A::OpenCurrentAdmin:
  case A::LeaveAdmin:
  case A::DiskUsage:
    return false;
  }
  return false;
}

bool luciole::recentAction(BrowserAction action) {
  switch (action) {
  case A::Back:
  case A::Forward:
  case A::Up:
  case A::Home:
  case A::Root:
  case A::Refresh:
  case A::Stop:
  case A::EditLocation:
  case A::Search:
  case A::Grid:
  case A::List:
  case A::Miller:
  case A::ShowHidden:
  case A::ShowSidebar:
  case A::ShowPreview:
  case A::QuickPreview:
  case A::OpenWith:
  case A::SortName:
  case A::SortType:
  case A::SortSize:
  case A::SortModified:
  case A::SortAccessed:
  case A::SortCreated:
  case A::SortOwner:
  case A::SortGroup:
  case A::SortPermissions:
  case A::SortLocation:
  case A::SortItems:
  case A::Ascending:
  case A::Descending:
  case A::FoldersFirst:
  case A::HiddenLast:
  case A::ResetFolderView:
  case A::Open:
  case A::ContainingFolder:
  case A::CopyFiles:
  case A::Properties:
  case A::ReloadPins:
  case A::EmptyTrash:
  case A::RemoveFromRecent:
  case A::ClearRecent:
  case A::SelectAll:
  case A::InvertSelection:
  case A::SelectPattern:
  case A::ClearSelection:
  case A::Settings:
  case A::About:
  case A::MenuBack:
  case A::GroupNone:
  case A::GroupType:
  case A::GroupModified:
  case A::GroupMenu:
  case A::SortMenu:
  case A::SelectionMenu:
  case A::CopyPath:
  case A::CopyUri:
  case A::CopyTargetPath:
  case A::CopyTargetUri:
  case A::Undo:
  case A::Redo:
  case A::Operations:
  case A::LeaveAdmin:
  case A::KeyboardShortcuts:
  // These read the file and write beside it or run from its folder, never in Recent.
  case A::RunProgram:
  case A::RunInTerminal:
  case A::Compress:
  case A::ExtractHere:
  case A::ExtractTo:
  case A::BrowseArchive:
    return true;
  case A::OriginalLocation:
  case A::ShowLinkTarget:
  case A::Pin:
  case A::Unpin:
  case A::CutFiles:
  case A::PasteFiles:
  case A::Rename:
  case A::CreateLink:
  case A::Trash:
  case A::Restore:
  case A::DeletePermanently:
  case A::CreateFolder:
  case A::CreateFile:
  case A::NewDocument:
  case A::PinCurrent:
  case A::UnpinCurrent:
  case A::Terminal:
  case A::Scripts:
  case A::TargetTerminal:
  case A::OpenAdmin:
  case A::OpenCurrentAdmin:
  case A::DiskUsage:
    return false;
  }
  return false;
}

std::vector<luciole::BrowserAction> luciole::itemMenuDeletionActions(bool inTrash, bool showPermanentDeletion) {
  if (inTrash) {
    return {A::Restore, A::DeletePermanently};
  }
  if (showPermanentDeletion) {
    return {A::Trash, A::DeletePermanently};
  }
  return {A::Trash};
}

luciole::ActionState
luciole::ActionRegistry::state(BrowserAction action, const ActionContext& c, const ActionRequest& r) {
  if (c.chooser && !chooserAction(action)) {
    return unavailable("browser.action-registry.not-available-while-choosing-files");
  }
  if (c.singleSelection && (action == A::SelectAll || action == A::InvertSelection || action == A::SelectPattern)) {
    return unavailable("browser.action-registry.only-one-item-can-be-chosen");
  }
  const auto& row = definition(action);
  if (!current(c, r, row.scope)) {
    return unavailable("browser.action-registry.folder-or-targets-changed-open-menu");
  }
  if (row.scope == ActionScope::Targets && r.targets.empty()) {
    return unavailable("browser.action-registry.select-item-first");
  }
  if (row.scope == ActionScope::Targets) {
    if (!all(c, r, [](const DirectoryEntry& entry) { return !entry.metadataPending; })) {
      return unavailable("common.reading-metadata");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) { return !entry.metadataFailed; })) {
      return unavailable("browser.action-registry.item-metadata-is-unavailable-refresh-and");
    }
  }
  if ((row.scope == ActionScope::Targets || row.scope == ActionScope::Selection) && !c.model.selectionAvailable()) {
    return unavailable("browser.action-registry.listing-is-not-available-for-selection");
  }
  if (r.folder && r.folder->isRecent()) {
    if (!recentAction(action)) {
      return unavailable("browser.action-registry.recent-only-lists-files-show-one");
    }
    if (row.scope == ActionScope::Targets && action != A::RemoveFromRecent && action != A::QuickPreview) {
      return recentFiles(action, c, r);
    }
  }
  return row.rule != nullptr ? row.rule(c, r) : ActionState{};
}
