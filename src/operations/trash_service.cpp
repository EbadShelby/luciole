#include "operations/trash_service.h"

#include "fs/background_job.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "fs/system_mounts.h"
#include "i18n/i18n.h"
#include "operations/trash_item.h"
#include "operations/trash_receipt.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {
  struct Parent {
    std::string path;
    luciole::Fd directory;
    explicit Parent(std::string path)
        : path(std::move(path)),
          directory(luciole::checkedFd(::open(this->path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC))) {}
  };
  struct Target {
    luciole::Location location;
    std::string name;
    luciole::Fd item;
    std::shared_ptr<Parent> parent;
    Target(luciole::Location location, std::string name, std::shared_ptr<Parent> parent)
        : location(std::move(location)), name(std::move(name)),
          item(
              luciole::checkedFd(::openat(parent->directory.get(), this->name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC))
          ),
          parent(std::move(parent)) {}

    void checkCurrent() const {
      const auto currentParent = luciole::checkedFd(::open(parent->path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
      if (!luciole::sameIdentity(luciole::statFd(parent->directory.get()), luciole::statFd(currentParent.get()))) {
        luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("trash.move.parent-changed"));
      }
      struct stat current{};
      if (::fstatat(parent->directory.get(), name.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0) {
        luciole::throwErrno(errno);
      }
      if (!luciole::sameIdentity(luciole::statFd(item.get()), current)) {
        luciole::throwFileError(luciole::FileErrorKind::Changed, i18n::tr("trash.move.item-replaced"));
      }
    }

    luciole::DirectoryEntry deletionCandidate(const luciole::CancelToken& token) const {
      checkCurrent();
      const auto info = luciole::queryTrashItem(location, token);
      const auto identity = info.identity();
      checkCurrent();
      luciole::DirectoryEntry entry{
          .place = location,
          .name = name,
          .type = info.type,
          .symlink = info.symlink,
          .size = info.size,
          .modifiedSeconds = info.modified
      };
      const luciole::GString display(g_filename_display_name(name.c_str()));
      entry.setDisplayName(display.get());
      entry.setIdentity(identity.id);
      entry.setEtag(identity.etag);
      return entry;
    }
  };
  struct Prepared {
    std::map<std::string, std::shared_ptr<Parent>> parents;
    std::vector<std::unique_ptr<Target>> targets;
  };
  struct Reply {
    std::shared_ptr<Prepared> prepared;
    std::vector<luciole::TrashResult> results;
    bool finished = false;
    std::shared_ptr<const luciole::TrashReceipt> receipt = nullptr;
  };
} // namespace

struct luciole::TrashService::State {
  TrashSnapshot snapshot;
  std::shared_ptr<Prepared> prepared;
  std::shared_ptr<const TrashReceipt> receipt;
  CancelToken token;
  std::atomic<std::size_t> completed{0};
  bool active = false;
  std::function<void()> changed;
  void notify() const {
    const auto callback = changed;
    if (callback) {
      callback();
    }
  }
  static void launch(const std::shared_ptr<State>& owner, std::move_only_function<Reply(const CancelToken&)> work) {
    owner->active = true;
    owner->token = CancelToken{};
    runJob<Reply>(
        owner->token, [token = owner->token, work = std::move(work)] mutable { return work(token); },
        [owner, token = owner->token](JobResult<Reply>&& result) {
          owner->active = false;
          owner->snapshot.error.reset();
          if (!result && result.error().kind != FileErrorKind::Cancelled) {
            owner->snapshot.error = std::move(result.error());
          }
          if (result && result->finished) {
            if (token.cancelled()) {
              for (auto& item : result->results) {
                item.deletionCandidate.reset();
              }
            }
            owner->snapshot.results = std::move(result->results);
            owner->receipt = std::move(result->receipt);
            owner->snapshot.status = TrashStatus::Finished;
            owner->prepared.reset();
          } else if (token.cancelled()) {
            owner->snapshot.status = TrashStatus::Cancelled;
            owner->prepared.reset();
          } else if (!result) {
            owner->snapshot.status = TrashStatus::Error;
            owner->prepared.reset();
          } else {
            owner->prepared = std::move(result->prepared);
            owner->snapshot.status = TrashStatus::Ready;
          }
          owner->notify();
        }
    );
    owner->notify();
  }
  static Reply trashTargets(const std::shared_ptr<State>& owner, const Prepared& prepared, const CancelToken& token) {
    std::vector<Location> parentLocations;
    parentLocations.reserve(prepared.parents.size());
    for (const auto& [path, _] : prepared.parents) {
      parentLocations.push_back(Location::fromPath(path));
    }
    std::vector<Location> targetLocations;
    targetLocations.reserve(prepared.targets.size());
    for (const auto& target : prepared.targets) {
      targetLocations.push_back(target->location);
    }
    const auto parentMounts = openSystemMounts(parentLocations, token, true);
    const auto targetMounts = openSystemMounts(targetLocations, token, false);
    Reply reply{.prepared = {}, .results = {}, .finished = true};
    for (const auto& target : prepared.targets) {
      reply.results.push_back({target->location, TrashOutcome::Cancelled, {}});
    }
    for (std::size_t index = 0; index < prepared.targets.size(); ++index) {
      if (token.cancelled()) {
        break;
      }
      const auto& target = *prepared.targets[index];
      auto& result = reply.results[index];
      try {
        target.checkCurrent();
        if (token.cancelled()) {
          break;
        }
        GError* rawError = nullptr;
        if (g_file_trash(gioFile(target.location).get(), gioCancellable(token), &rawError)) {
          result.outcome = TrashOutcome::Trashed;
        } else {
          const GErrorPtr error(rawError);
          result.error = error ? fileError(*error)
                               : FileError{.kind = FileErrorKind::Other, .message = i18n::tr("trash.move.failed")};
          result.outcome =
              result.error->kind == FileErrorKind::Cancelled ? TrashOutcome::Cancelled : TrashOutcome::Failed;
          if (result.error->kind == FileErrorKind::Unsupported && !token.cancelled()) {
            try {
              result.deletionCandidate = target.deletionCandidate(token);
            } catch (const std::exception&) {
              // An optional deletion offer must not replace the original Trash failure.
              if (token.cancelled() || currentFileError().kind == FileErrorKind::Cancelled) {
                result.outcome = TrashOutcome::Cancelled;
              }
            }
          }
        }
      } catch (const std::exception&) {
        result.outcome = TrashOutcome::Failed;
        result.error = currentFileError();
      }
      owner->completed.fetch_add(1);
    }
    reply.receipt = captureReceipt(prepared, reply.results);
    return reply;
  }
  // After every move: trashing one hard link changes the others' recorded facts.
  static std::shared_ptr<const TrashReceipt>
  captureReceipt(const Prepared& prepared, const std::vector<TrashResult>& results) {
    std::vector<TrashRecord> records;
    try {
      for (std::size_t index = 0; index < results.size(); ++index) {
        if (results[index].outcome == TrashOutcome::Trashed) {
          const auto& target = *prepared.targets[index];
          records.push_back(TrashReceipt::capture(target.location, target.parent->directory.get(), target.item.get()));
        }
      }
    } catch (const std::exception&) {
      // The items are in Trash; they can be restored from there, only Undo is unavailable.
      return {};
    }
    return records.empty() ? nullptr : std::make_shared<const TrashReceipt>(std::move(records));
  }
  // Keeps automounted folders from going idle while their items are checked and moved.
  static std::vector<Fd> openMounts(const std::vector<TrashRecord>& records, const CancelToken& token) {
    std::vector<Location> locations;
    for (const auto& record : records) {
      locations.push_back(record.original);
      if (record.trashed()) {
        locations.push_back(Location::fromPath(record.trashedPath));
      }
    }
    return openSystemMounts(locations, token, false);
  }
  void begin(TrashStatus status, const std::vector<TrashRecord>& records) {
    prepared.reset();
    receipt.reset();
    completed.store(0);
    snapshot = {.status = status, .results = {}, .error = {}};
    for (const auto& record : records) {
      if (status != TrashStatus::Restoring || record.trashed()) {
        snapshot.results.push_back({record.original, TrashOutcome::Cancelled, {}});
      }
    }
  }
};

luciole::TrashService::TrashService() : m_state(std::make_shared<State>()) {}
luciole::TrashService::~TrashService() {
  m_state->changed = {};
  cancel();
}
void luciole::TrashService::setChangedCallback(std::function<void()> callback) {
  m_state->changed = std::move(callback);
}
bool luciole::TrashService::busy() const { return m_state->active; }
bool luciole::TrashService::canTrash() const { return !busy() && m_state->prepared != nullptr; }
std::size_t luciole::TrashService::completed() const { return m_state->completed.load(); }
const luciole::TrashSnapshot& luciole::TrashService::snapshot() const { return m_state->snapshot; }
void luciole::TrashService::cancel() {
  m_state->token.cancel();
  m_state->prepared.reset();
  if (!busy() && m_state->snapshot.status != TrashStatus::Finished) {
    m_state->snapshot.status = TrashStatus::Cancelled;
  }
}
bool luciole::TrashService::prepare(const Location& parent, std::vector<Location> sources) {
  return prepareSources(parent, std::move(sources));
}
bool luciole::TrashService::prepare(std::vector<Location> sources) {
  return prepareSources(std::nullopt, std::move(sources));
}
bool luciole::TrashService::prepareSources(const std::optional<Location>& parent, std::vector<Location> sources) {
  if (busy() || sources.empty() || sources.size() > 4096) {
    return false;
  }
  m_state->prepared.reset();
  m_state->receipt.reset();
  m_state->completed.store(0);
  m_state->snapshot = {.status = TrashStatus::Preparing, .results = {}, .error = {}};
  for (const auto& source : sources) {
    m_state->snapshot.results.push_back({source, TrashOutcome::Cancelled, {}});
  }
  State::launch(m_state, [parent, sources = std::move(sources)](const CancelToken& token) {
    const auto expectedParent = parent ? parent->nativePath() : std::nullopt;
    if (parent && !expectedParent) {
      throwFileError(FileErrorKind::Unsupported, i18n::tr("trash.move.remote-unsupported"));
    }
    const auto sourceMounts = openSystemMounts(sources, token, false);
    const auto parentMount = parent ? openSystemMount(*parent, token, true) : Fd{};
    auto prepared = std::make_shared<Prepared>();
    std::set<std::string, std::less<>> paths;
    for (const auto& source : sources) {
      if (token.cancelled()) {
        return Reply{};
      }
      const auto native = source.isNative() ? source.nativePath() : std::nullopt;
      if (!native || (expectedParent && std::filesystem::path(*native).parent_path().native() != *expectedParent)) {
        throwFileError(FileErrorKind::InvalidArgument, i18n::tr("trash.move.non-native"));
      }
      const auto name = std::filesystem::path(*native).filename().native();
      if (native->size() >= PATH_MAX || name.empty() || name == "." || name == ".." || !paths.insert(*native).second) {
        throwFileError(FileErrorKind::InvalidArgument, i18n::tr("trash.move.invalid-selection"));
      }
    }
    for (const auto& path : paths) {
      for (auto separator = path.find('/', 1); separator != std::string::npos;
           separator = path.find('/', separator + 1)) {
        if (paths.contains(std::string_view(path).substr(0, separator))) {
          throwFileError(FileErrorKind::InvalidArgument, i18n::tr("trash.move.overlapping-items"));
        }
      }
    }
    for (const auto& source : sources) {
      if (token.cancelled()) {
        return Reply{};
      }
      const std::filesystem::path path(*source.nativePath());
      const auto folder = path.parent_path().native();
      auto& directory = prepared->parents[folder];
      if (!directory) {
        directory = std::make_shared<Parent>(folder);
      }
      prepared->targets.push_back(std::make_unique<Target>(source, path.filename().native(), directory));
    }
    return Reply{.prepared = std::move(prepared), .results = {}, .finished = false};
  });
  return true;
}
bool luciole::TrashService::trash() {
  if (!canTrash()) {
    return false;
  }
  m_state->snapshot.status = TrashStatus::Trashing;
  State::launch(m_state, [owner = m_state, prepared = m_state->prepared](const CancelToken& token) {
    return State::trashTargets(owner, *prepared, token);
  });
  return true;
}
std::shared_ptr<const luciole::TrashReceipt> luciole::TrashService::takeReceipt() {
  return std::exchange(m_state->receipt, {});
}
bool luciole::TrashService::replay(std::shared_ptr<const TrashReceipt> receipt) {
  if (busy() || !receipt || receipt->records().empty()) {
    return false;
  }
  return receipt->undoable() ? restore(std::move(receipt)) : trashAgain(std::move(receipt));
}
bool luciole::TrashService::restore(std::shared_ptr<const TrashReceipt> receipt) {
  m_state->begin(TrashStatus::Restoring, receipt->records());
  State::launch(m_state, [owner = m_state, receipt = std::move(receipt)](const CancelToken& token) {
    auto records = receipt->records();
    const auto mounts = State::openMounts(records, token);
    Reply reply{.prepared = {}, .results = {}, .finished = false};
    for (const auto& record : records) {
      if (token.cancelled()) {
        return reply;
      }
      if (record.trashed()) {
        TrashReceipt::checkRestorable(record);
        reply.results.push_back({record.original, TrashOutcome::Cancelled, {}});
      }
    }
    reply.finished = true;
    std::size_t index = 0;
    for (auto& record : records) {
      if (!record.trashed()) {
        continue;
      }
      if (token.cancelled()) {
        break;
      }
      auto& result = reply.results[index++];
      try {
        bool cleanupFailed = false;
        record = TrashReceipt::restore(record, cleanupFailed);
        result.outcome = TrashOutcome::Restored;
        if (cleanupFailed) {
          result.error = FileError{.kind = FileErrorKind::Other, .message = i18n::tr("trash.move.record-remains")};
        }
      } catch (const std::exception&) {
        result.outcome = TrashOutcome::Failed;
        result.error = currentFileError();
      }
      owner->completed.fetch_add(1);
    }
    reply.receipt = std::make_shared<const TrashReceipt>(std::move(records));
    return reply;
  });
  return true;
}
bool luciole::TrashService::trashAgain(std::shared_ptr<const TrashReceipt> receipt) {
  m_state->begin(TrashStatus::Trashing, receipt->records());
  State::launch(m_state, [owner = m_state, receipt = std::move(receipt)](const CancelToken& token) {
    const auto mounts = State::openMounts(receipt->records(), token);
    Prepared prepared;
    for (const auto& record : receipt->records()) {
      if (token.cancelled()) {
        return Reply{};
      }
      const std::filesystem::path path(*record.original.nativePath());
      auto& directory = prepared.parents[path.parent_path().native()];
      if (!directory) {
        directory = std::make_shared<Parent>(path.parent_path().native());
      }
      const auto& target =
          prepared.targets.emplace_back(std::make_unique<Target>(record.original, path.filename().native(), directory));
      TrashReceipt::checkRestored(record, directory->directory.get(), target->item.get());
    }
    auto reply = State::trashTargets(owner, prepared, token);
    if (std::ranges::none_of(reply.results, [](const auto& result) {
          return result.outcome == TrashOutcome::Trashed;
        })) {
      // Nothing moved, so Redo stays available.
      reply.receipt = receipt;
    }
    return reply;
  });
  return true;
}
