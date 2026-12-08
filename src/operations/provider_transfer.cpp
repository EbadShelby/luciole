#include "operations/provider_transfer.h"

#include "fs/filename.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"
#include "operations/copy_receipt.h"
#include "operations/provider_copy_receipt.h"
#include "operations/provider_move_receipt.h"
#include "operations/transfer_staging.h"

#include <algorithm>
#include <fcntl.h>
#include <format>
#include <set>
#include <unistd.h>
#include <utility>

namespace {
  using namespace luciole;
  constexpr const char* kAttributes = "standard::type,standard::is-symlink,standard::size,standard::symlink-target,"
                                      "id::file,id::filesystem,etag::value,time::modified,time::modified-usec,access::"
                                      "can-write,access::can-read,access::can-delete,unix::mode";
  constexpr const char* kIncompleteMergeKey = "transfer.provider.partial-contents";
  constexpr const char* kRetainedMergeSourceKey = "transfer.provider.merge-source-remains";
  constexpr const char* kPublicationFailedKey = "transfer.provider.publish-previous-remains";
  constexpr const char* kReplacementRemainsKey = "transfer.provider.replacement-remains";
  constexpr const char* kPreviousRemainsKey = "transfer.provider.previous-remains";
  using Info = GioPtr<GFileInfo>;
  [[noreturn]] void fail(GError* raw, const std::string& operation = i18n::tr("transfer.provider.job-title")) {
    const GErrorPtr error(raw);
    auto value = error ? fileError(*error) : FileError{FileErrorKind::Other, i18n::tr("transfer.provider.failed")};
    value.message = operation + ": " + value.message;
    throw FileErrorException(std::move(value));
  }
  [[noreturn]] void fail(FileErrorKind kind, std::string_view key) { throwFileError(kind, i18n::tr(key)); }
  // Appends a translated "<data> remains at {path}" note to an error message.
  std::string withPathNote(const std::string& message, std::string_view key, const std::string& path) {
    return message + " " + i18n::tr(key, "path", path);
  }
  void check(const CancelToken& token) {
    if (token.cancelled()) {
      throwFileError(FileErrorKind::Cancelled, i18n::tr("transfer.provider.cancelled"));
    }
  }
  // AFC ordinary items may lack object IDs and etags. Require the revision facts
  // that the transfer's existing revalidation can actually compare.
  void requireAfcRevision(const Location& location, GFileInfo* value) {
    if (!location.uri().starts_with("afc:") || !transferLocationSupported(location) || readFileIdentity(value)) {
      return;
    }
    const auto* filesystem = infoString(value, G_FILE_ATTRIBUTE_ID_FILESYSTEM);
    const auto* etag = infoString(value, G_FILE_ATTRIBUTE_ETAG_VALUE);
    const bool directory = g_file_info_get_file_type(value) == G_FILE_TYPE_DIRECTORY && !readIsSymlink(value);
    if (!filesystem
        || !*filesystem
        || (!(etag && *etag)
            && !(
                infoUint64(value, G_FILE_ATTRIBUTE_TIME_MODIFIED)
                && (directory || infoUint64(value, G_FILE_ATTRIBUTE_STANDARD_SIZE))
            ))) {
      fail(FileErrorKind::Unsupported, "transfer.provider-item.unidentifiable");
    }
  }
  Info info(const Location& location, const CancelToken& token, bool missing = false, bool follow = false) {
    GError* error = nullptr;
    Info result(g_file_query_info(
        gioFile(location).get(), kAttributes, follow ? G_FILE_QUERY_INFO_NONE : G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
        gioCancellable(token), &error
    ));
    if (!result) {
      if (missing && error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
        g_error_free(error);
        return {};
      }
      fail(error);
    }
    requireAfcRevision(location, result.get());
    return result;
  }
  bool validName(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && !name.contains('/') && !name.contains('\0');
  }
  void destinationName(const Location& parent, std::string_view name) {
    const bool smb = parent.uri().starts_with("smb:"),
               dav = parent.uri().starts_with("dav:") || parent.uri().starts_with("davs:");
    if ((smb || dav || parent.uri().starts_with("afc:") || transferDeviceDestination(parent))
        && !g_utf8_validate(name.data(), static_cast<gssize>(name.size()), nullptr)) {
      throwFileError(FileErrorKind::InvalidArgument, i18n::tr("transfer.provider.name-not-utf8"));
    }
    if (!smb) {
      return;
    }
    const auto base = name.substr(0, name.find('.'));
    const luciole::GString upper(g_ascii_strup(base.data(), static_cast<gssize>(base.size())));
    const std::string_view device(upper.get());
    const bool reserved = device == "CON"
        || device == "PRN"
        || device == "AUX"
        || device == "NUL"
        || (device.size() == 4
            && (device.starts_with("COM") || device.starts_with("LPT"))
            && device[3] >= '1'
            && device[3] <= '9');
    if (reserved || name.ends_with('.') || name.ends_with(' ') || std::ranges::any_of(name, [](unsigned char ch) {
          return ch < 0x20 || std::string_view("<>:\"\\|?*").contains(static_cast<char>(ch));
        })) {
      throwFileError(FileErrorKind::InvalidArgument, i18n::tr("transfer.provider.name-not-smb"));
    }
  }
  std::optional<std::uint64_t> fact(GFileInfo* value, const char* attribute) {
    return g_file_info_has_attribute(value, attribute)
        ? std::optional<std::uint64_t>(g_file_info_get_attribute_uint64(value, attribute))
        : std::nullopt;
  }
  bool folder(GFileInfo* value) {
    return g_file_info_get_file_type(value) == G_FILE_TYPE_DIRECTORY && !readIsSymlink(value);
  }
  // The local and administrator URI namespaces share one filesystem. Resolve ancestor identities on the
  // worker too, so parent symlinks cannot bypass source-containment checks.
  bool localLocation(const Location& location) { return location.isAdmin() || location.uri().starts_with("file:"); }
  bool adminContains(const Location& ancestor, const Location& descendant, const CancelToken& token) {
    if (!localLocation(ancestor) || !localLocation(descendant)) {
      return false;
    }
    const auto elevated = [](const Location& location) {
      return location.isAdmin() ? location : location.administratorLocation().value_or(location);
    };
    const auto ancestorInfo = info(elevated(ancestor), token);
    const auto identity = readFileIdentity(ancestorInfo.get());
    if (!identity) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.admin-unidentifiable"));
    }
    for (auto current = std::optional(elevated(descendant)); current; current = current->parent()) {
      GError* error = nullptr;
      const Info actual(g_file_query_info(
          gioFile(*current).get(), "id::file,id::filesystem", G_FILE_QUERY_INFO_NONE, gioCancellable(token), &error
      ));
      if (!actual) {
        fail(error);
      }
      if (readFileIdentity(actual.get()) == identity) {
        return true;
      }
    }
    return false;
  }
  void unchanged(GFileInfo* expected, GFileInfo* actual, bool content = true) {
    if (!actual
        || g_file_info_get_file_type(expected) != g_file_info_get_file_type(actual)
        || readIsSymlink(expected) != readIsSymlink(actual)) {
      throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.item-changed"));
    }
    for (const char* attribute :
         {G_FILE_ATTRIBUTE_ID_FILE, G_FILE_ATTRIBUTE_ID_FILESYSTEM, G_FILE_ATTRIBUTE_ETAG_VALUE,
          G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_ATTRIBUTE_TIME_MODIFIED, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC}) {
      if (!content
          && attribute != std::string_view(G_FILE_ATTRIBUTE_ID_FILE)
          && attribute != std::string_view(G_FILE_ATTRIBUTE_ID_FILESYSTEM)) {
        continue;
      }
      if (!g_file_info_has_attribute(expected, attribute)) {
        continue;
      }
      const luciole::GString before(g_file_info_get_attribute_as_string(expected, attribute));
      const luciole::GString after(g_file_info_get_attribute_as_string(actual, attribute));
      if (!after || std::string_view(before.get()) != after.get()) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.item-changed"));
      }
    }
  }
  // The folder's entries sorted by name, each with its name and `attributes`.
  std::vector<Info> listing(const Location& location, std::string_view attributes, const CancelToken& token) {
    const auto requested =
        attributes.empty() ? std::string("standard::name") : std::string("standard::name,").append(attributes);
    GError* error = nullptr;
    const GioPtr<GFileEnumerator> reader(g_file_enumerate_children(
        gioFile(location).get(), requested.c_str(), G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), &error
    ));
    if (!reader) {
      fail(error);
    }
    std::vector<Info> entries;
    while (true) {
      check(token);
      Info child(g_file_enumerator_next_file(reader.get(), gioCancellable(token), &error));
      if (!child) {
        if (error) {
          fail(error);
        }
        break;
      }
      const char* name = g_file_info_get_name(child.get());
      if (!name || !validName(name)) {
        throwFileError(FileErrorKind::InvalidArgument, i18n::tr("transfer.provider.invalid-name"));
      }
      entries.push_back(std::move(child));
      if (entries.size() > 100000) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.folder-entry-limit"));
      }
    }
    if (!g_file_enumerator_close(reader.get(), gioCancellable(token), &error)) {
      fail(error);
    }
    std::ranges::sort(entries, std::less{}, [](const Info& entry) {
      return std::string_view(g_file_info_get_name(entry.get()));
    });
    return entries;
  }
  std::vector<std::string> children(const Location& location, const CancelToken& token) {
    std::vector<std::string> names;
    for (const auto& entry : listing(location, {}, token)) {
      names.emplace_back(g_file_info_get_name(entry.get()));
    }
    return names;
  }
  // GVfs answers every info query on an MTP or PTP device with a USB request, and a listing already carries the same
  // facts for each entry. Device sources therefore take their facts from listings instead of querying each item, and
  // skip the check just before each copy, since validate() lists the copied tree again afterwards.
  bool trustsListing(const Location& source) { return transferDeviceSource(source); }
  // A copy of the facts a listing captured for `source`, so a capture does not query the device again.
  Info listedFacts(const Location& source, GFileInfo* captured) {
    return trustsListing(source) && captured ? Info(g_file_info_dup(captured)) : Info{};
  }
  void mkdir(const Location& location, const CancelToken& token) {
    GError* error = nullptr;
    if (!g_file_make_directory(gioFile(location).get(), gioCancellable(token), &error)) {
      fail(error);
    }
  }
  void rename(const Location& source, const Location& destination, const CancelToken& token) {
    GError* error = nullptr;
    if (!g_file_move(
            gioFile(source).get(), gioFile(destination).get(),
            static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE),
            gioCancellable(token), nullptr, nullptr, &error
        )) {
      fail(error);
    }
  }
  void erase(const Location& location, const CancelToken& token) {
    GError* error = nullptr;
    if (!g_file_delete(gioFile(location).get(), gioCancellable(token), &error)) {
      fail(error);
    }
  }
  struct Tree {
    Location source;
    Info captured;
    std::vector<Tree> children;
  };
  Tree capture(
      const Location& location, const CancelToken& token, std::size_t& count, unsigned depth = 0, Info listed = {}
  ) {
    check(token);
    if (++count > 100000 || depth > 128) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.size-limit"));
    }
    Tree tree{location, listed ? std::move(listed) : info(location, token), {}};
    const auto type = g_file_info_get_file_type(tree.captured.get());
    if (type != G_FILE_TYPE_REGULAR && type != G_FILE_TYPE_DIRECTORY && type != G_FILE_TYPE_SYMBOLIC_LINK) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.special-file"));
    }
    if (folder(tree.captured.get())) {
      if (trustsListing(location)) {
        for (auto& entry : listing(location, kAttributes, token)) {
          const auto child = location.child(g_file_info_get_name(entry.get()));
          tree.children.push_back(capture(child, token, count, depth + 1, std::move(entry)));
        }
      } else {
        for (const auto& name : children(location, token)) {
          tree.children.push_back(capture(location.child(name), token, count, depth + 1));
        }
      }
      unchanged(tree.captured.get(), info(location, token).get());
    }
    return tree;
  }
  void validate(const Tree& tree, const CancelToken& token, GFileInfo* listed = nullptr) {
    check(token);
    unchanged(tree.captured.get(), listed ? listed : info(tree.source, token).get());
    if (folder(tree.captured.get()) && trustsListing(tree.source)) {
      const auto entries = listing(tree.source, kAttributes, token);
      if (entries.size() != tree.children.size()) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.contents-changed"));
      }
      for (std::size_t index = 0; index < entries.size(); ++index) {
        if (tree.children[index].source.basename() != g_file_info_get_name(entries[index].get())) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.contents-changed"));
        }
        validate(tree.children[index], token, entries[index].get());
      }
    } else if (folder(tree.captured.get())) {
      const auto names = children(tree.source, token);
      std::vector<std::string> expected;
      expected.reserve(tree.children.size());
      for (const auto& child : tree.children) {
        expected.push_back(*child.source.basename());
        validate(child, token);
      }
      if (names != expected) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.contents-changed"));
      }
    }
  }
  // Applies the source folder's mode and modified time once its contents are written.
  void copyFolderAttributes(GFileInfo* captured, const Location& target, const CancelToken& token) {
    GError* queryError = nullptr;
    const std::unique_ptr<GFileAttributeInfoList, decltype(&g_file_attribute_info_list_unref)> supported(
        g_file_query_settable_attributes(gioFile(target).get(), gioCancellable(token), &queryError),
        g_file_attribute_info_list_unref
    );
    if (!supported) {
      if (queryError && g_error_matches(queryError, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) {
        g_error_free(queryError);
        return;
      }
      fail(queryError);
    }
    Info attributes(g_file_info_new());
    for (const auto* attribute : {G_FILE_ATTRIBUTE_UNIX_MODE, G_FILE_ATTRIBUTE_TIME_MODIFIED}) {
      if (g_file_info_has_attribute(captured, attribute)
          && g_file_attribute_info_list_lookup(supported.get(), attribute)) {
        if (std::string_view(attribute) == G_FILE_ATTRIBUTE_UNIX_MODE) {
          g_file_info_set_attribute_uint32(
              attributes.get(), attribute, g_file_info_get_attribute_uint32(captured, attribute)
          );
        } else {
          g_file_info_set_attribute_uint64(
              attributes.get(), attribute, g_file_info_get_attribute_uint64(captured, attribute)
          );
        }
      }
    }
    GError* error = nullptr;
    if (!g_file_set_attributes_from_info(
            gioFile(target).get(), attributes.get(), G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), &error
        )) {
      fail(error);
    }
  }
  struct CopyOptions {
    const transfer::Work* observers = nullptr;
    Tree* written = nullptr;
    bool* publicationStarted = nullptr;
    bool privatePreparation = false;
  };
  // Observers hear about each entry name as it starts and each verified regular file as it finishes.
  // Direct device publication captures the actual written tree, so later validation does not adopt unknown children.
  void copy(
      const Tree& tree, const Location& target, const CancelToken& token, std::atomic<std::uint64_t>& bytes,
      CopyOptions options = {}
  ) {
    check(token);
    destinationName(*target.parent(), *target.basename());
    if (!trustsListing(tree.source)) {
      unchanged(tree.captured.get(), info(tree.source, token).get());
    }
    if (folder(tree.captured.get())) {
      if (options.publicationStarted) {
        *options.publicationStarted = true;
      }
      mkdir(target, token);
      if (options.written) {
        options.written->captured = info(target, token);
        if (!folder(options.written->captured.get())) {
          fail(FileErrorKind::Changed, "transfer.provider.item-changed");
        }
      }
      for (const auto& child : tree.children) {
        const auto destination = target.child(*child.source.basename());
        auto childOptions = options;
        if (options.written) {
          options.written->children.push_back({destination, {}, {}});
          childOptions.written = &options.written->children.back();
        }
        copy(child, destination, token, bytes, childOptions);
      }
      if (!options.privatePreparation && !options.written) {
        copyFolderAttributes(tree.captured.get(), target, token);
      }
      if (options.written) {
        auto written = info(target, token);
        unchanged(options.written->captured.get(), written.get(), false);
        options.written->captured = std::move(written);
      }
    } else {
      if (options.observers && options.observers->nameObserver) {
        if (const auto base = (options.written ? target : tree.source).basename()) {
          options.observers->nameObserver(*base);
        }
      }
      GError* error = nullptr;
      std::pair<std::atomic<std::uint64_t>*, goffset> progress{&bytes, 0};
      if (options.publicationStarted) {
        *options.publicationStarted = true;
      }
      if (!g_file_copy(
              gioFile(tree.source).get(), gioFile(target).get(),
              options.privatePreparation
                  ? static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_TARGET_DEFAULT_PERMS)
                  : G_FILE_COPY_NOFOLLOW_SYMLINKS,
              gioCancellable(token),
              [](goffset current, goffset, gpointer data) {
                auto& progress = *static_cast<std::pair<std::atomic<std::uint64_t>*, goffset>*>(data);
                if (current > progress.second) {
                  progress.first->fetch_add(static_cast<std::uint64_t>(current - progress.second));
                  progress.second = current;
                }
              },
              &progress, &error
          )) {
        fail(error);
      }
      auto written = info(target, token);
      if (g_file_info_get_file_type(tree.captured.get()) != g_file_info_get_file_type(written.get())
          || (g_file_info_get_file_type(written.get()) == G_FILE_TYPE_REGULAR
              && g_file_info_get_size(written.get()) != g_file_info_get_size(tree.captured.get()))) {
        throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.copy-incomplete"));
      }
      if (options.observers
          && options.observers->fileObserver
          && g_file_info_get_file_type(written.get()) == G_FILE_TYPE_REGULAR) {
        options.observers->fileObserver();
      }
      if (options.written) {
        options.written->captured = std::move(written);
      }
    }
  }
  // Reject unsupported names and types throughout a device tree before starting publication.
  void validateDeviceTree(const Tree& tree, const Location& target, const CancelToken& token) {
    check(token);
    destinationName(*target.parent(), *target.basename());
    if (readIsSymlink(tree.captured.get())
        || g_file_info_get_file_type(tree.captured.get()) == G_FILE_TYPE_SYMBOLIC_LINK) {
      fail(FileErrorKind::Unsupported, "transfer.provider.device-symlink");
    }
    for (const auto& child : tree.children) {
      validateDeviceTree(child, target.child(*child.source.basename()), token);
    }
  }
  void eraseSource(const Location& source, GFileInfo* captured, const CancelToken& token) {
    if (source.uri().starts_with("afc:") && folder(captured) && !children(source, token).empty()) {
      fail(FileErrorKind::Changed, "transfer.provider.contents-changed");
    }
    erase(source, token);
  }
  void removeSource(Tree& tree, const CancelToken& token) {
    check(token);
    unchanged(tree.captured.get(), info(tree.source, token).get(), !folder(tree.captured.get()));
    for (auto& child : tree.children) {
      removeSource(child, token);
    }
    eraseSource(tree.source, tree.captured.get(), token);
  }
  // Cleanup is limited to a private staging tree owned by this job. It never follows links.
  void cleanup(const Location& location, unsigned depth = 0) {
    if (depth > 128) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.cleanup-too-deep"));
    }
    const CancelToken token;
    const auto value = info(location, token, true);
    if (!value) {
      return;
    }
    if (folder(value.get())) {
      for (const auto& name : children(location, token)) {
        cleanup(location.child(name), depth + 1);
      }
    }
    erase(location, token);
  }
  // Rename-capable providers stage in a private sibling folder and publish by moving out of it.
  struct Staging {
    Location item, previous, folder;

    static Staging create(const Location& parent, const CancelToken& token) {
      const luciole::GString uuid(g_uuid_string_random());
      const std::string id(uuid.get());
      auto folder = parent.child(".luciole-transfer-" + id);
      mkdir(folder, token);
      return {folder.child("item"), folder.child("previous"), std::move(folder)};
    }
    void discard() const { cleanup(folder); }
  };
  struct Node {
    Location source, parent;
    TransferResult result;
    Info captured, destinationStamp;
    std::vector<std::unique_ptr<Node>> children;
    // `created` marks a destination folder this job made to publish a device folder item by item. Items `inCreated`
    // are copied, then their history and source removal are handled once by the outermost created folder.
    bool merged = false, published = false, mergeRetired = false, created = false, inCreated = false;
    std::shared_ptr<const ProviderCopyEffect> mergeSource, mergeOwner;
    std::size_t sourceIndex;
    Node(Location source, Location parent, std::size_t index)
        : source(std::move(source)), parent(std::move(parent)), result(this->source), sourceIndex(index) {}
  };
  std::optional<std::size_t> copiedCount(const Node& node) {
    if (node.result.error
        || (node.result.outcome != TransferOutcome::Copied
            && node.result.outcome != TransferOutcome::Linked
            && node.result.outcome != TransferOutcome::Skipped)) {
      return std::nullopt;
    }
    std::size_t count = !node.merged && node.result.outcome != TransferOutcome::Skipped ? 1 : 0;
    for (const auto& child : node.children) {
      const auto copied = copiedCount(*child);
      if (!copied) {
        return std::nullopt;
      }
      count += *copied;
    }
    return count;
  }
  bool fullyCopied(const Node& node) {
    return node.result.outcome == TransferOutcome::Copied
        && !node.result.error
        && std::ranges::all_of(node.children, [](const auto& child) { return fullyCopied(*child); });
  }
  void markMoved(Node& node) {
    if (node.result.outcome == TransferOutcome::Copied) {
      node.result.outcome = TransferOutcome::Moved;
    }
    node.result.children.clear();
    for (auto& child : node.children) {
      markMoved(*child);
      node.result.children.push_back(child->result);
    }
  }
  void releaseMerge(Node& node) {
    node.mergeOwner.reset();
    node.mergeSource.reset();
    for (auto& child : node.children) {
      releaseMerge(*child);
    }
  }
  std::optional<std::size_t> moveCount(const Node& node) {
    if (node.result.error) {
      return {};
    }
    if (node.result.outcome == TransferOutcome::Skipped && !node.mergeOwner) {
      return 0;
    }
    if (node.result.outcome != TransferOutcome::Moved
        || (node.merged && !node.mergeOwner && (!node.mergeSource || !node.mergeRetired))) {
      return {};
    }
    std::size_t count = node.mergeSource || !node.merged ? 1 : 0;
    for (const auto& child : node.children) {
      const auto part = moveCount(*child);
      if (!part) {
        return {};
      }
      count += *part;
    }
    return count;
  }
  void refreshMerge(Node& node) {
    if (node.merged) {
      node.result.children.clear();
      std::optional<FileError> partialError;
      for (const auto& child : node.children) {
        refreshMerge(*child);
        node.result.children.push_back(child->result);
        if (child->result.outcome == TransferOutcome::Partial) {
          node.result.outcome = TransferOutcome::Partial;
          if (!partialError && child->result.error) {
            partialError = child->result.error;
          }
        }
      }
      if (partialError) {
        if (!node.result.error
            || node.result.error->message == i18n::tr(kIncompleteMergeKey)
            || node.result.error->message == i18n::tr(kRetainedMergeSourceKey)) {
          node.result.error = std::move(partialError);
        } else if (!node.result.error->message.contains(partialError->message)) {
          node.result.error->kind = partialError->kind;
          node.result.error->message += " " + partialError->message;
        }
      }
    }
  }
  std::size_t retries(const Node& node) {
    if (node.result.retryable) {
      return 1;
    }
    std::size_t count = 0;
    for (const auto& child : node.children) {
      count += retries(*child);
    }
    return count;
  }
} // namespace

struct luciole::ProviderTransfer::State {
  TransferRequest request;
  std::optional<Location> exactTarget;
  OperationHistory* operationHistory = nullptr;
  std::vector<std::unique_ptr<Node>> roots;
  std::size_t entries = 0;
  bool collectingRemote = false;
  provider_history::Budget historyBudget;
  std::vector<std::shared_ptr<const ProviderCopyEffect>> remoteEffects;
  TransferAction actionFor(const Node& node) const {
    return node.mergeOwner || node.inCreated ? TransferAction::Copy : request.action;
  }
  void disableRemoteHistory() {
    collectingRemote = false;
    // Keep proofs alive until all forward effects finish, even when optional history becomes unavailable.
    for (const auto& effect : remoteEffects) {
      effect->preserveInactive();
    }
  }
  explicit State(TransferRequest request) : request(std::move(request)) {}

  void download(Node& node, const Location& target, GFileInfo* parentInfo, GFileInfo* existing, transfer::Work& work) {
    const auto parent = checkedFd(::open(node.parent.nativePath()->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    const auto parentStamp = statFd(parent.get());
    auto& volume = work.writeback.observe(parent.get(), parentStamp.st_dev, existing != nullptr);
    const auto name = *target.basename();
    const auto previous = existing ? std::optional(transfer::info(parent.get(), name)) : std::nullopt;
    if (work.checkpointCopy) {
      work.checkpointCopy(target, previous.has_value());
    }
    transfer::Stage stage(parent.get(), work);
    try {
      std::size_t count = 0;
      auto tree = capture(node.source, work.token, count, 0, listedFacts(node.source, node.captured.get()));
      copy(tree, node.parent.child(stage.name()).child("item"), work.token, work.bytes, {.observers = &work});
      validate(tree, work.token);
      const auto validateDestination = [&] {
        unchanged(parentInfo, info(node.parent, work.token, false, node.parent.isAdmin()).get(), false);
        const auto current = checkedFd(::open(node.parent.nativePath()->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!sameIdentity(parentStamp, statFd(current.get()))) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.destination-changed"));
        }
        const auto stageNow = transfer::directory(parent.get(), stage.name());
        if (!sameIdentity(statFd(stage.fd()), statFd(stageNow.get()))) {
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.staging-changed"));
        }
      };
      validateDestination();
      if (previous) {
        unchanged(existing, info(target, work.token).get());
        transfer::requireUnchanged(*previous, transfer::info(parent.get(), name));
        work.writeback.flush(volume);
      }
      auto proof = work.prepareCopy
          ? work.prepareCopy(node.sourceIndex, target, parent.get(), stage.fd(), previous.has_value())
          : nullptr;
      auto* history = node.inCreated ? nullptr : work.operationHistory;
      auto operation = history ? history->prepareNative(node.source, target, stage.fd(), "item") : nullptr;
      work.check();
      validateDestination();
      if (previous) {
        transfer::requireUnchanged(*previous, transfer::info(parent.get(), name));
      }
      const auto placed = previous ? renameExchange(stage.fd(), "item", parent.get(), name.c_str())
                                   : renameNoReplace(stage.fd(), "item", parent.get(), name.c_str());
      if (placed != 0) {
        transfer::fail("transfer.provider.publish-failed");
      }
      node.published = true;
      node.result.destination = target;
      work.writeback.published(volume, node.result);
      if (previous) {
        if (volume.removable) {
          stage.flushReplacement(work.writeback, volume);
        }
        if (!transfer::sameContent(*previous, transfer::info(stage.fd(), "item"))) {
          stage.keepContents();
          throwFileError(FileErrorKind::Changed, i18n::tr("transfer.provider.previous-changed"));
        }
        if (proof) {
          stage.keepContents();
        }
        work.note(transfer::info(stage.fd(), "item"));
      }
      if (proof && work.recordCopy) {
        work.recordCopy(proof, stage.fd());
      }
      if (history) {
        history->published(operation, previous.has_value());
      }
      node.destinationStamp = info(target, work.token);
      if (!stage.clear()) {
        throwFileError(
            FileErrorKind::Other,
            i18n::tr("transfer.provider.staging-cleanup-failed", "path", node.parent.child(stage.name()).uri())
        );
      }
      if (previous) {
        work.writeback.markDirty(volume, node.result);
      }
      node.result.outcome = TransferOutcome::Copied;
      node.result.error.reset();
    } catch (...) {
      auto error = currentFileError();
      if (!stage.clear()) {
        error.message +=
            " " + i18n::tr("transfer.provider.leftovers-remain", "path", node.parent.child(stage.name()).uri());
      }
      throw FileErrorException(std::move(error));
    }
  }

  std::optional<Tree> stageItem(
      const Node& node, const Location& item, const CancelToken& token, std::atomic<std::uint64_t>& bytes,
      const transfer::Work* observers = nullptr
  ) const {
    if (actionFor(node) == TransferAction::Link) {
      const auto path = transferLinkTarget(node.source, node.parent);
      if (!path) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.symlink-namespace"));
      }
      GError* error = nullptr;
      if (!g_file_make_symbolic_link(gioFile(item).get(), path->c_str(), gioCancellable(token), &error)) {
        fail(error, i18n::tr("transfer.provider.symlink-failed"));
      }
      unchanged(node.captured.get(), info(node.source, token).get(), false);
      return {};
    }
    std::size_t count = 0;
    auto tree = capture(node.source, token, count, 0, listedFacts(node.source, node.captured.get()));
    copy(tree, item, token, bytes, {.observers = observers});
    validate(tree, token);
    return tree;
  }

  std::shared_ptr<const ProviderCopyEffect> prepareHistory(
      const Node& node, const Location& target, const Location& item, bool replacing, const CancelToken& token
  ) {
    if (!collectingRemote) {
      return {};
    }
    try {
      if (remoteEffects.size() < 128) {
        if (node.mergeOwner) {
          return ProviderCopyEffect::prepareMergeCopy(
              node.mergeOwner, node.source, target, item, historyBudget, token, replacing, request.destination
          );
        }
        return request.action == TransferAction::Move
            ? ProviderCopyEffect::prepareMove(
                  node.source, target, item, historyBudget, token, replacing, request.destination
              )
            : ProviderCopyEffect::prepare(target, item, historyBudget, token, replacing, request.destination);
      }
    } catch (const FileErrorException& error) {
      if (node.mergeOwner && error.error().kind == FileErrorKind::Changed) {
        throw;
      }
    }
    disableRemoteHistory();
    return {};
  }
  void completeMove(Tree& tree, const std::shared_ptr<const ProviderCopyEffect>& proof, const CancelToken& token) {
    if (proof && collectingRemote) {
      proof->beforeSourceRemoval(token);
    }
    removeSource(tree, token);
    if (operationHistory) {
      operationHistory->sourceRemoved(tree.source);
    }
    if (proof && collectingRemote) {
      try {
        proof->sourceRemoved(token);
        remoteEffects.push_back(proof);
      } catch (const FileErrorException&) {
        proof->preserveInactive();
        disableRemoteHistory();
      }
    }
  }

  // MTP can upload a native file under its final name even when the device cannot rename or copy objects.
  // Prepare same-device sources and replacements locally before mutating the destination.
  void uploadDevice(
      Node& node, const Location& target, GFileInfo* parent, GFileInfo* existing, const CancelToken& token,
      std::atomic<std::uint64_t>& bytes, const transfer::Work* observers
  ) {
    const auto action = actionFor(node);
    if (existing && std::ranges::any_of(request.sources, [&](const Location& selected) {
          return transferLocationsEqual(selected, target) || transferLocationInside(selected, target);
        })) {
      fail(FileErrorKind::WouldRecurse, "transfer.provider.destination-contains-source");
    }
    std::size_t count = 0;
    auto source = capture(node.source, token, count, 0, listedFacts(node.source, node.captured.get()));
    unchanged(node.captured.get(), source.captured.get());
    validateDeviceTree(source, target, token);
    std::optional<Location> stage;
    std::optional<Tree> prepared, previous;
    std::optional<Location> recovery;
    bool verified = false;
    const auto validateParent = [&] { unchanged(parent, info(node.parent, token).get(), false); };
    try {
      if (!node.source.isNative() || existing) {
        GError* error = nullptr;
        const luciole::GString path(g_dir_make_tmp("luciole-mtp-XXXXXX", &error));
        if (!path) {
          fail(error);
        }
        stage = Location::fromPath(path.get());
        std::atomic<std::uint64_t> preparationBytes{0};
        const auto incoming = stage->child("incoming");
        mkdir(incoming, token);
        const auto item = incoming.child(*source.source.basename());
        copy(source, item, token, preparationBytes, {.privatePreparation = true});
        validate(source, token);
        count = 0;
        prepared = capture(item, token, count);
        if (existing) {
          count = 0;
          previous = capture(target, token, count);
          unchanged(existing, previous->captured.get());
          const auto folder = stage->child("previous");
          mkdir(folder, token);
          recovery = folder.child(*target.basename());
          copy(*previous, *recovery, token, preparationBytes, {.privatePreparation = true});
          validate(*previous, token);
        }
      }
      validate(source, token);
      if (prepared) {
        validate(*prepared, token);
      }
      validateParent();
      if (previous) {
        validate(*previous, token);
        check(token);
        // Once deletion is attempted, the original device object may be gone. Keep its local copy on any failure.
        node.published = true;
        removeSource(*previous, token);
        validateParent();
      }
      if (info(target, token, true)) {
        fail(FileErrorKind::Changed, "transfer.provider.previous-changed");
      }
      Tree written{target, {}, {}};
      copy(
          prepared ? *prepared : source, target, token, bytes,
          {.observers = observers, .written = &written, .publicationStarted = &node.published}
      );
      node.result.destination = target;
      validate(written, token);
      validate(source, token);
      validateParent();
      node.destinationStamp.reset(g_file_info_dup(written.captured.get()));
      verified = true;
      if (operationHistory && !node.inCreated) {
        auto operation = operationHistory->prepareProvider(node.source, target, target);
        validate(written, token);
        operationHistory->published(operation);
      }
      if (action == TransferAction::Move) {
        validate(written, token);
        completeMove(source, {}, token);
      }
      node.result.outcome = action == TransferAction::Move ? TransferOutcome::Moved : TransferOutcome::Copied;
      node.result.error.reset();
    } catch (...) {
      auto error = currentFileError();
      if (node.published) {
        node.result.destination = target;
        if (!verified) {
          error.message = withPathNote(error.message, "transfer.provider.device-publication-uncertain", target.uri());
        }
      }
      if (stage) {
        if (existing && node.published) {
          error.message = withPathNote(error.message, kPreviousRemainsKey, recovery->uri());
        } else {
          try {
            cleanup(*stage);
          } catch (...) {
            error.message = withPathNote(error.message, "transfer.provider.staging-remains", stage->uri());
          }
        }
      }
      throw FileErrorException(std::move(error));
    }
    if (stage) {
      try {
        cleanup(*stage);
      } catch (...) {
        auto error = currentFileError();
        error.message = withPathNote(error.message, "transfer.provider.staging-remains", stage->uri());
        throw FileErrorException(std::move(error));
      }
    }
  }

  void prepareMerge(Node& node, const Location& target, Info existing, const CancelToken& token) {
    node.merged = true;
    node.result.destination = target;
    node.destinationStamp = std::move(existing);
    if (operationHistory && !node.created) {
      operationHistory->beforeMerge(node.source);
    }
    if (request.action == TransferAction::Move && !node.mergeOwner && collectingRemote) {
      try {
        node.mergeSource =
            ProviderCopyEffect::prepareMergeSource(node.source, target, historyBudget, token, request.destination);
      } catch (const FileErrorException&) {
        disableRemoteHistory();
      }
    }
    const bool device = trustsListing(node.source);
    for (auto& child : listing(node.source, device ? kAttributes : "", token)) {
      if (++entries > 100000) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.entry-limit"));
      }
      auto entry =
          std::make_unique<Node>(node.source.child(g_file_info_get_name(child.get())), target, node.sourceIndex);
      entry->mergeOwner = node.mergeSource ? node.mergeSource : node.mergeOwner;
      entry->inCreated = node.created || node.inCreated;
      if (device) {
        entry->captured = std::move(child);
      }
      node.children.push_back(std::move(entry));
    }
  }
  // Device folders publish each item as soon as it is verified, like other file managers: a disconnect keeps the
  // finished files and Retry copies only what is missing. The new folder is then filled like a merge.
  void createForItems(Node& node, const Location& target, const CancelToken& token) {
    if (operationHistory && !node.inCreated) {
      operationHistory->beforeTransfer(node.source, target);
    }
    mkdir(target, token);
    node.created = true;
    try {
      prepareMerge(node, target, info(target, token), token);
    } catch (...) {
      auto error = currentFileError();
      node.created = node.merged = false;
      node.children.clear();
      node.result.destination.reset();
      node.destinationStamp.reset();
      try {
        erase(target, CancelToken{});
      } catch (const FileErrorException&) {
        error.message += " " + i18n::tr("transfer.provider.empty-folder-remains", "path", target.uri());
      }
      throw FileErrorException(std::move(error));
    }
  }
  // Records a completed device folder as one copied item; the files published inside it record nothing, so large
  // folders stay within the history limits.
  void recordCreated(const Node& node) {
    if (!operationHistory || node.inCreated || actionFor(node) != TransferAction::Copy) {
      return;
    }
    const auto& target = *node.result.destination;
    const auto parent = checkedFd(::open(node.parent.nativePath()->c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    operationHistory->published(operationHistory->prepareNative(node.source, target, parent.get(), *target.basename()));
  }
  // Cut from a device copies every item first, flushes the destination once and only then deletes the sources, so a
  // device item is never removed before its copy is durable.
  void removeCopiedSources(Node& node, const CancelToken& token) {
    const auto refresh = [&node] {
      node.result.children.clear();
      for (const auto& child : node.children) {
        node.result.children.push_back(child->result);
      }
    };
    try {
      for (auto& child : node.children) {
        if (child->result.outcome != TransferOutcome::Copied) {
          continue;
        }
        if (child->created) {
          removeCopiedSources(*child, token);
          unchanged(child->captured.get(), info(child->source, token).get(), false);
        } else {
          unchanged(child->destinationStamp.get(), info(*child->result.destination, token).get());
          unchanged(child->captured.get(), info(child->source, token).get());
        }
        erase(child->source, token);
        child->result.outcome = TransferOutcome::Moved;
      }
    } catch (...) {
      refresh();
      throw;
    }
    refresh();
  }
  void executeMerge(
      Node& node, const CancelToken& token, std::atomic<std::uint64_t>& bytes, const Choose& choose,
      transfer::Work* nativeCopies, transfer::Writeback& writeback, bool retry, unsigned depth
  ) {
    const auto action = actionFor(node);
    unchanged(node.destinationStamp.get(), info(*node.result.destination, token).get(), false);
    bool complete = true;
    std::optional<FileError> partialError;
    node.result.children.clear();
    for (auto& child : node.children) {
      execute(*child, token, bytes, choose, nativeCopies, writeback, retry, depth + 1);
      node.result.children.push_back(child->result);
      complete &= child->result.outcome == TransferOutcome::Moved
          || child->result.outcome == TransferOutcome::Copied
          || (action == TransferAction::Copy && child->result.outcome == TransferOutcome::Skipped);
      if (child->result.outcome == TransferOutcome::Partial && !partialError && child->result.error) {
        partialError = child->result.error;
      }
    }
    if (node.mergeSource) {
      complete &= std::ranges::all_of(node.children, [](const auto& child) { return fullyCopied(*child); });
      if (complete) {
        writeback.flushAllPublished();
        node.mergeSource->retireMergedSource(token);
        node.mergeRetired = true;
        node.result.children.clear();
        for (auto& child : node.children) {
          markMoved(*child);
          node.result.children.push_back(child->result);
        }
      }
    } else if (complete && action == TransferAction::Move) {
      if (node.created) {
        copyFolderAttributes(node.captured.get(), *node.result.destination, token);
        writeback.flushAllPublished();
        removeCopiedSources(node, token);
      }
      unchanged(node.captured.get(), info(node.source, token).get(), false);
      eraseSource(node.source, node.captured.get(), token);
      if (operationHistory && !node.created) {
        operationHistory->removedMerge(node.source);
      }
    } else if (complete && action == TransferAction::Copy) {
      unchanged(node.captured.get(), info(node.source, token).get());
      if (node.created) {
        copyFolderAttributes(node.captured.get(), *node.result.destination, token);
        recordCreated(node);
      }
    }
    node.result.outcome = complete ? (action == TransferAction::Move ? TransferOutcome::Moved : TransferOutcome::Copied)
                                   : TransferOutcome::Partial;
    node.result.error = complete ? std::nullopt
        : partialError
        ? partialError
        : std::optional(
              FileError{
                  FileErrorKind::Other, i18n::tr(node.mergeSource ? kRetainedMergeSourceKey : kIncompleteMergeKey)
              }
          );
  }

  bool resolveConflict(
      Node& node, const std::string& name, Location& target, Info& existing, GFileInfo* parent,
      const CancelToken& token, const Choose& choose
  ) {
    const auto action = actionFor(node);
    const bool folders = folder(node.captured.get()) && folder(existing.get());
    const auto choice = choose(
        {.id = 0,
         .source = node.source,
         .destination = target,
         .name = *target.displayName(),
         .sourceDirectory = folder(node.captured.get()),
         .destinationDirectory = folder(existing.get()),
         .sourceSize = folder(node.captured.get())
             ? std::nullopt
             : std::optional<std::uint64_t>(g_file_info_get_size(node.captured.get())),
         .destinationSize =
             folder(existing.get()) ? std::nullopt : std::optional<std::uint64_t>(g_file_info_get_size(existing.get())),
         .sourceModified = fact(node.captured.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED),
         .destinationModified = fact(existing.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED),
         .canMerge = action != TransferAction::Link && request.allowMerge && folders,
         .canApplyToAll = false,
         .scopeLabel = {}}
    );
    check(token);
    unchanged(node.captured.get(), info(node.source, token).get(), action != TransferAction::Link);
    unchanged(existing.get(), info(target, token).get());
    unchanged(parent, info(node.parent, token, false, node.parent.isAdmin()).get(), false);
    if (choice == TransferConflictChoice::Cancel) {
      throwFileError(FileErrorKind::Cancelled, i18n::tr("transfer.provider.cancelled"));
    }
    if (choice == TransferConflictChoice::Skip) {
      node.result.outcome = TransferOutcome::Skipped;
      return false;
    }
    if (choice == TransferConflictChoice::KeepBoth) {
      // Retry name selection with the captured source; an occupied slot prompts again.
      for (std::uint64_t index = 1; index <= 10000; ++index) {
        const auto stem = filenameStemLength(name, folder(node.captured.get()));
        target = node.parent.child(name.substr(0, stem) + std::format(" ({})", index) + name.substr(stem));
        existing = info(target, token, true);
        if (!existing) {
          break;
        }
      }
      if (existing) {
        throwFileError(FileErrorKind::Exists, i18n::tr("transfer.provider.no-free-name"));
      }
    } else if (
        choice == TransferConflictChoice::Merge && action != TransferAction::Link && request.allowMerge && folders
    ) {
      prepareMerge(node, target, std::move(existing), token);
    } else if (choice != TransferConflictChoice::Replace) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.conflict-unavailable"));
    }
    return true;
  }

  static void validateMoveSource(const Node& node, TransferAction action) {
    if (action != TransferAction::Move) {
      return;
    }
    const bool denied = infoBoolean(node.captured.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE) == false;
    if ((transferDeviceDestination(node.parent)
         && transferDeviceSource(node.source)
         && (node.source.parent()->isDeviceRoot() || denied))
        || (node.source.uri().starts_with("afc:") && denied)) {
      fail(FileErrorKind::Denied, "transfer.provider.device-source-protected");
    }
  }
  void execute(
      Node& node, const CancelToken& token, std::atomic<std::uint64_t>& bytes, const Choose& choose,
      transfer::Work* nativeCopies, transfer::Writeback& writeback, bool retry, unsigned depth = 0
  ) {
    if (retry) {
      if (retries(node) == 0) {
        return;
      }
    } else if (
        (node.published && !node.merged)
        || node.result.outcome == TransferOutcome::Copied
        || node.result.outcome == TransferOutcome::Moved
        || node.result.outcome == TransferOutcome::Linked
        || node.result.outcome == TransferOutcome::Skipped
    ) {
      return;
    }
    const bool alreadyMerged = node.merged;
    const auto action = actionFor(node);
    node.result.retryable = false;
    node.result.error.reset();
    try {
      check(token);
      if (depth > 128) {
        fail(FileErrorKind::Unsupported, "transfer.provider.depth-limit");
      }
      if (!node.captured || !trustsListing(node.source)) {
        auto source = info(node.source, token);
        if (node.captured) {
          unchanged(node.captured.get(), source.get(), !node.merged && action != TransferAction::Link);
        } else {
          node.captured = std::move(source);
        }
      }
      validateMoveSource(node, action);
      auto parent = info(node.parent, token, false, node.parent.isAdmin());
      if (g_file_info_get_file_type(parent.get()) != G_FILE_TYPE_DIRECTORY
          || (readIsSymlink(parent.get()) && !node.parent.isAdmin())) {
        throwFileError(FileErrorKind::NotDirectory, i18n::tr("transfer.provider.not-folder"));
      }
      if (g_file_info_has_attribute(parent.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE)
          && !g_file_info_get_attribute_boolean(parent.get(), G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE)) {
        throwFileError(FileErrorKind::ReadOnly, i18n::tr("transfer.provider.read-only"));
      }
      const bool administrator = node.source.isAdmin() || node.parent.isAdmin();
      if ((action != TransferAction::Link
           && (transferLocationsEqual(node.source, node.parent)
               || (folder(node.captured.get()) && transferLocationInside(node.parent, node.source))))
          || (administrator && folder(node.captured.get()) && adminContains(node.source, node.parent, token))) {
        fail(FileErrorKind::WouldRecurse, "transfer.provider.into-itself");
      }
      auto name = exactTarget && depth == 0 ? exactTarget->basename() : node.source.basename();
      if (!name || !validName(*name)) {
        fail(FileErrorKind::InvalidArgument, "transfer.provider.root-source");
      }
      destinationName(node.parent, *name);
      auto target = node.parent.child(*name);
      const auto linkPath = action == TransferAction::Link ? transferLinkTarget(node.source, target) : std::nullopt;
      const bool sameTarget = transferLocationsEqual(node.source, target)
          || (linkPath && linkPath == transferLinkTarget(target, node.source));
      bool keepBoth = sameTarget && action != TransferAction::Move;
      if (transferLocationsEqual(node.source, target) && action == TransferAction::Move) {
        node.result.outcome = TransferOutcome::Skipped;
        return;
      }
      auto existing = info(target, token, true);
      if (administrator
          && existing
          && readFileIdentity(existing.get())
          && readFileIdentity(existing.get()) == readFileIdentity(node.captured.get())) {
        if (action == TransferAction::Move) {
          node.result.outcome = TransferOutcome::Skipped;
          return;
        }
        keepBoth = true;
      }
      std::uint64_t number = 0;
      while (keepBoth && existing) {
        if (++number > 10000) {
          fail(FileErrorKind::Exists, "transfer.provider.no-free-name");
        }
        const auto stem = filenameStemLength(*name, folder(node.captured.get()));
        target = node.parent.child(name->substr(0, stem) + std::format(" ({})", number) + name->substr(stem));
        existing = info(target, token, true);
      }
      if (administrator && existing && folder(existing.get())) {
        for (const auto& selected : request.sources) {
          if (localLocation(selected) && adminContains(target, selected, token)) {
            fail(FileErrorKind::WouldRecurse, "transfer.provider.destination-contains-source");
          }
        }
      }
      if (existing && !node.merged && !resolveConflict(node, *name, target, existing, parent.get(), token, choose)) {
        return;
      }
      if (!node.merged
          && !existing
          && action != TransferAction::Link
          && node.parent.isNative()
          && folder(node.captured.get())
          && trustsListing(node.source)) {
        createForItems(node, target, token);
      }
      if (node.merged) {
        executeMerge(node, token, bytes, choose, nativeCopies, writeback, retry && alreadyMerged, depth);
        return;
      }
      if (operationHistory && !node.inCreated) {
        operationHistory->beforeTransfer(node.source, target);
      }
      if (nativeCopies && (request.action == TransferAction::Copy || node.inCreated) && node.parent.isNative()) {
        download(node, target, parent.get(), existing.get(), *nativeCopies);
        return;
      }
      if (transferDeviceDestination(node.parent)) {
        uploadDevice(node, target, parent.get(), existing.get(), token, bytes, nativeCopies);
        return;
      }
      Fd nativeParent;
      transfer::Writeback::Volume* volume = nullptr;
      if (const auto path = node.parent.nativePath()) {
        nativeParent = checkedFd(::open(path->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        volume = &writeback.observe(
            nativeParent.get(), statFd(nativeParent.get()).st_dev, action == TransferAction::Move || existing
        );
      }
      const auto validateParent = [&] {
        unchanged(parent.get(), info(node.parent, token, false, node.parent.isAdmin()).get(), false);
        if (nativeParent.valid()) {
          struct stat current{};
          if (::stat(node.parent.nativePath()->c_str(), &current) != 0
              || !sameIdentity(current, statFd(nativeParent.get()))) {
            fail(FileErrorKind::Changed, "transfer.provider.destination-publish-changed");
          }
        }
      };
      // The entire item is staged out of sight before its final name becomes visible.
      const auto stage = Staging::create(node.parent, token);
      bool retain = false;
      std::shared_ptr<const ProviderCopyEffect> remoteProof;
      try {
        const auto &item = stage.item, &backup = stage.previous;
        auto tree = stageItem(node, item, token, bytes, nativeCopies);
        remoteProof = prepareHistory(node, target, item, static_cast<bool>(existing), token);
        auto operation = operationHistory ? operationHistory->prepareProvider(node.source, target, item) : nullptr;
        validateParent();
        if (existing) {
          if (volume) {
            writeback.flush(*volume);
            validateParent();
          }
          unchanged(existing.get(), info(target, token).get());
          rename(target, backup, token);
        }
        try {
          rename(item, target, token);
        } catch (...) {
          if (existing) {
            try {
              rename(backup, target, CancelToken{});
            } catch (...) {
              retain = true;
              node.published = true;
              node.result.destination = backup;
              throwFileError(FileErrorKind::Other, i18n::tr(kPublicationFailedKey, "path", stage.folder.uri()));
            }
          }
          throw;
        }
        node.result.destination = target;
        node.published = true;
        if (volume) {
          writeback.published(*volume, node.result, action == TransferAction::Move);
        }
        node.destinationStamp = info(target, token);
        if (volume && (action == TransferAction::Move || (existing && volume->removable))) {
          writeback.flush(*volume);
          validateParent();
          unchanged(node.destinationStamp.get(), info(target, token).get());
          if (tree && action == TransferAction::Move) {
            validate(*tree, token);
          }
        }
        if (operationHistory) {
          operationHistory->published(operation);
        }
        if (remoteProof && collectingRemote) {
          try {
            remoteProof->published(token, existing ? std::optional(backup) : std::nullopt);
            if (action != TransferAction::Move) {
              remoteEffects.push_back(std::move(remoteProof));
            }
          } catch (const FileErrorException& error) {
            disableRemoteHistory();
            if (existing) {
              retain = true;
              throwFileError(
                  error.error().kind, withPathNote(error.error().message, kReplacementRemainsKey, stage.folder.uri())
              );
            }
          }
        }
        if (action == TransferAction::Move) {
          completeMove(*tree, remoteProof, token);
        }
        node.result.outcome = action == TransferAction::Move ? TransferOutcome::Moved
            : action == TransferAction::Link                 ? TransferOutcome::Linked
                                                             : TransferOutcome::Copied;
        node.result.error.reset();
        stage.discard();
        if (volume && (action == TransferAction::Move || existing)) {
          writeback.markDirty(*volume, node.result);
        }
      } catch (...) {
        if (remoteProof && action == TransferAction::Move) {
          remoteProof->preserveInactive();
        }
        auto error = currentFileError();
        // After publication the stage holds the only copy of a replaced destination.
        if (!retain && node.published && existing) {
          retain = true;
          error.message = withPathNote(error.message, kPreviousRemainsKey, stage.folder.uri());
        }
        if (!retain) {
          try {
            stage.discard();
          } catch (...) {
            throwFileError(
                FileErrorKind::Other,
                withPathNote(error.message, "transfer.provider.staging-remains", stage.folder.uri())
            );
          }
        }
        throw FileErrorException(error);
      }
    } catch (...) {
      node.result.error = currentFileError();
      node.result.outcome = node.published || node.merged       ? TransferOutcome::Partial
          : node.result.error->kind == FileErrorKind::Cancelled ? TransferOutcome::Cancelled
                                                                : TransferOutcome::Failed;
      node.result.retryable = !node.published
          && !node.merged
          && node.captured
          && node.result.error->kind != FileErrorKind::Changed
          && node.result.error->kind != FileErrorKind::Unsupported
          && node.result.error->kind != FileErrorKind::Cancelled;
    }
  }
};

luciole::ProviderTransfer::ProviderTransfer(TransferRequest request, std::optional<Location> exactTarget)
    : m_state(std::make_unique<State>(std::move(request))) {
  m_state->exactTarget = std::move(exactTarget);
}
luciole::ProviderTransfer::~ProviderTransfer() = default;
bool luciole::ProviderTransfer::hasRetryableSource(std::size_t index) const {
  return index >= m_state->roots.size() || retries(*m_state->roots[index]) > 0;
}
std::size_t luciole::ProviderTransfer::retryable() const {
  std::size_t result = 0;
  for (const auto& node : m_state->roots) {
    result += retries(*node);
  }
  return result;
}
std::vector<luciole::TransferResult> luciole::ProviderTransfer::run(
    const CancelToken& token, std::atomic<std::uint64_t>& bytes, std::atomic<std::size_t>& completed,
    const Choose& choose, transfer::Work* nativeCopies, bool captureRemoteHistory,
    const std::function<void(std::span<const Location>)>& measure
) {
  auto& state = *m_state;
  state.operationHistory = nativeCopies ? nativeCopies->operationHistory : nullptr;
  const bool retry = !state.roots.empty();
  transfer::Writeback localWriteback;
  auto& writeback = nativeCopies ? nativeCopies->writeback : localWriteback;
  if (!captureRemoteHistory) {
    state.disableRemoteHistory();
  }
  if (!retry) {
    state.collectingRemote = captureRemoteHistory;
    if (state.request.action == TransferAction::Move && state.collectingRemote) {
      std::vector<Location> paths;
      paths.reserve(state.request.sources.size() <= 128 ? state.request.sources.size() * 2 : 0);
      state.collectingRemote = !state.request.sources.empty() && state.request.sources.size() <= 128;
      for (const auto& source : state.request.sources) {
        if (!state.collectingRemote) {
          break;
        }
        const auto name = source.basename();
        if (!name || !validName(*name) || !transferLinkTarget(source, state.request.destination)) {
          state.collectingRemote = false;
          break;
        }
        for (const auto& path : {source, state.request.destination.child(*name)}) {
          for (const auto& previous : paths) {
            const auto a = transferLinkTarget(path, previous), b = transferLinkTarget(previous, path);
            if (a && b && (*a == *b || a->starts_with(*b + "/") || b->starts_with(*a + "/"))) {
              state.collectingRemote = false;
              break;
            }
          }
          paths.push_back(path);
        }
      }
    }
    for (const auto& source : state.request.sources) {
      state.roots.push_back(std::make_unique<Node>(source, state.request.destination, state.roots.size()));
    }
  }
  std::vector<TransferResult> results;
  results.reserve(state.roots.size());
  // Classify support and duplicate/nested URI coverage once so measurement and execution share the same root set.
  std::vector<bool> supported(state.roots.size(), false);
  std::vector<bool> covered(state.roots.size(), false);
  bool allSupported = true;
  if (!retry && state.request.sources.size() <= 4096) {
    for (std::size_t i = 0; i < state.roots.size(); ++i) {
      supported[i] = transferSupported(state.roots[i]->source, state.roots[i]->parent);
      allSupported &= supported[i];
    }
    std::set<std::string> seen;
    for (std::size_t i = 0; i < state.roots.size(); ++i) {
      if (token.cancelled()) {
        break;
      }
      if (!supported[i]) {
        continue;
      }
      const auto& node = state.roots[i];
      covered[i] = !seen.insert(node->source.uri()).second;
      if (!covered[i] && state.request.action != TransferAction::Link) {
        for (std::size_t j = 0; j < state.roots.size(); ++j) {
          if (j != i && supported[j] && transferLocationInside(node->source, state.roots[j]->source)) {
            covered[i] = true;
            break;
          }
        }
      }
    }
  }
  if (measure) {
    std::vector<Location> uncovered;
    const bool measurable = !retry
        && state.request.action != TransferAction::Link
        && state.request.sources.size() <= 4096
        && !token.cancelled()
        && allSupported;
    if (measurable) {
      uncovered.reserve(state.roots.size());
      for (std::size_t i = 0; i < state.roots.size(); ++i) {
        if (!covered[i]) {
          uncovered.push_back(state.roots[i]->source);
        }
      }
    }
    measure(uncovered);
  }
  for (std::size_t i = 0; i < state.roots.size(); ++i) {
    auto& node = state.roots[i];
    if (retry && retries(*node) == 0) {
      completed.fetch_add(1);
      continue;
    }
    try {
      if (state.request.sources.size() > 4096) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.too-many-sources"));
      }
      if (!transferSupported(node->source, node->parent)) {
        throwFileError(
            FileErrorKind::Unsupported,
            transferDeviceSource(node->source) ? i18n::tr("transfer.provider.device-source")
                                               : i18n::tr("transfer.provider.unsupported-location")
        );
      }
      if (state.request.action == TransferAction::Link && !transferLinkTarget(node->source, node->parent)) {
        throwFileError(FileErrorKind::Unsupported, i18n::tr("transfer.provider.symlink-namespace"));
      }
      if (covered[i]) {
        node->result.outcome = TransferOutcome::Skipped;
      } else {
        if (nativeCopies && nativeCopies->nameObserver) {
          if (const auto base = node->source.basename()) {
            nativeCopies->nameObserver(*base);
          }
        }
        state.execute(*node, token, bytes, choose, nativeCopies, writeback, retry);
      }
    } catch (...) {
      node->result.error = currentFileError();
    }
    completed.fetch_add(1);
  }
  const bool failedFlush = writeback.finish();
  for (auto& node : state.roots) {
    if (failedFlush) {
      refreshMerge(*node);
    }
    results.push_back(node->result);
  }
  if (!captureRemoteHistory) {
    for (auto& node : state.roots) {
      if (node->mergeRetired) {
        releaseMerge(*node);
      }
    }
  }
  return results;
}

std::optional<std::size_t> luciole::ProviderTransfer::completedCopies() const {
  std::size_t count = 0;
  for (const auto& node : m_state->roots) {
    const auto copied = copiedCount(*node);
    if (!copied) {
      return std::nullopt;
    }
    count += *copied;
  }
  return count;
}

std::shared_ptr<const luciole::CopyReceipt> luciole::ProviderTransfer::takeCopyReceipt(const CancelToken& token) {
  if (m_state->request.action == TransferAction::Move) {
    return {};
  }
  const auto count = completedCopies();
  auto effects = std::move(m_state->remoteEffects);
  const bool complete = std::exchange(m_state->collectingRemote, false) && count && *count == effects.size();
  if (complete) {
    try {
      return ProviderCopyReceipt::capture(effects, token, m_state->request.action);
    } catch (const FileErrorException&) { /* Optional history does not change completed copy outcomes. */
    }
  }
  for (const auto& effect : effects) {
    effect->preserveInactive();
  }
  return {};
}

std::shared_ptr<const luciole::MoveReceipt> luciole::ProviderTransfer::takeMoveReceipt(const CancelToken& token) {
  if (m_state->request.action != TransferAction::Move) {
    return {};
  }
  std::size_t moved = 0;
  bool complete = true;
  auto effects = std::move(m_state->remoteEffects);
  for (const auto& node : m_state->roots) {
    const auto count = moveCount(*node);
    complete &= count.has_value();
    if (count) {
      moved += *count;
    }
    if (node->mergeSource) {
      effects.push_back(node->mergeSource);
    }
    if (node->mergeRetired) {
      releaseMerge(*node);
    }
  }
  complete &= std::exchange(m_state->collectingRemote, false) && moved == effects.size();
  if (complete) {
    try {
      if (auto receipt = ProviderMoveReceipt::capture(effects, token)) {
        return receipt;
      }
    } catch (const FileErrorException&) { /* Optional capture leaves completed Move effects intact. */
    }
  }
  for (const auto& effect : effects) {
    effect->preserveInactive();
  }
  return {};
}
