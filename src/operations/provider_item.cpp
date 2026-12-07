#include "operations/provider_item.h"

#include "fs/directory_entries.h"
#include "fs/filename.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  using namespace luciole;
  constexpr const char* attributes =
      "standard::type,standard::is-symlink,standard::symlink-target,standard::size,id::file,id::filesystem,"
      "etag::value,time::modified,time::modified-usec,time::modified-nsec,"
      "time::changed,time::changed-usec,time::changed-nsec,access::can-delete";
  void check(const CancelToken& token) {
    if (token.cancelled()) {
      throwFileError(FileErrorKind::Cancelled, i18n::tr("transfer.provider-item.cancelled"));
    }
  }
  [[noreturn]] void fail(GError* raw) {
    const GErrorPtr error(raw);
    throw FileErrorException(error ? fileError(*error) : FileError{FileErrorKind::Other, "Provider operation failed."});
  }
  GioPtr<GFileInfo> query(const Location& location, const CancelToken& token, bool follow, ProviderItem::Proof proof) {
    check(token);
    GError* error = nullptr;
    GioPtr<GFileInfo> info(g_file_query_info(
        gioFile(location).get(), attributes, follow ? G_FILE_QUERY_INFO_NONE : G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
        gioCancellable(token), &error
    ));
    if (!info) {
      fail(error);
    }
    const auto* filesystem = infoString(info.get(), G_FILE_ATTRIBUTE_ID_FILESYSTEM);
    const auto* etag = infoString(info.get(), G_FILE_ATTRIBUTE_ETAG_VALUE);
    const bool directory = g_file_info_get_file_type(info.get()) == G_FILE_TYPE_DIRECTORY && !readIsSymlink(info.get());
    const bool revision = (etag && *etag)
        || readChangeRevision(info.get())
        || (infoUint64(info.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED)
            && (directory || infoUint64(info.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE)));
    if (!readFileIdentity(info.get())
        && !(
            filesystem
            && *filesystem
            && ((proof == ProviderItem::Proof::ContainingDirectory && directory)
                || (proof == ProviderItem::Proof::Revision && revision))
        )) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider-item.unidentifiable"));
    }
    return info;
  }
  void move(const Location& source, const Location& destination, const CancelToken& token) {
    check(token);
    GError* error = nullptr;
    if (!g_file_move(
            gioFile(source).get(), gioFile(destination).get(),
            static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE),
            gioCancellable(token), nullptr, nullptr, &error
        )) {
      fail(error);
    }
  }
  std::vector<std::string> childNames(const Location& location, const CancelToken& token) {
    GError* error = nullptr;
    const GioPtr<GFileEnumerator> reader(g_file_enumerate_children(
        gioFile(location).get(), "standard::name", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), &error
    ));
    if (!reader) {
      fail(error);
    }
    std::vector<std::string> names;
    std::set<std::string> seen;
    while (true) {
      check(token);
      const GioPtr<GFileInfo> info(g_file_enumerator_next_file(reader.get(), gioCancellable(token), &error));
      if (!info) {
        if (error) {
          fail(error);
        }
        break;
      }
      const char* name = g_file_info_get_name(info.get());
      if (!name
          || !*name
          || std::string_view(name) == "."
          || std::string_view(name) == ".."
          || std::string_view(name).contains('/')
          || !seen.emplace(name).second) {
        throwFileError(FileErrorKind::InvalidArgument, i18n::tr("transfer.provider-item.invalid-name"));
      }
      names.emplace_back(name);
    }
    if (!g_file_enumerator_close(reader.get(), gioCancellable(token), &error)) {
      fail(error);
    }
    std::ranges::sort(names);
    return names;
  }
  void erase(const ProviderItem& item, const CancelToken& token, bool deleting = false) {
    item.requireCurrent(token, deleting && !item.directory(), deleting);
    if (deleting && item.directory() && !childNames(item.location(), token).empty()) {
      // Some providers recursively delete folders even if an unconfirmed child has appeared.
      throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider-item.changed"));
    }
    check(token);
    GError* error = nullptr;
    // Finish this request before observing cancellation so an applied deletion is recorded accurately.
    if (!g_file_delete(gioFile(item.location()).get(), nullptr, &error)) {
      fail(error);
    }
  }
  void nameCheck(const std::string& name) {
    if (const auto problem = filenameProblem(name)) {
      throwFileError(FileErrorKind::InvalidArgument, *problem);
    }
  }
} // namespace

luciole::ProviderItem::ProviderItem(Location location, const CancelToken& token, bool follow, Proof proof)
    : m_location(std::move(location)), m_info(query(m_location, token, follow, proof)), m_follow(follow),
      m_proof(proof) {}
luciole::ProviderItem::ProviderItem(const ProviderItem& other)
    : m_location(other.m_location), m_info(g_file_info_dup(other.m_info.get())), m_follow(other.m_follow),
      m_proof(other.m_proof) {}
std::optional<luciole::FileIdentity> luciole::ProviderItem::identity() const { return readFileIdentity(m_info.get()); }
std::string luciole::ProviderItem::filesystem() const {
  return infoString(m_info.get(), G_FILE_ATTRIBUTE_ID_FILESYSTEM);
}

void luciole::ProviderItem::requireSelection(const DirectoryEntry& entry) const {
  const auto* etag = infoString(m_info.get(), G_FILE_ATTRIBUTE_ETAG_VALUE);
  if (entry.location() != m_location
      || (entry.identity() && entry.identity() != identity())
      || entry.type != fileType(g_file_info_get_file_type(m_info.get()))
      || entry.symlink != readIsSymlink(m_info.get())
      || (entry.etag() && (!etag || *entry.etag() != etag))
      || (entry.size && entry.size != infoUint64(m_info.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE))
      || (entry.modifiedSeconds && entry.modifiedSeconds != infoUint64(m_info.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED))
      || (entry.contentRevision && entry.contentRevision != readChangeRevision(m_info.get()))) {
    throwFileError(FileErrorKind::Changed, i18n::tr("trash.delete.selection-changed"));
  }
  if (infoBoolean(m_info.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE) == false) {
    throwFileError(FileErrorKind::Denied, i18n::tr("transfer.provider-item.delete-denied"));
  }
}
bool luciole::ProviderItem::directory() const {
  return g_file_info_get_file_type(m_info.get()) == G_FILE_TYPE_DIRECTORY && (m_follow || !readIsSymlink(m_info.get()));
}
void luciole::ProviderItem::requireCurrent(const CancelToken& token, bool content, bool deleting) const {
  const auto now = query(m_location, token, m_follow, m_proof);
  if (g_strcmp0(
          infoString(m_info.get(), G_FILE_ATTRIBUTE_ID_FILESYSTEM),
          infoString(now.get(), G_FILE_ATTRIBUTE_ID_FILESYSTEM)
      ) != 0
      || readFileIdentity(m_info.get()) != readFileIdentity(now.get())
      || g_file_info_get_file_type(m_info.get()) != g_file_info_get_file_type(now.get())
      || readIsSymlink(m_info.get()) != readIsSymlink(now.get())) {
    throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider-item.replaced"));
  }
  if (deleting && infoBoolean(now.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE) == false) {
    throwFileError(FileErrorKind::Denied, i18n::tr("transfer.provider-item.delete-denied"));
  }
  if (!content) {
    return;
  }
  for (const char* attribute :
       {G_FILE_ATTRIBUTE_ETAG_VALUE, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET, G_FILE_ATTRIBUTE_STANDARD_SIZE,
        G_FILE_ATTRIBUTE_TIME_MODIFIED, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC, G_FILE_ATTRIBUTE_TIME_MODIFIED_NSEC,
        G_FILE_ATTRIBUTE_TIME_CHANGED, G_FILE_ATTRIBUTE_TIME_CHANGED_USEC, G_FILE_ATTRIBUTE_TIME_CHANGED_NSEC}) {
    if (g_file_info_has_attribute(m_info.get(), attribute)) {
      const GString before(g_file_info_get_attribute_as_string(m_info.get(), attribute));
      const GString after(g_file_info_get_attribute_as_string(now.get(), attribute));
      if (!after || std::string_view(before.get()) != after.get()) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider-item.changed"));
      }
    }
  }
}

luciole::Location luciole::createProviderItem(
    const ProviderItem& parent, const std::string& name, bool folder, const CancelToken& token,
    const std::function<void(GOutputStream*)>& write
) {
  nameCheck(name);
  parent.requireCurrent(token, false);
  if (!parent.directory()) {
    throwFileError(FileErrorKind::NotDirectory, i18n::tr("transfer.provider-item.not-folder"));
  }
  const auto destination = parent.location().child(name);
  GError* error = nullptr;
  if (folder) {
    check(token);
    if (!g_file_make_directory(gioFile(destination).get(), gioCancellable(token), &error)) {
      fail(error);
    }
    return destination;
  }
  const GString uuid(g_uuid_string_random());
  const auto temporary = parent.location().child(".luciole-create-" + std::string(uuid.get()));
  const GioPtr<GFileOutputStream> stream(
      g_file_create(gioFile(temporary).get(), G_FILE_CREATE_PRIVATE, gioCancellable(token), &error)
  );
  if (!stream) {
    fail(error);
  }
  std::optional<ProviderItem> owned;
  try {
    owned.emplace(temporary, CancelToken{});
    write(G_OUTPUT_STREAM(stream.get()));
    if (!g_output_stream_close(G_OUTPUT_STREAM(stream.get()), gioCancellable(token), &error)) {
      fail(error);
    }
    parent.requireCurrent(token, false);
    owned->requireCurrent(token, false);
    move(temporary, destination, token);
    return destination;
  } catch (...) {
    const auto original = currentFileError();
    (void)g_output_stream_close(G_OUTPUT_STREAM(stream.get()), nullptr, nullptr);
    try {
      if (!owned) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider-item.temp-unidentified"));
      }
      parent.requireCurrent(CancelToken{}, false);
      erase(*owned, CancelToken{});
    } catch (...) {
      throwFileError(
          FileErrorKind::Other,
          original.message + " " + i18n::tr("transfer.provider-item.temp-remains", "path", temporary.uri())
      );
    }
    throw FileErrorException(original);
  }
}

luciole::Location
luciole::renameProviderItem(const ProviderItem& source, const std::string& name, const CancelToken& token) {
  nameCheck(name);
  const auto parentLocation = source.location().parent();
  if (!parentLocation) {
    throwFileError(FileErrorKind::InvalidArgument, i18n::tr("transfer.provider-item.root-rename"));
  }
  const ProviderItem parent(*parentLocation, token, true);
  const auto destination = parentLocation->child(name);
  source.requireCurrent(token);
  parent.requireCurrent(token, false);
  if (destination != source.location()) {
    move(source.location(), destination, token);
  }
  return destination;
}

void luciole::deleteProviderTree(
    const ProviderItem& root, const CancelToken& token, bool& changed, const ProviderItem* parent
) {
  struct Entry {
    ProviderItem item;
    std::optional<std::size_t> parent;
    std::vector<std::string> children;
    unsigned depth;
  };
  const bool direct = parent != nullptr;
  const auto filesystem = root.filesystem();
  if (parent) {
    parent->requireCurrent(token, false);
    if (!parent->directory() || parent->filesystem() != filesystem || root.location().parent() != parent->location()) {
      throwFileError(FileErrorKind::NotMounted, i18n::tr("transfer.provider-item.contains-mount"));
    }
  }
  root.requireCurrent(token, true, direct);
  // Preserve the root revision captured before confirmation, rather than adopting a replacement at the same path.
  std::vector<Entry> tree;
  tree.push_back({root, std::nullopt, {}, 0});
  std::set<std::pair<std::string, std::string>> folders;
  for (std::size_t index = 0; index < tree.size(); ++index) {
    check(token);
    const auto identity = tree[index].item.identity();
    const bool directory = tree[index].item.directory();
    if ((direct || directory) && tree[index].item.filesystem() != filesystem) {
      throwFileError(FileErrorKind::NotMounted, i18n::tr("transfer.provider-item.contains-mount"));
    }
    if (!directory) {
      continue;
    }
    tree[index].item.requireCurrent(token, true, direct);
    if (identity && !folders.emplace(identity->filesystem, identity->file).second) {
      throwFileError(FileErrorKind::WouldRecurse, i18n::tr("transfer.provider-item.cycle"));
    }
    const auto location = tree[index].item.location();
    const unsigned depth = tree[index].depth + 1;
    if (direct && depth > 256) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.depth-limit"));
    }
    auto names = childNames(location, token);
    for (const auto& name : names) {
      tree.push_back({ProviderItem(location.child(name), token, false, root.proof()), index, {}, depth});
    }
    tree[index].children = std::move(names);
  }
  for (const auto& entry : tree) {
    entry.item.requireCurrent(token, true, direct);
    if (direct && entry.item.directory() && childNames(entry.item.location(), token) != entry.children) {
      throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider-item.changed"));
    }
  }
  for (std::size_t index = tree.size(); index-- > 0;) {
    if (parent) {
      parent->requireCurrent(token, false);
    }
    for (auto ancestor = tree[index].parent; ancestor; ancestor = tree[*ancestor].parent) {
      tree[*ancestor].item.requireCurrent(token, false);
    }
    const auto& item = tree[index].item;
    if (!item.directory()) {
      item.requireCurrent(token, true, direct);
    }
    erase(item, token, direct);
    changed = true;
  }
}
