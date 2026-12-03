#include "fs/file_query.h"

#include "fs/background_job.h"
#include "fs/custom_icons.h"
#include "fs/gio_interop.h"
#include "fs/native_listing.h"
#include "i18n/i18n.h"

#include <cerrno>
#include <format>
#include <memory>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>

void luciole::queryEntryIdentities(
    DirectoryEntries entries, std::vector<std::uint64_t> ids, const CancelToken& token,
    std::move_only_function<void(std::expected<EntryIdentities, FileError>)> done
) {
  runJob<EntryIdentities>(
      token,
      [entries = std::move(entries), ids = std::move(ids), token] {
        EntryIdentities result;
        std::unordered_set<std::uint64_t> wanted(ids.begin(), ids.end());
        std::unordered_map<const BrowseCatalogue*, std::vector<std::size_t>> queried;
        std::unordered_map<std::string_view, const DirectoryEntry*> bulk;
        NativeListing listing;
        if (wanted.size() > 512 && entries.catalogue()) {
          listing = listNativeFolder(*entries.catalogue()->folder->nativePath(), 0, gioCancellable(token));
          if (!listing.unsupported) {
            for (const auto& entry : listing.entries) {
              bulk.emplace(entry.name, &entry);
            }
          }
        }
        for (std::size_t i = 0; i < entries.size() && !token.cancelled() && !wanted.empty(); ++i) {
          const auto brief = entries.brief(i);
          if (!wanted.erase(brief.id)) {
            continue;
          }
          if (const auto* known = entries.known(i)) {
            if (auto identity = known->identity()) {
              result.emplace(brief.id, std::move(*identity));
            }
            continue;
          }
          const auto row = entries.catalogueRow(i);
          if (!row) {
            continue;
          }
          queried[row->catalogue].push_back(row->index);
          if (const auto found = bulk.find(brief.name); found != bulk.end()) {
            if (auto identity = found->second->identity()) {
              result.emplace(brief.id, std::move(*identity));
            }
            continue;
          }
          const auto file = gioFile(entries.location(i));
          const GioPtr<GFileInfo> info(g_file_query_info(
              file.get(), G_FILE_ATTRIBUTE_ID_FILE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM,
              G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), nullptr
          ));
          if (info) {
            if (auto identity = readFileIdentity(info.get())) {
              result.emplace(brief.id, std::move(*identity));
            }
          }
        }
        for (const auto& [catalogue, rows] : queried) {
          const auto validation = validateCatalogueRows(*catalogue, rows, gioCancellable(token));
          if (validation.parentChanged || validation.unavailable) {
            for (const auto index : rows) {
              result.erase(catalogue->brief(index).id);
            }
          } else {
            for (const auto index : validation.changed) {
              result.erase(catalogue->brief(index).id);
            }
          }
        }
        return result;
      },
      std::move(done)
  );
}

luciole::FileDetails luciole::readFileDetails(const Location& location, const CancelToken& token) {
  GError* rawError = nullptr;
  const GioPtr<GFileInfo> info(g_file_query_info(
      gioFile(location).get(),
      G_FILE_ATTRIBUTE_STANDARD_TYPE
      "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_SIZE
      "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE "," G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE
      "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_TIME_ACCESS "," G_FILE_ATTRIBUTE_TIME_CREATED
      "," G_FILE_ATTRIBUTE_OWNER_USER "," G_FILE_ATTRIBUTE_OWNER_GROUP "," G_FILE_ATTRIBUTE_UNIX_MODE
      "," G_FILE_ATTRIBUTE_ETAG_VALUE "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_ID_FILE
      "," G_FILE_ATTRIBUTE_ID_FILESYSTEM "," G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET,
      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), &rawError
  ));
  const GErrorPtr error(rawError);
  if (!info) {
    throw FileErrorException(error ? fileError(*error) : FileError{FileErrorKind::Other, "Metadata unavailable"});
  }
  FileDetails details;
  if (g_file_info_get_attribute_type(info.get(), G_FILE_ATTRIBUTE_STANDARD_TYPE) == G_FILE_ATTRIBUTE_TYPE_UINT32) {
    details.type = fileType(g_file_info_get_file_type(info.get()));
  }
  details.metadata = readEntryMetadata(info.get());
  if (const char* etag = g_file_info_get_etag(info.get())) {
    details.etag = etag;
  }
  details.contentRevision = readChangeRevision(info.get());
  details.identity = readFileIdentity(info.get());
  if (g_file_info_get_attribute_type(info.get(), G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME)
      == G_FILE_ATTRIBUTE_TYPE_STRING) {
    details.displayName = g_file_info_get_display_name(info.get());
  }
  details.typeDescription = fileTypeDescription(details.type, readIsSymlink(info.get()), readContentType(info.get()));
  if (g_file_info_get_attribute_type(info.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE) == G_FILE_ATTRIBUTE_TYPE_UINT64) {
    details.size = g_file_info_get_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE);
  }
  if (g_file_info_get_attribute_type(info.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED) == G_FILE_ATTRIBUTE_TYPE_UINT64) {
    details.modifiedSeconds = g_file_info_get_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_TIME_MODIFIED);
  }
  if (g_file_info_get_attribute_type(info.get(), G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET)
      == G_FILE_ATTRIBUTE_TYPE_BYTE_STRING) {
    const char* target = g_file_info_get_symlink_target(info.get());
    const GString display(g_filename_display_name(target));
    details.linkTarget = display.get();
  }
  return details;
}

void luciole::queryFileDetails(
    const Location& location, const CancelToken& token,
    std::move_only_function<void(std::expected<FileDetails, FileError>)> done
) {
  runJob<FileDetails>(
      token, [location, token] { return readFileDetails(location, token); },
      [token, done = std::move(done)](auto reply) mutable {
        if (!token.cancelled()) {
          done(std::move(reply));
        }
      }
  );
}

void luciole::queryFileIcon(
    const Location& location, const CancelToken& token,
    std::move_only_function<void(std::expected<FileIconSource, FileError>)> done
) {
  runJob<FileIconSource>(
      token,
      [location, token] {
        GError* rawError = nullptr;
        const GioPtr<GFileInfo> info(g_file_query_info(
            gioFile(location).get(),
            G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_ICON,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, gioCancellable(token), &rawError
        ));
        const GErrorPtr error(rawError);
        if (!info) {
          throw FileErrorException(error ? fileError(*error) : FileError{FileErrorKind::Other, "Icon unavailable"});
        }
        if (g_file_info_get_file_type(info.get()) == G_FILE_TYPE_DIRECTORY) {
          if (const auto path = location.nativePath()) {
            if (auto custom = customFolderIcon(*path)) {
              return std::move(*custom);
            }
          }
        }
        return readFileIcon(info.get(), location);
      },
      [token, done = std::move(done)](auto reply) mutable {
        if (!token.cancelled()) {
          done(std::move(reply));
        }
      }
  );
}

void luciole::queryFileType(
    const Location& location, const CancelToken& token,
    std::move_only_function<void(std::expected<FileType, FileError>)> done
) {
  if (const auto path = location.nativePath()) {
    runJob<FileType>(
        token,
        [path = *path, token] {
          if (token.cancelled()) {
            throwFileError(FileErrorKind::Cancelled, i18n::tr("common.cancelled"));
          }
          struct stat info{};
          if (::stat(path.c_str(), &info) < 0) {
            const auto error = errnoError(errno);
            throw FileErrorException({error.kind, "Cannot open symbolic link target: " + error.message});
          }
          return S_ISDIR(info.st_mode) ? FileType::Directory
              : S_ISREG(info.st_mode)  ? FileType::Regular
                                       : FileType::Special;
        },
        [token, done = std::move(done)](auto reply) mutable {
          if (!token.cancelled()) {
            done(std::move(reply));
          }
        }
    );
    return;
  }
  using Done = std::move_only_function<void(std::expected<FileType, FileError>)>;
  const auto file = gioFile(location);
  g_file_query_info_async(
      file.get(), G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, gioCancellable(token),
      [](GObject* source, GAsyncResult* result, gpointer raw) {
        const std::unique_ptr<Done> done(static_cast<Done*>(raw));
        GError* rawError = nullptr;
        const GioPtr<GFileInfo> info(g_file_query_info_finish(G_FILE(source), result, &rawError));
        const GErrorPtr error(rawError);
        if (error && g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
          return;
        }
        if (error) {
          (*done)(std::unexpected(fileError(*error)));
        } else if (g_file_info_get_file_type(info.get()) == G_FILE_TYPE_SYMBOLIC_LINK) {
          (*done)(
              std::unexpected(FileError{FileErrorKind::Unavailable, i18n::tr("location.listing.link-target-missing")})
          );
        } else {
          (*done)(fileType(g_file_info_get_file_type(info.get())));
        }
      },
      new Done(std::move(done))
  );
}

void luciole::queryFilesystemFacts(
    const Location& root, const CancelToken& token,
    std::move_only_function<void(std::expected<FilesystemFacts, FileError>)> done
) {
  using Done = std::move_only_function<void(std::expected<FilesystemFacts, FileError>)>;
  const auto file = gioFile(root);
  g_file_query_filesystem_info_async(
      file.get(),
      G_FILE_ATTRIBUTE_FILESYSTEM_SIZE "," G_FILE_ATTRIBUTE_FILESYSTEM_FREE "," G_FILE_ATTRIBUTE_FILESYSTEM_TYPE,
      G_PRIORITY_DEFAULT, gioCancellable(token),
      [](GObject* source, GAsyncResult* result, gpointer raw) {
        const std::unique_ptr<Done> done(static_cast<Done*>(raw));
        GError* rawError = nullptr;
        const GioPtr<GFileInfo> info(g_file_query_filesystem_info_finish(G_FILE(source), result, &rawError));
        const GErrorPtr error(rawError);
        if (error && g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
          return;
        }
        if (error || info == nullptr) {
          (*done)(std::unexpected(
              error ? fileError(*error) : FileError{FileErrorKind::Other, i18n::tr("common.unknown-error")}
          ));
          return;
        }
        const char* type = g_file_info_get_attribute_string(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_TYPE);
        FilesystemFacts facts;
        facts.type = type ? type : "";
        facts.size = g_file_info_get_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_SIZE);
        facts.free = g_file_info_get_attribute_uint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
        (*done)(std::move(facts));
      },
      new Done(std::move(done))
  );
}

std::optional<luciole::FileError> luciole::enumerateChildren(
    const Location& parent, const CancelToken& token, const std::function<bool(const ChildInfo&)>& visit
) {
  auto* cancellable = gioCancellable(token);
  GError* raw = nullptr;
  const GioPtr<GFileEnumerator> enumerator(g_file_enumerate_children(
      gioFile(parent).get(),
      G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE
                                     "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN,
      G_FILE_QUERY_INFO_NONE, cancellable, &raw
  ));
  while (enumerator && !g_cancellable_is_cancelled(cancellable)) {
    const GioPtr<GFileInfo> info(g_file_enumerator_next_file(enumerator.get(), cancellable, &raw));
    if (!info) {
      break;
    }
    const char* name = g_file_info_get_name(info.get());
    const char* display = g_file_info_get_display_name(info.get());
    const ChildInfo child{
        .name = name,
        .displayName = display ? display : name,
        .type = fileType(g_file_info_get_file_type(info.get())),
        .hidden = g_file_info_get_attribute_boolean(info.get(), G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
            || (name && name[0] == '.'),
    };
    if (!visit(child)) {
      break;
    }
  }
  const GErrorPtr error(raw);
  if (enumerator) {
    g_file_enumerator_close(enumerator.get(), cancellable, nullptr);
  }
  if (error && !g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    return fileError(*error);
  }
  return std::nullopt;
}

namespace {
  class ChildQuery {
  public:
    ChildQuery(
        const luciole::Location& parent, luciole::CancelToken token,
        std::function<bool(const luciole::ChildInfo&)> visit,
        std::function<void(std::optional<luciole::FileError>)> completed
    )
        : m_file(luciole::gioFile(parent)), m_token(std::move(token)), m_visit(std::move(visit)),
          m_completed(std::move(completed)) {}

    void start() {
      if (m_token.cancelled()) {
        finish();
        return;
      }
      g_file_enumerate_children_async(
          m_file.get(),
          G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE
                                         "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN,
          G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, luciole::gioCancellable(m_token),
          [](GObject* source, GAsyncResult* result, gpointer data) {
            auto& self = *static_cast<ChildQuery*>(data);
            GError* raw = nullptr;
            self.m_enumerator.reset(g_file_enumerate_children_finish(G_FILE(source), result, &raw));
            self.recordError(raw);
            if (!self.m_enumerator) {
              self.finish();
            } else if (self.m_token.cancelled()) {
              self.close();
            } else {
              self.next();
            }
          },
          this
      );
    }

  private:
    void recordError(GError* raw) {
      const luciole::GErrorPtr error(raw);
      if (error && !m_error && !g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        m_error = luciole::fileError(*error);
      }
    }
    void next() {
      g_file_enumerator_next_files_async(
          m_enumerator.get(), 64, G_PRIORITY_DEFAULT, luciole::gioCancellable(m_token),
          [](GObject* source, GAsyncResult* result, gpointer data) {
            auto& self = *static_cast<ChildQuery*>(data);
            GError* raw = nullptr;
            auto* files = g_file_enumerator_next_files_finish(G_FILE_ENUMERATOR(source), result, &raw);
            self.recordError(raw);
            bool more = files != nullptr && !self.m_error && !self.m_token.cancelled();
            try {
              for (auto* node = files; node && more; node = node->next) {
                auto* info = G_FILE_INFO(node->data);
                const char* name = g_file_info_get_name(info);
                const char* display = g_file_info_get_display_name(info);
                more = self.m_visit({
                           .name = name,
                           .displayName = display ? display : name,
                           .type = luciole::fileType(g_file_info_get_file_type(info)),
                           .hidden = g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
                               || (name && name[0] == '.'),
                       })
                    && !self.m_token.cancelled();
              }
            } catch (...) {
              self.m_error = luciole::currentFileError();
              more = false;
            }
            g_list_free_full(files, g_object_unref);
            if (more) {
              self.next();
            } else {
              self.close();
            }
          },
          this
      );
    }
    void close() {
      // Cancellation must not abandon the provider's enumerator or move its final release onto a worker.
      g_file_enumerator_close_async(
          m_enumerator.get(), G_PRIORITY_DEFAULT, nullptr,
          [](GObject* source, GAsyncResult* result, gpointer data) {
            auto& self = *static_cast<ChildQuery*>(data);
            GError* raw = nullptr;
            (void)g_file_enumerator_close_finish(G_FILE_ENUMERATOR(source), result, &raw);
            self.recordError(raw);
            self.finish();
          },
          this
      );
    }
    void finish() {
      const std::unique_ptr<ChildQuery> self(this);
      auto completed = std::move(m_completed);
      auto error = m_token.cancelled() ? std::nullopt : std::move(m_error);
      m_visit = {};
      m_enumerator.reset();
      m_file.reset();
      completed(std::move(error));
    }
    luciole::GioPtr<GFile> m_file;
    luciole::GioPtr<GFileEnumerator> m_enumerator;
    luciole::CancelToken m_token;
    std::function<bool(const luciole::ChildInfo&)> m_visit;
    std::function<void(std::optional<luciole::FileError>)> m_completed;
    std::optional<luciole::FileError> m_error;
  };
} // namespace

void luciole::queryChildren(
    const Location& parent, const CancelToken& token, std::function<bool(const ChildInfo&)> visit,
    std::function<void(std::optional<FileError>)> completed
) {
  auto request = std::make_unique<ChildQuery>(parent, token, std::move(visit), std::move(completed));
  request.release()->start();
}
