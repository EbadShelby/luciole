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
      return unavailable("actions.operation.busy");
    }
    if (c.model.snapshot().metadata.filesystem.readOnly == true) {
      return unavailable("actions.folder.read-only");
    }
    return {};
  }
  State openFolder(const C& c, const R&) {
    return require(c.model.snapshot().location.has_value(), "actions.folder.needs-open");
  }
  State resetFolderView(const C& c, const R& r) {
    if (!c.folderViews) {
      return unavailable("actions.view.per-folder-off");
    }
    if (!r.folder) {
      return unavailable("actions.folder.needs-open");
    }
    return require(c.folderViewCustomized, "actions.view.already-default");
  }
  State groupingState(const C& c, luciole::Grouping grouping) {
    if (c.viewMode == luciole::ViewMode::Miller) {
      return unavailable("actions.group.unsupported-view");
    }
    return checked(c.model.sort().grouping == grouping);
  }
  State visibleRows(const C& c, const R&) { return require(!c.model.rows().empty(), "actions.selection.no-items"); }
  State clipboard(const C& c, const R&) { return require(c.clipboardAvailable, "actions.clipboard.unavailable"); }
  State folderClipboard(const C& c, const R& r) {
    if (!r.folder) {
      return unavailable("actions.folder.needs-open");
    }
    return clipboard(c, r);
  }
  State trashItems(const C& c, const R& r, bool restore);
  State fileClipboard(const C& c, const R& r, bool cut) {
    if (!c.clipboardAvailable) {
      return unavailable("actions.clipboard.unavailable");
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
      return unavailable("actions.selection.needs-accessible");
    }
    return {};
  }
  State createItem(const C& c, const R& r) {
    if ((!native(r) && !(r.folder && r.folder->isAdmin())) || !c.query.empty() || !ready(c)) {
      return unavailable("actions.folder.needs-native");
    }
    if (c.model.snapshot().metadata.access.write == false) {
      return unavailable("actions.folder.write-not-permitted");
    }
    return writable(c);
  }
  State paste(const C& c, const R& r) {
    if (!c.clipboardAvailable || (!c.clipboardHasFiles && !c.clipboardHasImage)) {
      return unavailable("actions.clipboard.empty");
    }
    if (r.folder && r.folder->isDeviceRoot() && r.folder->uri().starts_with("mtp:")) {
      return unavailable("actions.folder.needs-phone-storage");
    }
    if (!r.folder || !transferDestinationSupported(*r.folder) || !c.query.empty() || !ready(c)) {
      return unavailable("actions.folder.needs-supported");
    }
    // A pasted image is saved through local files only.
    if ((transferDeviceDestination(*r.folder) || r.folder->uri().starts_with("afc:")) && !c.clipboardHasFiles) {
      return unavailable("actions.clipboard.image-not-local");
    }
    if (c.model.snapshot().metadata.access.write == false || c.model.snapshot().metadata.filesystem.readOnly == true) {
      return unavailable("actions.folder.write-not-permitted");
    }
    return writable(c);
  }
  State renameOrTrash(const C& c, const R& r, bool rename) {
    if (const auto state = writable(c); !state.enabled) {
      return state;
    }
    if (rename && !single(r)) {
      if (r.targets.size() > 4096) {
        return unavailable("actions.rename.batch-too-many");
      }
      const auto parent = r.targets.front().location.parent();
      if (!parent || !all(c, r, [&](const DirectoryEntry& entry) {
            const auto other = entry.location().parent();
            return entry.identity().has_value() && other && *parent == *other;
          })) {
        return unavailable("actions.rename.batch-mixed-folders");
      }
    }
    if (!all(c, r, [&](const DirectoryEntry& entry) {
          return rename ? entry.location().nativePath().has_value() || (single(r) && entry.location().isAdmin())
                        : luciole::trashAvailable(entry);
        })) {
      return unavailable(rename ? "actions.operation.native-only" : "actions.operation.provider-denied");
    }
    if (!rename && (!ready(c) || r.targets.size() > 4096)) {
      return unavailable("actions.selection.too-many");
    }
    if (!all(c, r, [&](const DirectoryEntry& entry) {
          return (rename ? entry.access.rename : entry.access.trash).value_or(true);
        })) {
      return unavailable("actions.operation.provider-denied");
    }
    return {};
  }
  State emptyTrash(const C& c, const R&) {
    if (!c.canEmptyTrash || c.operationsBusy) {
      return unavailable("actions.trash.unavailable-busy");
    }
    const auto& snapshot = c.model.snapshot();
    // Search results and other folders cannot establish whether the whole Trash is empty.
    if (snapshot.location == luciole::Location::trash() && c.query.empty()) {
      if (snapshot.status == luciole::DirectoryStatus::Loading) {
        return unavailable("actions.trash.loading");
      }
      if (snapshot.status != luciole::DirectoryStatus::Ready) {
        return unavailable("actions.trash.unavailable");
      }
      return require(!snapshot.entries.empty(), "actions.trash.already-empty");
    }
    return {};
  }
  State trashItems(const C& c, const R& r, bool restore) {
    if (const auto state = writable(c); !state.enabled) {
      return state;
    }
    if (r.folder != luciole::Location::trash() || !c.query.empty() || !ready(c)) {
      return unavailable("actions.trash.needs-trashed");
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
      return unavailable("actions.trash.provider-denied");
    }
    if (restore && !all(c, r, [](const DirectoryEntry& entry) {
          return entry.trashInfo().original && entry.trashInfo().original->nativePath().has_value();
        })) {
      return unavailable("actions.trash.origin-unavailable-some");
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
      return unavailable("actions.operation.busy");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return entry.location().nativePath().has_value() && entry.access.read.value_or(true);
        })) {
      return unavailable("actions.archive.not-readable");
    }
    if (compress) {
      if (!all(c, r, [](const DirectoryEntry& entry) {
            return entry.type == FileType::Regular || entry.type == FileType::Directory || entry.symlink;
          })) {
        return unavailable("actions.archive.special-files");
      }
    } else if (!extractableArchives(c, r)) {
      return unavailable("actions.archive.needs-readable");
    }
    return {};
  }
  State extract(const C& c, const R& r) { return archive(c, r, false); }
  State open(const C& c, const R& r) {
    if (!single(r) && !all(c, r, [](const DirectoryEntry& entry) { return entry.type == FileType::Regular; })) {
      return unavailable("actions.folder.open-individually");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return !entry.location().isTrash() || (entry.type == FileType::Directory && !entry.symlink);
        })) {
      return unavailable("actions.trash.restore-first");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) { return entry.access.read.value_or(true); })) {
      return unavailable("actions.selection.read-not-permitted");
    }
    return {};
  }
  State runProgram(const C& c, const R& r) {
    if (!single(r) || c.operationsBusy) {
      return unavailable("actions.run.needs-program");
    }
    const auto* item = c.model.entry(r.targets.front().id);
    // A Recent item runs the file it stands for.
    const auto standIn = item->recentTarget() ? std::optional(item->atRecentTarget()) : std::nullopt;
    const auto* entry = standIn ? &*standIn : item;
    const auto location = entry->location();
    if (!location.isNative() || location.isTrash() || (entry->type != FileType::Regular && !entry->symlink)) {
      return unavailable("actions.run.not-native");
    }
    return require(
        location.basename().value_or("").ends_with(".desktop") || entry->access.execute != false,
        "actions.run.not-executable"
    );
  }
  State scripts(const C& c, const R& r) {
    if (!r.folder || !r.folder->isNative() || r.folder->isTrash() || c.operationsBusy) {
      return unavailable("actions.scripts.native-folder-only");
    }
    return require(
        std::ranges::all_of(
            r.targets, [](const auto& target) { return target.location.isNative() && !target.location.isTrash(); }
        ),
        "actions.scripts.native-files-only"
    );
  }
  State containing(const C&, const R& r) { return require(single(r), "actions.selection.needs-one"); }
  State linkTarget(const C& c, const R& r) {
    return require(
        single(r) && c.model.entry(r.targets.front().id)->symlink && !r.targets.front().location.isTrash(),
        "actions.selection.needs-link"
    );
  }
  State originalLocation(const C& c, const R& r) {
    if (!single(r)) {
      return unavailable("actions.selection.needs-one");
    }
    return require(
        c.model.entry(r.targets.front().id)->trashInfo().original.has_value(), "actions.trash.origin-unavailable"
    );
  }
  State pin(const C& c, const R& r, bool unpin) {
    if (!all(c, r, [](const DirectoryEntry& entry) {
          return entry.type == FileType::Directory
              && !entry.location().isTrash()
              && entry.location() != luciole::Location::network();
        })) {
      return unavailable("actions.pin.not-pinnable-items");
    }
    if (!c.pinsEditable) {
      return unavailable("actions.pin.reload-required");
    }
    const bool any = c.pinned
        && std::ranges::any_of(r.targets, [&](const auto& target) { return c.pinned(target.location) == unpin; });
    return require(any, unpin ? "actions.pin.not-pinned" : "actions.pin.already-pinned");
  }
  State pinCurrent(const C& c, const R& r, bool unpin) {
    if (!r.folder || r.folder->isTrash() || *r.folder == luciole::Location::network()) {
      return unavailable("actions.pin.not-pinnable");
    }
    if (!c.pinsEditable) {
      return unavailable("actions.pin.reload-required");
    }
    return require(c.pinned && c.pinned(*r.folder) == unpin, "actions.pin.state-changed");
  }
  State terminal(const C& c, const R& r) {
    if (!c.terminalAvailable) {
      return unavailable("actions.terminal.unavailable");
    }
    if (!native(r) || r.folder->isTrash()) {
      return unavailable("actions.terminal.not-native");
    }
    return require(c.model.snapshot().metadata.access.execute != false, "actions.folder.access-not-permitted");
  }
  State targetTerminal(const C& c, const R& r) {
    if (!c.terminalAvailable) {
      return unavailable("actions.terminal.unavailable");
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
        "actions.selection.needs-native-folder"
    );
  }
  State createLink(const C& c, const R& r) {
    if (c.operationsBusy) {
      return unavailable("actions.operation.busy");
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
        "actions.selection.needs-native-one"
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
        "actions.selection.needs-readable"
    );
  }
  State recentList(const C& c, const R& r) {
    if (!r.folder || *r.folder != luciole::Location::recent()) {
      return unavailable("actions.recent.needs-open");
    }
    return require(c.canEditRecent, "actions.recent.updating");
  }
  State removeFromRecent(const C& c, const R& r) {
    if (const auto state = recentList(c, r); !state.enabled) {
      return state;
    }
    return require(
        r.query.empty() && all(c, r, [](const DirectoryEntry& entry) { return entry.recentTarget() != nullptr; }),
        "actions.recent.needs-selection"
    );
  }
  State clearRecent(const C& c, const R& r) {
    if (const auto state = recentList(c, r); !state.enabled) {
      return state;
    }
    return require(!c.model.snapshot().entries.empty(), "actions.recent.already-empty");
  }
  // In Recent, archive actions judge each item's file, which is what they then read and write beside.
  State recentArchive(A action, const C& c, const R& r) {
    if (c.operationsBusy) {
      return unavailable("actions.operation.busy");
    }
    const auto files = [&](bool (*predicate)(const DirectoryEntry&)) {
      return all(c, r, [&](const DirectoryEntry& entry) { return predicate(entry.atRecentTarget()); });
    };
    if (action == A::Compress) {
      return require(files(compressible), "actions.archive.not-readable");
    }
    if (action == A::BrowseArchive && !single(r)) {
      return unavailable("actions.archive.needs-one");
    }
    return require(files(extractableArchive), "actions.archive.needs-readable");
  }
  // Recent lists files kept elsewhere: these actions work on each item's file, and the rest would act on the list.
  State recentFiles(A action, const C& c, const R& r) {
    if (!all(c, r, [](const DirectoryEntry& entry) { return entry.recentTarget() != nullptr; })) {
      return unavailable("actions.recent.not-file");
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
        return unavailable("actions.clipboard.unavailable");
      }
      return require(
          files([](const luciole::Location& file, const DirectoryEntry& entry) {
            return transferLocationSupported(file)
                && (entry.type == FileType::Directory || entry.type == FileType::Regular);
          }),
          "actions.selection.needs-supported"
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
          "actions.run.terminal-unsupported"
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
                  const R&) { return require(c.canBack, "actions.navigation.no-previous"); }},
      {.action = A::Forward,
       .labelKey = "common.forward",
       .glyph = "arrow-right",
       .keybind = K::Forward,
       .rule = [](const C& c,
                  const R&) { return require(c.canForward, "actions.navigation.no-next"); }},
      {.action = A::Up,
       .labelKey = "actions.navigation.parent",
       .glyph = "arrow-up",
       .keybind = K::Up,
       .rule = [](const C& c,
                  const R&) { return require(c.canUp, "actions.navigation.no-parent"); }},
      {.action = A::Home, .labelKey = "actions.navigation.home", .glyph = "home", .keybind = K::HomeFolder},
      {.action = A::Root, .labelKey = "common.file-system", .glyph = "folders"},
      {.action = A::Refresh,
       .labelKey = "actions.navigation.refresh",
       .glyph = "refresh",
       .keybind = K::Refresh,
       .rule = openFolder},
      {.action = A::Stop,
       .labelKey = "actions.navigation.stop",
       .glyph = "player-stop",
       .rule =
           [](const C& c, const R&) {
             return require(
                 c.model.snapshot().status == luciole::DirectoryStatus::Loading,
                 "actions.navigation.not-loading"
             );
           }},
      {.action = A::EditLocation,
       .labelKey = "actions.navigation.edit-location",
       .glyph = "pencil",
       .keybind = K::EditLocation},
      {.action = A::Search,
       .labelKey = "actions.navigation.search",
       .glyph = "search",
       .keybind = K::Search,
       .rule = openFolder},
      {.action = A::Grid,
       .labelKey = "actions.view.grid",
       .glyph = "layout-grid",
       .keybind = K::ViewGrid,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::Grid); }},
      {.action = A::List,
       .labelKey = "actions.view.list",
       .glyph = "layout-list",
       .keybind = K::ViewList,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::List); }},
      {.action = A::Miller,
       .labelKey = "actions.view.columns",
       .glyph = "columns-3",
       .keybind = K::ViewMiller,
       .rule = [](const C& c, const R&) { return checked(c.viewMode == luciole::ViewMode::Miller); }},
      {.action = A::ShowHidden,
       .labelKey = "actions.view.show-hidden",
       .glyph = "eye",
       .keybind = K::ToggleHidden,
       .rule = [](const C& c, const R&) { return checked(c.model.filter().showHidden); }},
      {.action = A::ShowSidebar,
       .labelKey = "actions.view.show-sidebar",
       .glyph = "layout-sidebar",
       .keybind = K::ToggleSidebar,
       .rule = [](const C& c, const R&) { return checked(c.showSidebar); }},
      {.action = A::ShowPreview,
       .labelKey = "actions.preview.show",
       .glyph = "eye-filled",
       .keybind = K::TogglePreview,
       .rule = [](const C& c, const R&) { return checked(c.showPreview); }},
      {.action = A::QuickPreview,
       .labelKey = "actions.preview.label",
       .glyph = "eye",
       .keybind = K::QuickPreview,
       .scope = S::Targets,
       .rule = [](const C&,
                  const R& r) { return require(single(r), "actions.preview.needs-one"); }},
      {.action = A::OpenWith,
       .labelKey = "actions.open.with",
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
       .labelKey = "actions.sort.ascending",
       .glyph = "sort-ascending",
       .rule = [](const C& c, const R&) { return checked(!c.model.sort().descending); }},
      {.action = A::Descending,
       .labelKey = "actions.sort.descending",
       .glyph = "sort-descending",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().descending); }},
      {.action = A::FoldersFirst,
       .labelKey = "actions.sort.folders-first",
       .glyph = "folders",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().directoriesFirst); }},
      {.action = A::HiddenLast,
       .labelKey = "actions.sort.hidden-last",
       .glyph = "eye-off",
       .rule = [](const C& c, const R&) { return checked(c.model.sort().hiddenLast); }},
      {.action = A::GroupNone,
       .labelKey = "actions.group.none",
       .glyph = "list",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::None); }},
      {.action = A::GroupType,
       .labelKey = "common.type",
       .glyph = "category",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::Type); }},
      {.action = A::GroupModified,
       .labelKey = "actions.group.modified",
       .glyph = "calendar",
       .rule = [](const C& c, const R&) { return groupingState(c, luciole::Grouping::Modified); }},
      {.action = A::ResetFolderView,
       .labelKey = "actions.view.use-default",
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
       .labelKey = "actions.open.containing-folder",
       .glyph = "focus-2",
       .scope = S::Targets,
       .rule = containing},
      {.action = A::OriginalLocation,
       .labelKey = "actions.trash.show-origin",
       .glyph = "arrow-back",
       .scope = S::Targets,
       .rule = originalLocation},
      {.action = A::ShowLinkTarget,
       .labelKey = "actions.open.link-target",
       .glyph = "link",
       .scope = S::Targets,
       .rule = linkTarget},
      {.action = A::Pin,
       .labelKey = "actions.pin.label",
       .glyph = "pin",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return pin(c, r, false); }},
      {.action = A::Unpin,
       .labelKey = "actions.pin.remove",
       .glyph = "pinned-off",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return pin(c, r, true); }},
      {.action = A::CutFiles,
       .labelKey = "actions.clipboard.cut",
       .glyph = "scissors",
       .keybind = K::Cut,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return fileClipboard(c, r, true); }},
      {.action = A::CopyFiles,
       .labelKey = "actions.clipboard.copy",
       .glyph = "copy",
       .keybind = K::Copy,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return fileClipboard(c, r, false); }},
      {.action = A::PasteFiles,
       .labelKey = "actions.clipboard.paste",
       .glyph = "clipboard",
       .keybind = K::Paste,
       .scope = S::Location,
       .rule = paste},
      {.action = A::Rename,
       .labelKey = "actions.rename.label",
       .glyph = "pencil",
       .keybind = K::Rename,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return renameOrTrash(c, r, true); }},
      {.action = A::CreateLink,
       .labelKey = "actions.create.link",
       .glyph = "link-plus",
       .scope = S::Targets,
       .rule = createLink},
      {.action = A::Trash,
       .labelKey = "actions.trash.move",
       .glyph = "trash",
       .keybind = K::Trash,
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return renameOrTrash(c, r, false); }},
      {.action = A::Restore,
       .labelKey = "actions.trash.restore",
       .glyph = "restore",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return trashItems(c, r, true); }},
      {.action = A::DeletePermanently,
       .labelKey = "actions.trash.delete-permanently",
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
                 ready(c) && r.targets.size() <= 4096 && all(c, r, luciole::permanentDeletionEligible),
                 "actions.trash.needs-deletable"
             );
           }},
      {.action = A::Properties,
       .labelKey = "common.properties",
       .glyph = "info-circle",
       .keybind = K::Properties,
       .scope = S::Targets},
      {.action = A::Compress,
       .labelKey = "actions.archive.compress",
       .glyph = "archive",
       .scope = S::Targets,
       .rule = [](const C& c, const R& r) { return archive(c, r, true); }},
      {.action = A::ExtractHere,
       .labelKey = "actions.archive.extract-here",
       .glyph = "file-export",
       .scope = S::Targets,
       .rule = extract},
      {.action = A::ExtractTo,
       .labelKey = "actions.archive.extract-to",
       .glyph = "file-export",
       .scope = S::Targets,
       .rule = extract},
      {.action = A::BrowseArchive,
       .labelKey = "actions.archive.browse",
       .glyph = "folder-open",
       .scope = S::Targets,
       .rule =
           [](const C& c, const R& r) {
             return single(r) ? extract(c, r) : unavailable("actions.archive.needs-one");
           }},
      {.action = A::CreateFolder,
       .labelKey = "actions.create.folder",
       .glyph = "folder-plus",
       .keybind = K::CreateFolder,
       .scope = S::Location,
       .rule = createItem},
      {.action = A::CreateFile,
       .labelKey = "actions.create.empty-file",
       .glyph = "file-plus",
       .keybind = K::CreateFile,
       .scope = S::Location,
       .rule = createItem},
      {.action = A::NewDocument,
       .labelKey = "actions.create.document",
       .glyph = "template",
       .scope = S::Location,
       .rule = createItem},
      {.action = A::PinCurrent,
       .labelKey = "actions.pin.current-folder",
       .glyph = "pin",
       .scope = S::Location,
       .rule = [](const C& c, const R& r) { return pinCurrent(c, r, false); }},
      {.action = A::UnpinCurrent,
       .labelKey = "actions.pin.remove-current",
       .glyph = "pinned-off",
       .scope = S::Location,
       .rule = [](const C& c, const R& r) { return pinCurrent(c, r, true); }},
      {.action = A::ReloadPins,
       .labelKey = "actions.pin.reload",
       .glyph = "refresh",
       .rule = [](const C& c,
                  const R&) { return require(!c.pinsBusy, "actions.pin.saving"); }},
      {.action = A::EmptyTrash,
       .labelKey = "actions.trash.empty",
       .glyph = "trash-x",
       .destructive = true,
       .rule = emptyTrash},
      {.action = A::RemoveFromRecent,
       .labelKey = "actions.recent.remove",
       .glyph = "eraser",
       .scope = S::Targets,
       .rule = removeFromRecent},
      {.action = A::ClearRecent,
       .labelKey = "actions.recent.clear",
       .glyph = "clear-all",
       .scope = S::Location,
       .destructive = true,
       .rule = clearRecent},
      {.action = A::SelectAll,
       .labelKey = "actions.selection.all",
       .glyph = "select-all",
       .keybind = K::SelectAll,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::InvertSelection,
       .labelKey = "actions.selection.invert",
       .glyph = "arrows-cross",
       .keybind = K::InvertSelection,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::SelectPattern,
       .labelKey = "actions.selection.by-pattern",
       .glyph = "filter",
       .keybind = K::SelectPattern,
       .scope = S::Selection,
       .rule = visibleRows},
      {.action = A::ClearSelection,
       .labelKey = "actions.selection.clear",
       .glyph = "clear-all",
       .keybind = K::ClearSelection,
       .scope = S::Selection},
      {.action = A::Settings,
       .labelKey = "actions.app.settings",
       .glyph = "settings",
       .keybind = K::Settings},
      {.action = A::About, .labelKey = "actions.app.about", .glyph = "info-circle"},
      {.action = A::MenuBack, .labelKey = "common.back", .glyph = "arrow-left"},
      {.action = A::SortMenu, .labelKey = "actions.sort.label", .glyph = "arrows-sort"},
      {.action = A::GroupMenu,
       .labelKey = "actions.group.by",
       .glyph = "category",
       .rule =
           [](const C& c, const R&) {
             return c.viewMode == luciole::ViewMode::Miller
                 ? unavailable("actions.group.unsupported-view")
                 : State{};
           }},
      {.action = A::SelectionMenu, .labelKey = "actions.selection.label", .glyph = "select-all"},
      {.action = A::CopyPath,
       .labelKey = "actions.clipboard.copy-folder-path",
       .glyph = "file-text",
       .scope = S::Location,
       .rule = folderClipboard},
      {.action = A::CopyUri,
       .labelKey = "actions.clipboard.copy-folder-uri",
       .glyph = "link",
       .scope = S::Location,
       .rule = folderClipboard},
      {.action = A::Terminal,
       .labelKey = "actions.terminal.open-here",
       .glyph = "terminal-2",
       .keybind = K::Terminal,
       .scope = S::Location,
       .rule = terminal},
      {.action = A::CopyTargetPath,
       .labelKey = "actions.clipboard.copy-path",
       .glyph = "file-text",
       .keybind = K::CopyTargetPath,
       .scope = S::Targets,
       .rule = clipboard},
      {.action = A::CopyTargetUri,
       .labelKey = "actions.clipboard.copy-uri",
       .glyph = "link",
       .keybind = K::CopyTargetUri,
       .scope = S::Targets,
       .rule = clipboard},
      {.action = A::RunProgram,
       .labelKey = "actions.run.program",
       .glyph = "player-play",
       .scope = S::Targets,
       .rule = runProgram},
      {.action = A::RunInTerminal,
       .labelKey = "actions.run.terminal",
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
                 "actions.run.terminal-unsupported"
             );
           }},
      {.action = A::Scripts,
       .labelKey = "actions.scripts.label",
       .glyph = "script",
       .scope = S::Selection,
       .rule = scripts},
      {.action = A::Undo,
       .labelKey = "common.undo",
       .glyph = "rotate",
       .keybind = K::Undo,
       .rule =
           [](const C& c, const R&) {
             return require(c.canUndo && !c.operationsBusy, "actions.operation.undo-unavailable");
           }},
      {.action = A::Redo,
       .labelKey = "common.redo",
       .glyph = "rotate-clockwise",
       .keybind = K::Redo,
       .rule =
           [](const C& c, const R&) {
             return require(c.canRedo && !c.operationsBusy, "actions.operation.redo-unavailable");
           }},
      {.action = A::Operations, .labelKey = "actions.app.file-operations", .glyph = "list-check"},
      {.action = A::TargetTerminal,
       .labelKey = "actions.terminal.open-in",
       .glyph = "terminal-2",
       .scope = S::Targets,
       .rule = targetTerminal},
      {.action = A::OpenAdmin,
       .labelKey = "actions.folder.open-admin",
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
                 "actions.selection.needs-local-idle"
             );
           }},
      {.action = A::OpenCurrentAdmin,
       .labelKey = "actions.folder.open-admin",
       .glyph = "shield-lock",
       .keybind = K::AdministratorAccess,
       .scope = S::Location,
       .rule =
           [](const C& c, const R& r) {
             return require(
                 r.folder && r.folder->administratorLocation() && !c.operationsBusy,
                 "actions.folder.needs-local-idle"
             );
           }},
      {.action = A::LeaveAdmin,
       .labelKey = "actions.folder.normal-access",
       .glyph = "shield-off",
       .keybind = K::AdministratorAccess,
       .scope = S::Location,
       .rule =
           [](const C&, const R& r) {
             return require(
                 r.folder && r.folder->isAdmin(), "actions.folder.already-normal"
             );
           }},
      {.action = A::DiskUsage,
       .labelKey = "actions.app.disk-usage",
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
                 "actions.app.disk-usage-remote"
             );
           }},
      {.action = A::KeyboardShortcuts,
       .labelKey = "actions.app.keyboard-shortcuts",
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

bool luciole::selectionNeedsPermanentDeletion(const DirectoryModel& model, const ActionRequest& request) {
  return std::ranges::any_of(request.targets, [&](const auto& target) {
    const auto* entry = model.entry(target.id);
    return entry && !trashAvailable(*entry);
  });
}

std::vector<luciole::BrowserAction>
luciole::itemMenuDeletionActions(bool inTrash, bool showPermanentDeletion, bool permanentOnly) {
  if (inTrash) {
    return {A::Restore, A::DeletePermanently};
  }
  if (permanentOnly) {
    return {A::DeletePermanently};
  }
  if (showPermanentDeletion) {
    return {A::Trash, A::DeletePermanently};
  }
  return {A::Trash};
}

luciole::ActionState
luciole::ActionRegistry::state(BrowserAction action, const ActionContext& c, const ActionRequest& r) {
  if (c.chooser && !chooserAction(action)) {
    return unavailable("actions.app.chooser-mode");
  }
  if (c.singleSelection && (action == A::SelectAll || action == A::InvertSelection || action == A::SelectPattern)) {
    return unavailable("actions.selection.single-choice");
  }
  const auto& row = definition(action);
  if (!current(c, r, row.scope)) {
    return unavailable("actions.menu.targets-changed");
  }
  if (row.scope == ActionScope::Targets && r.targets.empty()) {
    return unavailable("actions.selection.needs-item");
  }
  if (row.scope == ActionScope::Targets) {
    if (!all(c, r, [](const DirectoryEntry& entry) { return !entry.metadataPending; })) {
      return unavailable("common.reading-metadata");
    }
    if (!all(c, r, [](const DirectoryEntry& entry) { return !entry.metadataFailed; })) {
      return unavailable("actions.selection.metadata-missing");
    }
  }
  if ((row.scope == ActionScope::Targets || row.scope == ActionScope::Selection) && !c.model.selectionAvailable()) {
    return unavailable("actions.selection.listing-unavailable");
  }
  if (r.folder && r.folder->isRecent()) {
    if (!recentAction(action)) {
      return unavailable("actions.recent.files-only");
    }
    if (row.scope == ActionScope::Targets && action != A::RemoveFromRecent && action != A::QuickPreview) {
      return recentFiles(action, c, r);
    }
  }
  return row.rule != nullptr ? row.rule(c, r) : ActionState{};
}
