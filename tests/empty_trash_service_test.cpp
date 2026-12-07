#include "event_loop/glib_poll_source.h"
#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "fs/trash_availability.h"
#include "operations/empty_trash_service.h"
#include "test_check.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <stdexcept>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  using Outcome = luciole::EmptyTrashOutcome;
  using Status = luciole::EmptyTrashStatus;
  void write(const fs::path& path, const std::string& value) { std::ofstream(path) << value; }
  std::string read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), {}};
  }
  struct Fixture {
    fs::path root;
    Fixture() {
      const luciole::GString path(g_dir_make_tmp("luciole-empty-trash-XXXXXX", nullptr));
      TEST_CHECK(path != nullptr);
      root = path.get();
    }
    ~Fixture() {
      std::error_code error;
      fs::remove_all(root, error);
    }
  };
  class Pump {
  public:
    void until(const std::function<bool()>& done) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::vector<pollfd> fds;
        const auto start = m_source.addPollFds(fds);
        TEST_CHECK(::poll(fds.data(), fds.size(), 1) >= 0);
        m_source.dispatch(fds, start);
      }
    }
    void prepare(luciole::EmptyTrashService& service) {
      TEST_CHECK(service.prepare());
      until([&] { return !service.busy(); });
      TEST_CHECK(service.snapshot().status == Status::Ready);
    }
    void empty(luciole::EmptyTrashService& service) {
      TEST_CHECK(service.empty());
      until([&] { return !service.busy(); });
      TEST_CHECK(service.snapshot().status == Status::Finished);
    }

  private:
    GlibPollSource m_source;
  };
  void trash(const fs::path& path) {
    GError* error = nullptr;
    const bool ok = g_file_trash(luciole::gioFile(luciole::Location::fromPath(path.native())).get(), nullptr, &error);
    g_clear_error(&error);
    TEST_CHECK(ok);
  }
  fs::path trashFiles() { return fs::path(g_get_user_data_dir()) / "Trash/files"; }
  fs::path trashInfo() { return fs::path(g_get_user_data_dir()) / "Trash/info"; }
  void unavailableAndLifetime(Pump& pump) {
    Fixture fixture;
    write(fixture.root / "keep", "native content");
    luciole::EmptyTrashService service;
    TEST_CHECK(!service.empty());
    TEST_CHECK(service.prepare());
    TEST_CHECK(!service.prepare() && !service.empty());
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(
        service.snapshot().status == Status::Error
        && !service.canEmpty()
        && read(fixture.root / "keep") == "native content"
    );
    TEST_CHECK(service.prepare());
    service.cancel();
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Cancelled && !service.empty());
    auto destroyed = std::make_unique<luciole::EmptyTrashService>();
    bool notified = false;
    destroyed->setChangedCallback([&] { notified = true; });
    TEST_CHECK(destroyed->prepare());
    notified = false;
    destroyed.reset();
    TEST_CHECK(service.prepare());
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(!notified);
  }
  void nativeDeletion(Pump& pump) {
    Fixture fixture;
    const auto folder = fixture.root / "selected";
    fs::create_directories(folder / "nested");
    write(folder / "nested/file", "delete");
    write(fixture.root / "keep", "preserve");
    fs::create_symlink(fixture.root / "keep", folder / "link");
    fs::create_symlink("missing", folder / "broken");
    luciole::DirectorySession session;
    session.open(luciole::Location::fromPath(fixture.root.native()));
    pump.until([&] { return session.snapshot().status != luciole::DirectoryStatus::Loading; });
    TEST_CHECK(session.snapshot().status == luciole::DirectoryStatus::Ready);
    const auto found =
        std::ranges::find(session.snapshot().entries, std::string("selected"), &luciole::DirectoryEntry::name);
    TEST_CHECK(found != session.snapshot().entries.end());
    // Freeze the entry: asynchronous session updates can replace its storage.
    auto selected = *found;
    luciole::EmptyTrashService service;
    TEST_CHECK(service.prepareDeletion({selected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.canEmpty() && read(folder / "nested/file") == "delete");
    service.cancel();
    // Exercise explicit deletion without confirmation independently of the scratch filesystem's Trash support.
    selected.access.trash = true;
    TEST_CHECK(service.deleteSelection({selected}));
    service.cancel();
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(!service.empty() && read(folder / "nested/file") == "delete");
    TEST_CHECK(service.deleteSelection({selected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Finished && service.snapshot().outsideTrash);
    TEST_CHECK(!fs::exists(folder) && read(fixture.root / "keep") == "preserve");
    TEST_CHECK(service.snapshot().results.size() == 1 && service.snapshot().results[0].outcome == Outcome::Deleted);
  }
  void unavailableTrashRequiresConfirmation(Pump& pump) {
    Fixture fixture;
    const auto file = fixture.root / "no-trash.txt";
    write(file, "preserved until confirmation");
    luciole::DirectorySession session;
    session.open(luciole::Location::fromPath(fixture.root.native()));
    pump.until([&] { return session.snapshot().status != luciole::DirectoryStatus::Loading; });
    const auto found =
        std::ranges::find(session.snapshot().entries, std::string("no-trash.txt"), &luciole::DirectoryEntry::name);
    TEST_CHECK(found != session.snapshot().entries.end());
    auto selected = *found;
    selected.access.trash = false;
    luciole::EmptyTrashService service;
    TEST_CHECK(!service.deleteSelection({selected}));
    TEST_CHECK(service.prepareDeletion({selected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.canEmpty() && fs::exists(file));
    service.cancel();
    TEST_CHECK(!service.canEmpty() && fs::exists(file));
    TEST_CHECK(service.prepareDeletion({selected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.empty());
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted && !fs::exists(file));
  }
  void unreadableNativeDeletion(Pump& pump) {
    const auto selected = [](const fs::path& path) {
      const auto location = luciole::Location::fromPath(path.native());
      const auto details = luciole::readFileDetails(location, {});
      luciole::DirectoryEntry entry{
          .place = location,
          .name = path.filename().native(),
          .type = details.type,
          .size = details.size,
          .modifiedSeconds = details.modifiedSeconds,
      };
      entry.setIdentity(details.identity);
      entry.setEtag(details.etag);
      return entry;
    };
    struct RestoreMode {
      fs::path path;
      ~RestoreMode() { ::chmod(path.c_str(), 0700); }
    };
    for (const bool confirmed : {false, true}) {
      for (const bool nested : {false, true}) {
        Fixture fixture;
        const auto folder = fixture.root / "selected";
        const auto unreadable = nested ? folder / "empty" : folder;
        fs::create_directories(unreadable);
        write(fixture.root / "keep", "untouched");
        const RestoreMode restore{unreadable};
        TEST_CHECK(::chmod(unreadable.c_str(), 0) == 0);
        const auto pinned =
            luciole::checkedFd(::open(unreadable.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        const auto entry = selected(folder);
        luciole::EmptyTrashService service;
        if (confirmed) {
          TEST_CHECK(service.prepareDeletion({entry}));
          pump.until([&] { return !service.busy(); });
          TEST_CHECK(service.canEmpty() && fs::exists(unreadable));
          TEST_CHECK(service.empty());
        } else {
          TEST_CHECK(service.deleteSelection({entry}));
        }
        pump.until([&] { return !service.busy(); });
        TEST_CHECK(service.snapshot().status == Status::Finished);
        TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted);
        TEST_CHECK(!fs::exists(folder) && read(fixture.root / "keep") == "untouched");
        TEST_CHECK((luciole::statFd(pinned.get()).st_mode & 07777) == 0);
      }
    }
    {
      Fixture fixture;
      const auto file = fixture.root / "file";
      write(file, "unreadable file");
      TEST_CHECK(::chmod(file.c_str(), 0) == 0);
      luciole::EmptyTrashService service;
      TEST_CHECK(service.deleteSelection({selected(file)}));
      pump.until([&] { return !service.busy(); });
      TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted && !fs::exists(file));
    }
    {
      Fixture fixture;
      const auto folder = fixture.root / "nonempty";
      fs::create_directory(folder);
      write(folder / "keep", "protected content");
      const RestoreMode restore{folder};
      TEST_CHECK(::chmod(folder.c_str(), 0) == 0);
      const int descriptor = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (descriptor >= 0) {
        ::close(descriptor);
        std::println("Unreadable nonempty deletion check skipped: directory read access is permitted");
      } else {
        TEST_CHECK(errno == EACCES);
        luciole::EmptyTrashService service;
        TEST_CHECK(service.deleteSelection({selected(folder)}));
        pump.until([&] { return !service.busy(); });
        TEST_CHECK(service.snapshot().results.front().outcome != Outcome::Deleted);
        struct stat mode{};
        TEST_CHECK(::stat(folder.c_str(), &mode) == 0 && (mode.st_mode & 07777) == 0);
        TEST_CHECK(::chmod(folder.c_str(), 0700) == 0);
        TEST_CHECK(read(folder / "keep") == "protected content");
      }
    }
    {
      Fixture fixture;
      const auto folder = fixture.root / "selected";
      const auto moved = fixture.root / "moved";
      fs::create_directory(folder);
      const RestoreMode restoreFolder{folder};
      const RestoreMode restoreMoved{moved};
      TEST_CHECK(::chmod(folder.c_str(), 0) == 0);
      luciole::EmptyTrashService service;
      TEST_CHECK(service.prepareDeletion({selected(folder)}));
      pump.until([&] { return !service.busy(); });
      TEST_CHECK(service.canEmpty());
      fs::rename(folder, moved);
      fs::create_directory(folder);
      TEST_CHECK(::chmod(folder.c_str(), 0) == 0);
      TEST_CHECK(service.empty());
      pump.until([&] { return !service.busy(); });
      TEST_CHECK(service.snapshot().results.front().outcome != Outcome::Deleted);
      TEST_CHECK(fs::exists(folder) && fs::exists(moved));
    }
  }
  // Disk Usage deletes items it only knows by location: an entry built from a fresh query must pass the identity
  // check, and one without identity must be refused.
  void queriedNativeDeletion(Pump& pump) {
    Fixture fixture;
    const auto path = fixture.root / "du-delete";
    write(path, "x");
    const auto location = luciole::Location::fromPath(path.native());
    const auto entryFor = [&](bool identified) {
      const auto details = luciole::readFileDetails(location, {});
      luciole::DirectoryEntry entry{
          .place = location,
          .name = "du-delete",
          .type = details.type,
          .size = details.size,
          .modifiedSeconds = details.modifiedSeconds,
      };
      entry.symlink = details.linkTarget.has_value();
      if (identified) {
        entry.setIdentity(details.identity);
        entry.setEtag(details.etag);
      }
      return entry;
    };
    luciole::EmptyTrashService service;
    TEST_CHECK(service.deleteSelection({entryFor(false)}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Error && fs::exists(path));
    TEST_CHECK(service.deleteSelection({entryFor(true)}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Finished);
    TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted && !fs::exists(path));
  }
  // A mount inside the deleted folder must survive: deletion refuses it instead of emptying it.
  void mountInsideDeletion(Pump& pump) {
    Fixture fixture;
    const auto folder = fixture.root / "selected";
    fs::create_directories(folder / "mounted");
    write(folder / "own", "delete");
    TEST_CHECK(::mount("tmpfs", (folder / "mounted").c_str(), "tmpfs", 0, "size=1M") == 0);
    write(folder / "mounted/data", "on another filesystem");
    const auto emptyMount = fixture.root / "empty-mounted";
    fs::create_directory(emptyMount);
    TEST_CHECK(::chmod(emptyMount.c_str(), 0) == 0);
    TEST_CHECK(::mount(emptyMount.c_str(), emptyMount.c_str(), nullptr, MS_BIND, nullptr) == 0);
    luciole::DirectorySession session;
    session.open(luciole::Location::fromPath(fixture.root.native()));
    pump.until([&] { return session.snapshot().status != luciole::DirectoryStatus::Loading; });
    const auto found =
        std::ranges::find(session.snapshot().entries, std::string("selected"), &luciole::DirectoryEntry::name);
    TEST_CHECK(found != session.snapshot().entries.end());
    auto selected = *found;
    // Exercise the immediate worker path even when the isolated mount namespace has no Trash.
    selected.access.trash = true;
    luciole::EmptyTrashService service;
    TEST_CHECK(service.deleteSelection({selected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Finished);
    TEST_CHECK(service.snapshot().results.size() == 1 && service.snapshot().results[0].outcome != Outcome::Deleted);
    TEST_CHECK(read(folder / "mounted/data") == "on another filesystem");
    TEST_CHECK(::umount((folder / "mounted").c_str()) == 0);
    const auto emptyFound =
        std::ranges::find(session.snapshot().entries, std::string("empty-mounted"), &luciole::DirectoryEntry::name);
    TEST_CHECK(emptyFound != session.snapshot().entries.end());
    auto emptySelected = *emptyFound;
    emptySelected.access.trash = true;
    TEST_CHECK(service.deleteSelection({emptySelected}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().results.front().outcome != Outcome::Deleted && fs::exists(emptyMount));
    TEST_CHECK(::umount(emptyMount.c_str()) == 0);
    TEST_CHECK(::chmod(emptyMount.c_str(), 0700) == 0);
  }
  // Runs the mount check in a forked child with its own user and mount namespaces; skipped when they are unavailable.
  void mountedChecks() {
    const pid_t pid = ::fork();
    TEST_CHECK(pid >= 0);
    if (pid == 0) {
      const auto uid = ::getuid();
      const auto gid = ::getgid();
      if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
        _exit(77);
      }
      std::ofstream("/proc/self/setgroups") << "deny";
      std::ofstream("/proc/self/uid_map") << std::format("{} {} 1", uid, uid);
      std::ofstream("/proc/self/gid_map") << std::format("{} {} 1", gid, gid);
      if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
        _exit(77);
      }
      Pump pump;
      mountInsideDeletion(pump);
      _exit(0);
    }
    int status = 0;
    TEST_CHECK(::waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    if (WEXITSTATUS(status) == 77) {
      std::println("Mount deletion check skipped: user and mount namespaces unavailable");
      return;
    }
    TEST_CHECK(WEXITSTATUS(status) == 0);
  }
  void successfulEmptyAndNewArrivals(Pump& pump) {
    Fixture fixture;
    luciole::EmptyTrashService service;
    pump.prepare(service);
    TEST_CHECK(service.snapshot().results.empty() && !service.canEmpty() && !service.empty());
    fs::create_directories(fixture.root / "first/Folder 文");
    fs::create_directories(fixture.root / "second");
    write(fixture.root / "first/same #%.txt", "one");
    write(fixture.root / "second/same #%.txt", "two");
    write(fixture.root / "first/Folder 文/child", "nested");
    write(fixture.root / "outside", "untouched");
    fs::create_symlink(fixture.root / "outside", fixture.root / "link");
    fs::create_symlink("missing", fixture.root / "broken");
    fs::create_directory_symlink(fixture.root / "second", fixture.root / "first/Folder 文/external");
    const auto raw = std::string("raw-") + static_cast<char>(0xff);
    write(fixture.root / raw, "raw");
    write(fixture.root / ".hidden", "hidden");
    for (const auto& path :
         {fixture.root / "first/same #%.txt", fixture.root / "second/same #%.txt", fixture.root / "first/Folder 文",
          fixture.root / "link", fixture.root / "broken", fixture.root / raw, fixture.root / ".hidden"}) {
      trash(path);
    }
    pump.prepare(service);
    TEST_CHECK(service.snapshot().results.size() == 7 && service.canEmpty());
    const auto expectedSize =
        28U + (fixture.root / "outside").native().size() + (fixture.root / "second").native().size();
    TEST_CHECK(service.snapshot().size == expectedSize && !service.snapshot().sizeIncomplete);
    TEST_CHECK(std::distance(fs::directory_iterator(trashInfo()), fs::directory_iterator{}) == 7);
    service.cancel();
    TEST_CHECK(!service.canEmpty() && fs::exists(trashFiles() / "same #%.txt"));
    pump.prepare(service);
    write(fixture.root / "arrived-later", "retain");
    trash(fixture.root / "arrived-later");
    pump.empty(service);
    TEST_CHECK(
        service.snapshot().results.size() == 7
        && service.completed() == 7
        && std::ranges::all_of(service.snapshot().results, [](const auto& item) {
             return item.outcome == Outcome::Deleted;
           })
    );
    TEST_CHECK(read(fixture.root / "outside") == "untouched" && fs::is_directory(fixture.root / "second"));
    TEST_CHECK(
        fs::exists(trashFiles() / "arrived-later")
        && fs::exists(trashInfo() / "arrived-later.trashinfo")
        && std::distance(fs::directory_iterator(trashInfo()), fs::directory_iterator{}) == 1
    );
    pump.prepare(service);
    pump.empty(service);
    pump.prepare(service);
    TEST_CHECK(service.snapshot().results.empty() && fs::is_empty(trashInfo()) && fs::is_empty(trashFiles()));
    service.cancel();
  }
  void selectedDeletion(Pump& pump) {
    Fixture fixture;
    write(fixture.root / "keep-selected-test", "keep unrelated");
    write(fixture.root / "delete-selected-test", "delete selected");
    for (const auto* name : {"keep-selected-test", "delete-selected-test"}) {
      trash(fixture.root / name);
    }
    const auto selected = [&](const char* name = "delete-selected-test") {
      luciole::DirectorySession session;
      session.open(luciole::Location::trash());
      pump.until([&] { return session.snapshot().status != luciole::DirectoryStatus::Loading; });
      TEST_CHECK(session.snapshot().status == luciole::DirectoryStatus::Ready);
      const auto found = std::ranges::find_if(session.snapshot().entries, [&](const auto& entry) {
        return entry.trashInfo().original == luciole::Location::fromPath((fixture.root / name).native());
      });
      TEST_CHECK(found != session.snapshot().entries.end());
      return *found;
    };
    luciole::EmptyTrashService service;
    TEST_CHECK(!service.prepareSelection({}));
    auto entry = selected();
    TEST_CHECK(service.prepareSelection({entry}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.canEmpty() && service.snapshot().results.size() == 1 && service.snapshot().size == 15);
    service.cancel();
    TEST_CHECK(!service.empty() && read(trashFiles() / "delete-selected-test") == "delete selected");
    TEST_CHECK(service.prepareSelection({entry}));
    pump.until([&] { return !service.busy(); });
    write(trashFiles() / "delete-selected-test", "changed after confirmation");
    pump.empty(service);
    TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Failed);
    TEST_CHECK(read(trashFiles() / "keep-selected-test") == "keep unrelated");
    TEST_CHECK(service.prepareSelection({entry}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Error && !service.empty());
    entry = selected();
    TEST_CHECK(service.deleteSelection({entry}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Finished && !service.canEmpty());
    TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted);
    TEST_CHECK(
        !fs::exists(trashFiles() / "delete-selected-test")
        && read(trashFiles() / "keep-selected-test") == "keep unrelated"
    );
    entry.place = luciole::Location::trash();
    TEST_CHECK(service.prepareSelection({entry}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Error && !service.empty());
    TEST_CHECK(service.deleteSelection({selected("keep-selected-test")}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().results.front().outcome == Outcome::Deleted);
  }
  void staleItemsAndPartialOutcomes(Pump& pump) {
    Fixture fixture;
    write(fixture.root / "replaced", "original");
    write(fixture.root / "good", "remove");
    write(fixture.root / "restored", "restore");
    for (const auto* name : {"replaced", "good", "restored"}) {
      trash(fixture.root / name);
    }
    luciole::EmptyTrashService service;
    pump.prepare(service);
    fs::rename(trashFiles() / "replaced", fixture.root / "held-original");
    write(trashFiles() / "replaced", "replacement");
    fs::rename(trashFiles() / "restored", fixture.root / "restored");
    fs::remove(trashInfo() / "restored.trashinfo");
    pump.empty(service);
    TEST_CHECK(
        std::ranges::count(service.snapshot().results, Outcome::Deleted, &luciole::EmptyTrashResult::outcome) == 1
        && std::ranges::count(service.snapshot().results, Outcome::Failed, &luciole::EmptyTrashResult::outcome) == 1
        && std::ranges::count(service.snapshot().results, Outcome::Skipped, &luciole::EmptyTrashResult::outcome) == 1
    );
    TEST_CHECK(
        read(trashFiles() / "replaced") == "replacement"
        && read(fixture.root / "held-original") == "original"
        && read(fixture.root / "restored") == "restore"
    );
    pump.prepare(service);
    pump.empty(service);
  }
  void cancellationBetweenItems(Pump& pump) {
    Fixture fixture;
    for (int index = 0; index < 128; ++index) {
      const auto path = fixture.root / ("cancel-" + std::to_string(index));
      write(path, "content");
      trash(path);
    }
    luciole::EmptyTrashService service;
    pump.prepare(service);
    TEST_CHECK(service.empty());
    pump.until([&] { return service.completed() != 0 || !service.busy(); });
    service.cancel();
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().status == Status::Finished);
    for (const auto& result : service.snapshot().results) {
      const auto name = result.location.basename();
      TEST_CHECK(name);
      const bool exists = fs::exists(trashFiles() / *name);
      TEST_CHECK((result.outcome == Outcome::Deleted) == !exists);
    }
    service.cancel();
    TEST_CHECK(service.snapshot().status == Status::Finished);
    pump.prepare(service);
    if (service.canEmpty()) {
      pump.empty(service);
    } else {
      service.cancel();
    }
  }
  void confirmationDoesNotWaitForSize(Pump& pump) {
    Fixture fixture;
    fs::create_directory(fixture.root / "large-folder");
    for (int index = 0; index < 256; ++index) {
      write(fixture.root / "large-folder" / std::to_string(index), "data");
    }
    trash(fixture.root / "large-folder");
    luciole::EmptyTrashService service;
    bool requested = false, accepted = false, measuring = false;
    service.setChangedCallback([&] {
      if (!requested && service.snapshot().status == Status::Ready) {
        requested = true;
        measuring = service.busy() && !service.snapshot().size;
        accepted = service.empty();
      }
    });
    TEST_CHECK(service.prepare());
    pump.until([&] {
      return service.snapshot().status == Status::Finished || service.snapshot().status == Status::Error;
    });
    TEST_CHECK(
        requested
        && measuring
        && accepted
        && service.snapshot().results.front().outcome == Outcome::Deleted
        && !fs::exists(trashFiles() / "large-folder")
    );
    service.setChangedCallback({});
  }
  void trashAvailability(Pump& pump) {
    luciole::TrashAvailability status;
    const auto count = [&] {
      bool done = false;
      std::optional<std::uint32_t> result;
      status.query([&](auto value) {
        result = value;
        done = true;
      });
      TEST_CHECK(!done);
      pump.until([&] { return done; });
      return result;
    };
    TEST_CHECK(count() == 0);
    bool obsolete = false;
    status.query([&](auto) { obsolete = true; });
    TEST_CHECK(count() == 0 && !obsolete);
    status.query([&](auto) { obsolete = true; });
    status.cancel();
    TEST_CHECK(count() == 0 && !obsolete);
    {
      luciole::TrashAvailability retired;
      retired.query([&](auto) { obsolete = true; });
    }
    TEST_CHECK(count() == 0 && !obsolete);
    Fixture fixture;
    write(fixture.root / ".hidden-status", "disposable");
    trash(fixture.root / ".hidden-status");
    TEST_CHECK(count() == 1);
    luciole::EmptyTrashService service;
    pump.prepare(service);
    pump.empty(service);
    TEST_CHECK(count() == 0);
  }
  void unavailableTrashAvailability(Pump& pump) {
    luciole::TrashAvailability status;
    bool done = false;
    status.query([&](auto count) {
      TEST_CHECK(!count);
      done = true;
    });
    pump.until([&] { return done; });
  }
  void incompleteSize(Pump& pump) {
    if (::geteuid() == 0) {
      return;
    }
    Fixture fixture;
    fs::create_directory(fixture.root / "unreadable");
    write(fixture.root / "unreadable/content", "retain");
    trash(fixture.root / "unreadable");
    fs::permissions(trashFiles() / "unreadable", fs::perms::none);
    luciole::EmptyTrashService service;
    pump.prepare(service);
    TEST_CHECK(service.snapshot().sizeIncomplete);
    fs::permissions(trashFiles() / "unreadable", fs::perms::owner_all);
    pump.prepare(service);
    TEST_CHECK(service.snapshot().size == 6 && !service.snapshot().sizeIncomplete);
    pump.empty(service);
  }
} // namespace

int main(int argc, char** argv) {
  try {
    // Forked first, while the process may still be single-threaded, as user namespaces require.
    if (argc == 1) {
      mountedChecks();
    }
    Pump pump;
    if (argc == 2 && std::string_view(argv[1]) == "--selected-provider") {
      selectedDeletion(pump);
    } else if (argc == 2 && std::string_view(argv[1]) == "--provider") {
      successfulEmptyAndNewArrivals(pump);
      selectedDeletion(pump);
      staleItemsAndPartialOutcomes(pump);
      cancellationBetweenItems(pump);
      confirmationDoesNotWaitForSize(pump);
      incompleteSize(pump);
      trashAvailability(pump);
    } else {
      TEST_CHECK(argc == 1);
      nativeDeletion(pump);
      unavailableTrashRequiresConfirmation(pump);
      unreadableNativeDeletion(pump);
      queriedNativeDeletion(pump);
      unavailableAndLifetime(pump);
      unavailableTrashAvailability(pump);
    }
    std::println("empty-trash-service checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "empty-trash-service: {}", error.what());
    return 1;
  }
}
