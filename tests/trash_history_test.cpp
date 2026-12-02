#include "app/job_activity.h"
#include "app/operation_hub.h"
#include "event_loop/glib_poll_source.h"
#include "test_check.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  // Sets the private Trash before GLib first reads, and then caches, the data folder.
  struct Fixture {
    fs::path root;
    Fixture() {
      std::string path = "/tmp/luciole-trash-history-XXXXXX";
      TEST_CHECK(::mkdtemp(path.data()) != nullptr);
      root = path;
      TEST_CHECK(::setenv("HOME", root.c_str(), 1) == 0);
      TEST_CHECK(::setenv("XDG_DATA_HOME", (root / "data").c_str(), 1) == 0);
      fs::create_directories(root / "data");
      fs::create_directory(root / "elsewhere");
    }
    ~Fixture() {
      std::error_code error;
      fs::remove_all(root, error);
    }
    luciole::Location at(const std::string& name) const { return luciole::Location::fromPath((root / name).native()); }
    void write(const std::string& name) const { std::ofstream(root / name) << name; }
    bool exists(const std::string& name) const { return fs::exists(root / name); }
  };
  struct Owner final : OperationHub::Owner {
    void jobChanged(OperationJob&) override {}
    void transfersFinished(const std::vector<luciole::TransferResult>&) override {}
  };
  struct Workspace {
    luciole::TabWorkspace model;
    luciole::WindowId window = model.addWindow();
    luciole::TabId page = model.addTab(window);
    luciole::TabId other = model.addTab(window);
    OperationHub hub{model};
    Owner owner;
    GlibPollSource source;
    Workspace() {
      hub.attach(page, owner);
      hub.attach(other, owner);
    }
    ~Workspace() {
      hub.detach(page);
      hub.detach(other);
    }
    void until(const std::function<bool()>& done) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::vector<pollfd> fds;
        const auto first = source.addPollFds(fds);
        TEST_CHECK(::poll(fds.data(), fds.size(), 1) >= 0);
        source.dispatch(fds, first);
      }
    }
    void idle() {
      until([&] { return !hub.busy(); });
      // Starts a prepared move to Trash.
      hub.update(window);
      until([&] { return !hub.busy(); });
    }
    void trash(std::vector<luciole::Location> sources) {
      const auto job = hub.create<luciole::TrashService>(page);
      TEST_CHECK(job->service<luciole::TrashService>().prepare(std::move(sources)));
      idle();
    }
    void replay(bool redo) {
      TEST_CHECK(hub.replayHistory(other, redo));
      idle();
    }
  };

  void undoAndRedo(const Fixture& fixture, Workspace& workspace) {
    auto& hub = workspace.hub;
    fixture.write("a");
    fixture.write("b");
    workspace.trash({fixture.at("a"), fixture.at("b")});
    TEST_CHECK(!fixture.exists("a") && hub.canUndo() && !hub.canRedo());
    TEST_CHECK(hub.historyLabel(false) == "Undo Move to Trash");

    // A taken name keeps Undo; a second request while one runs is refused.
    fixture.write("b");
    TEST_CHECK(hub.replayHistory(workspace.other, false) && !hub.replayHistory(workspace.other, false));
    TEST_CHECK(hub.historyReplayBusy() && hub.activities().front().title == "Undo: Move to Trash");
    workspace.idle();
    TEST_CHECK(hub.canUndo() && !fixture.exists("a"));

    fs::remove(fixture.root / "b");
    workspace.replay(false);
    TEST_CHECK(fixture.exists("a") && fixture.exists("b") && hub.canRedo() && !hub.canUndo());
    TEST_CHECK(hub.historyLabel(true) == "Redo Move to Trash");
    workspace.replay(true);
    TEST_CHECK(!fixture.exists("a") && !fixture.exists("b") && hub.canUndo());
  }
  void retiresWhenTrashIsEmptied(const Fixture& fixture, Workspace& workspace) {
    fixture.write("emptied");
    workspace.trash({fixture.at("emptied")});
    fs::remove_all(fixture.root / "data/Trash");
    workspace.replay(false);
    TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
  }
  void retiresWithItsDrive(const Fixture& fixture, Workspace& workspace) {
    fixture.write("drive");
    workspace.trash({fixture.at("drive")});
    const auto remove = [&](const fs::path& root) {
      bool done = false;
      workspace.hub.prepareDriveRemoval(luciole::Location::fromPath(root.native()), [&](const auto& error) {
        TEST_CHECK(!error);
        done = true;
      });
      workspace.until([&] { return done && !workspace.hub.busy(); });
    };
    remove(fixture.root / "elsewhere");
    TEST_CHECK(workspace.hub.canUndo());
    remove(fixture.root);
    TEST_CHECK(!workspace.hub.canUndo());
  }
  void anotherJobReplacesIt(const Fixture& fixture, Workspace& workspace) {
    fixture.write("c");
    fixture.write("d");
    workspace.trash({fixture.at("c")});
    TEST_CHECK(workspace.hub.canUndo());
    const auto job = workspace.hub.create<luciole::RenameService>(workspace.page);
    auto& rename = job->service<luciole::RenameService>();
    TEST_CHECK(rename.prepare(fixture.at("d")));
    workspace.until([&] { return !job->running(); });
    TEST_CHECK(rename.rename("e"));
    workspace.until([&] { return !job->running(); });
    TEST_CHECK(workspace.hub.historyLabel(false) == "Undo Rename");
  }
} // namespace

int main() {
  try {
    const Fixture fixture;
    Workspace workspace;
    undoAndRedo(fixture, workspace);
    retiresWhenTrashIsEmptied(fixture, workspace);
    retiresWithItsDrive(fixture, workspace);
    anotherJobReplacesIt(fixture, workspace);
    std::println("trash-history checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "trash-history: {}", error.what());
    return 1;
  }
}
