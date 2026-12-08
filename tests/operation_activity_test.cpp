#include "app/job_activity.h"
#include "app/operation_hub.h"
#include "event_loop/glib_poll_source.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "operations/copy_receipt.h"
#include "operations/transfer_pacing.h"
#include "operations/transfer_writeback.h"
#include "operations/trash_item.h"
#include "test_check.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  using luciole::ActivityState;
  struct Fixture {
    fs::path root;
    explicit Fixture(const fs::path& parent = {}) {
      if (parent.empty()) {
        const luciole::GString path(g_dir_make_tmp("luciole-activity-XXXXXX", nullptr));
        TEST_CHECK(path != nullptr);
        root = path.get();
      } else {
        auto pattern = (parent / "luciole-activity-XXXXXX").native();
        TEST_CHECK(mkdtemp(pattern.data()));
        root = pattern;
      }
      fs::create_directory(root / "destination");
    }
    ~Fixture() {
      std::error_code error;
      fs::remove_all(root, error);
    }
    luciole::Location at(const std::string& name) const { return luciole::Location::fromPath((root / name).native()); }
    void write(const std::string& name) const { std::ofstream(root / name) << name; }
  };
  class Pump {
  public:
    void until(const std::function<bool()>& done) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::vector<pollfd> fds;
        const auto first = m_source.addPollFds(fds);
        TEST_CHECK(::poll(fds.data(), fds.size(), 1) >= 0);
        m_source.dispatch(fds, first);
      }
    }
    void untilTimer(const std::function<bool()>& done) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::vector<pollfd> fds;
        const auto first = m_source.addPollFds(fds);
        const int timeout = m_source.pollTimeoutMs();
        TEST_CHECK(timeout >= 0);
        TEST_CHECK(::poll(fds.data(), fds.size(), timeout) >= 0);
        m_source.dispatch(fds, first);
      }
    }

  private:
    GlibPollSource m_source;
  };
  struct Owner final : OperationHub::Owner {
    unsigned changes = 0;
    void jobChanged(OperationJob&) override {}
    void transfersFinished(const std::vector<luciole::TransferResult>&) override {}
    void activityChanged() override { ++changes; }
  };
  struct Workspace {
    luciole::TabWorkspace model;
    luciole::WindowId window = model.addWindow();
    luciole::TabId page = model.addTab(window);
    OperationHub hub{model};
    Owner owner;
    Workspace() { hub.attach(page, owner); }
    ~Workspace() { hub.detach(page); }
  };
  luciole::DirectoryEntry entry(const luciole::Location& location) {
    const luciole::GioPtr<GFileInfo> info(g_file_query_info(
        luciole::gioFile(location).get(), "id::file,id::filesystem,standard::type,standard::is-symlink",
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr
    ));
    TEST_CHECK(info);
    luciole::DirectoryEntry result{
        .place = location,
        .name = *location.basename(),
        .type = luciole::fileType(g_file_info_get_file_type(info.get())),
        .symlink = g_file_info_get_is_symlink(info.get()) != FALSE,
        .size = {},
        .modifiedSeconds = {}
    };
    result.setDisplayName(*location.basename());
    result.setIdentity(luciole::readFileIdentity(info.get()));
    return result;
  }
  void activityAttention() {
    const auto activity = [](ActivityState state, bool finished) {
      luciole::JobActivity item;
      item.state = state;
      item.finished = finished;
      return item;
    };
    TEST_CHECK(!luciole::activitiesNeedAttention({}));
    TEST_CHECK(luciole::activitiesNeedAttention(std::array{activity(ActivityState::Working, false)}));
    TEST_CHECK(!luciole::activitiesNeedAttention(
        std::array{activity(ActivityState::Succeeded, true), activity(ActivityState::Cancelled, true)}
    ));
    TEST_CHECK(
        luciole::activitiesNeedAttention(
            std::array{activity(ActivityState::Succeeded, true), activity(ActivityState::Partial, true)}
        )
    );

    // The toolbar bar averages running jobs and ignores finished ones, but only while every running job knows its
    // progress: one unknown job would make the average a guess.
    auto copying = activity(ActivityState::Working, false);
    copying.progress = 0.2F;
    auto archiving = activity(ActivityState::Working, false);
    archiving.progress = 0.6F;
    auto done = activity(ActivityState::Succeeded, true);
    done.progress = 1.0F;
    const auto average =
        luciole::runningProgress(std::array{copying, archiving, done, activity(ActivityState::Succeeded, true)});
    TEST_CHECK(average.has_value());
    TEST_NEAR(*average, 0.4F, 0.001F);
    TEST_CHECK(!luciole::runningProgress(std::array{copying, activity(ActivityState::Working, false)}));
    TEST_CHECK(!luciole::runningProgress(std::array{done}));
  }

  void removableFlushActivity(Pump& pump) {
    Fixture fixture;
    fixture.write("first");
    fixture.write("second");
    std::binary_semaphore release(0);
    unsigned calls = 0;
    Workspace workspace;
    luciole::transfer::WritebackOps ops{
        .removable = [](int, dev_t) { return true; },
        .sync =
            [&](int) {
              ++calls;
              TEST_CHECK(release.try_acquire_for(std::chrono::seconds(10)));
            }
    };
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page, JobScope::Follow, std::move(ops));
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start(
        {{fixture.at("first"), fixture.at("second")}, fixture.at("destination"), luciole::TransferAction::Copy}
    ));
    pump.until([&] { return service.flushPhase() == luciole::TransferFlush::Final; });
    TEST_CHECK(fs::exists(fixture.root / "destination/first") && fs::exists(fixture.root / "destination/second"));
    const auto activity = workspace.hub.activities().front();
    TEST_CHECK(service.busy() && activity.state == ActivityState::Working && activity.summary == "Writing to device…");
    TEST_CHECK(!activity.canCancel && !workspace.hub.cancelActivity(job->id()));
    // Direct non-shutdown cancel paths (e.g. job->cancel() on page close) must also be no-ops during Final.
    job->cancel();
    service.cancel();
    release.release();
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(calls == 1 && service.flushPhase() == luciole::TransferFlush::None);
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded && workspace.hub.canUndo());

    // Mid-job TransferFlush::Device still shows "Writing to device…" while keeping Cancel enabled.
    {
      Fixture devFixture;
      devFixture.write("incoming");
      std::ofstream(devFixture.root / "destination/incoming") << "old";
      std::binary_semaphore devRelease(0);
      Workspace devWorkspace;
      luciole::transfer::WritebackOps devOps{
          .removable = [](int, dev_t) { return true; },
          .sync = [&](int) { TEST_CHECK(devRelease.try_acquire_for(std::chrono::seconds(10))); }
      };
      auto devJob =
          devWorkspace.hub.create<luciole::TransferService>(devWorkspace.page, JobScope::Follow, std::move(devOps));
      auto& devService = devJob->service<luciole::TransferService>();
      TEST_CHECK(
          devService.start({{devFixture.at("incoming")}, devFixture.at("destination"), luciole::TransferAction::Copy})
      );
      pump.until([&] { return devService.conflict().has_value(); });
      TEST_CHECK(devService.resolve(devService.conflict()->id, luciole::TransferConflictChoice::Replace));
      pump.until([&] { return devService.flushPhase() == luciole::TransferFlush::Device; });
      const auto devActivity = devWorkspace.hub.activities().front();
      TEST_CHECK(devActivity.state == ActivityState::Working && devActivity.summary == "Writing to device…");
      TEST_CHECK(!devActivity.progress && devActivity.progressText.empty() && !devActivity.info.contains("Progress"));
      TEST_CHECK(devActivity.canCancel && devWorkspace.hub.cancelActivity(devJob->id()));
      devRelease.release();
      pump.until([&] { return !devService.busy(); });
      TEST_CHECK(devService.results().front().outcome == luciole::TransferOutcome::Cancelled);
      TEST_CHECK(devService.flushPhase() == luciole::TransferFlush::None);
    }

    // OperationHub::shutdown() cancels even during TransferFlush::Final so post-flush history capture aborts.
    {
      Fixture shutFixture;
      shutFixture.write("item");
      std::binary_semaphore shutRelease(0);
      Workspace shutWorkspace;
      luciole::transfer::WritebackOps shutOps{
          .removable = [](int, dev_t) { return true; },
          .sync = [&](int) { TEST_CHECK(shutRelease.try_acquire_for(std::chrono::seconds(10))); }
      };
      auto shutJob =
          shutWorkspace.hub.create<luciole::TransferService>(shutWorkspace.page, JobScope::Follow, std::move(shutOps));
      auto& shutService = shutJob->service<luciole::TransferService>();
      TEST_CHECK(
          shutService.start({{shutFixture.at("item")}, shutFixture.at("destination"), luciole::TransferAction::Copy})
      );
      pump.until([&] { return shutService.flushPhase() == luciole::TransferFlush::Final; });
      TEST_CHECK(!shutWorkspace.hub.cancelActivity(shutJob->id()));
      shutWorkspace.hub.shutdown();
      shutRelease.release();
      pump.until([&] { return !shutService.busy(); });
      TEST_CHECK(shutService.flushPhase() == luciole::TransferFlush::None);
      TEST_CHECK(!shutService.copyReceipt() && !shutWorkspace.hub.canUndo());
    }

    // ArchiveService publication onto removable media exposes "Writing to device…" and disables Cancel in Final.
    {
      Fixture archFixture;
      archFixture.write("input");
      std::binary_semaphore archRelease(0);
      unsigned archCalls = 0;
      Workspace archWorkspace;
      luciole::transfer::WritebackOps archOps{
          .removable = [](int, dev_t) { return true; },
          .sync =
              [&](int) {
                ++archCalls;
                TEST_CHECK(archRelease.try_acquire_for(std::chrono::seconds(10)));
              }
      };
      auto archJob =
          archWorkspace.hub.create<luciole::ArchiveService>(archWorkspace.page, JobScope::Follow, std::move(archOps));
      auto& archive = archJob->service<luciole::ArchiveService>();
      TEST_CHECK(archive.compress(
          {archFixture.at("input")}, archFixture.at("destination/out.zip"), luciole::ArchiveFormat::Zip
      ));
      pump.until([&] { return archive.flushPhase() == luciole::TransferFlush::Final; });
      const auto archActivity = archWorkspace.hub.activities().front();
      TEST_CHECK(archActivity.state == ActivityState::Working);
      TEST_CHECK(archActivity.summary.starts_with("Writing to device…"));
      TEST_CHECK(!archActivity.canCancel && !archWorkspace.hub.cancelActivity(archJob->id()));
      archJob->cancel();
      archive.cancel();
      archRelease.release();
      pump.until([&] { return !archive.busy(); });
      TEST_CHECK(archCalls == 1 && archive.flushPhase() == luciole::TransferFlush::None && !archive.error());
      TEST_CHECK(archWorkspace.hub.activities().front().state == ActivityState::Succeeded);
    }
  }
  // Inline transfer presentation for each measurement state: scanning, measured, lower bound, incomplete 99% cap,
  // long durations and unmeasured items.
  void transferMetersLine() {
    const auto render = [](const luciole::TransferProgress& progress) {
      luciole::JobActivity activity;
      applyTransferMeters(progress, activity);
      return activity;
    };
    luciole::TransferProgress scanning;
    scanning.estimating = true;
    const auto scanActivity = render(scanning);
    TEST_CHECK(
        scanActivity.statusRight == "Measuring size…"
        && scanActivity.progressPending
        && !scanActivity.progress
        && scanActivity.progressText == "…"
    );
    luciole::TransferProgress measured{
        .bytes = 1024,
        .completed = 0,
        .total = 2,
        .bytesTotal = 4096,
        .bytesPerSecond = 1024,
        .etaBytesPerSecond = {},
        .files = 1,
        .filesTotal = 3,
        .current = "a.txt"
    };
    // GLib separates a size from its unit with a no-break space.
    const auto live = render(measured);
    TEST_CHECK(
        live.statusRight == "1.0\u00a0KiB/s"
        && live.detailLeft == "1.0 / 4.0\u00a0KiB · 1/3 files"
        && live.detailRight == "3s left"
        && live.currentItem == "a.txt"
        && live.progressText == "25%"
        && live.progress.has_value()
    );
    measured.partial = true;
    const auto bounded = render(measured);
    TEST_CHECK(
        bounded.detailLeft == "1.0 / 4.0\u00a0KiB+ · 1/3+ files"
        && bounded.detailRight == "~3s left"
        && bounded.progressText == "25%"
    );
    // Incomplete work close to 100% keeps its real fraction in the model but never displays "100%".
    measured.partial = false;
    measured.bytes = 4095;
    const auto almost = render(measured);
    TEST_CHECK(almost.detailRight == "<1s left" && almost.progressText == "99%");
    // Once bytes surpass a bounded partial lower bound, the bar drops its fraction instead of claiming 100%.
    measured.partial = true;
    measured.bytes = 5000;
    const auto exceeded = render(measured);
    TEST_CHECK(!exceeded.progress && exceeded.progressText.empty());
    // Long durations roll into minutes, hours and days; smoothed etaBytesPerSecond drives remaining time.
    luciole::TransferProgress longRun{
        .bytes = 0,
        .completed = 0,
        .total = 1,
        .bytesTotal = 333 * 1024,
        .bytesPerSecond = 4096,
        .etaBytesPerSecond = 1024,
        .files = 0,
        .filesTotal = 1,
        .current = "archive.img"
    };
    const auto mins = render(longRun);
    TEST_CHECK(mins.statusRight == "4.0\u00a0KiB/s" && mins.detailRight == "5m 33s left");
    longRun.bytesTotal = (3600 + 38 * 60) * 1024ULL;
    TEST_CHECK(render(longRun).detailRight == "1h 38m left");
    longRun.bytesTotal = (24 + 16) * 3600ULL * 1024ULL;
    TEST_CHECK(render(longRun).detailRight == "1d 16h left");
    longRun.partial = true;
    TEST_CHECK(render(longRun).detailRight == "~1d 16h left");
    // A partial lower bound keeps showing the real completed file count once it passes the scan limit.
    longRun.files = 200;
    longRun.filesTotal = 20;
    TEST_CHECK(render(longRun).detailLeft.contains("200/20+ files"));
    luciole::TransferProgress unmeasured;
    unmeasured.bytes = 1024;
    unmeasured.completed = 1;
    unmeasured.total = 2;
    const auto fallback = render(unmeasured);
    TEST_CHECK(fallback.detailLeft == "1.0\u00a0KiB transferred · 1 of 2 items" && fallback.progressText == "50%");
  }
  // Measured totals, inline Option B fields and details text during copy, final device write and completion.
  void transferProgressActivity(Pump& pump) {
    // Mid-transfer snapshot: determinate bar below 100%, compact ratio and current item populated inline.
    {
      Fixture liveFixture;
      std::ofstream(liveFixture.root / "chunked.bin") << std::string(8192, 'x');
      std::binary_semaphore secondChunk(0), proceed(0);
      unsigned writes = 0;
      Workspace liveWorkspace;
      luciole::transfer::WritebackOps liveOps{
          .copyRange = [](int, int, std::size_t) -> ssize_t {
            errno = EOPNOTSUPP;
            return -1;
          },
          .writeChunk = [&](int fd, const void* data, std::size_t length) -> ssize_t {
            ++writes;
            if (writes == 2) {
              // Chunk 1 has returned and been credited to work.bytes; pause before writing chunk 2.
              secondChunk.release();
              TEST_CHECK(proceed.try_acquire_for(std::chrono::seconds(10)));
            }
            const std::size_t chunk = writes == 1 && length > 2048 ? 2048 : length;
            return ::write(fd, data, chunk);
          },
          .allowClone = false
      };
      auto liveJob =
          liveWorkspace.hub.create<luciole::TransferService>(liveWorkspace.page, JobScope::Follow, std::move(liveOps));
      auto& liveService = liveJob->service<luciole::TransferService>();
      TEST_CHECK(liveService.start(
          {{liveFixture.at("chunked.bin")}, liveFixture.at("destination"), luciole::TransferAction::Copy}
      ));
      TEST_CHECK(secondChunk.try_acquire_for(std::chrono::seconds(10)));
      const auto mid = liveWorkspace.hub.activities().front();
      TEST_CHECK(!mid.finished && mid.progress.has_value() && *mid.progress > 0.2F && *mid.progress < 0.3F);
      TEST_CHECK(mid.progressText == "25%");
      TEST_CHECK(mid.detailLeft.contains(" / ") && mid.currentItem == "chunked.bin");
      TEST_CHECK(mid.info.contains("Transferred") && !mid.info.contains("Progress"));
      proceed.release();
      pump.until([&] { return !liveService.busy(); });
    }
    // Zero-payload folder (empty files) progresses by measured files rather than staying stuck at 0%.
    {
      Fixture emptyFixture;
      fs::create_directories(emptyFixture.root / "empty_dir");
      std::ofstream(emptyFixture.root / "empty_dir/a");
      std::ofstream(emptyFixture.root / "empty_dir/b");
      Workspace emptyWorkspace;
      auto emptyJob = emptyWorkspace.hub.create<luciole::TransferService>(emptyWorkspace.page, JobScope::Follow);
      auto& emptyService = emptyJob->service<luciole::TransferService>();
      TEST_CHECK(emptyService.start(
          {{emptyFixture.at("empty_dir")}, emptyFixture.at("destination"), luciole::TransferAction::Copy}
      ));
      pump.until([&] { return !emptyService.busy(); });
      const auto measuredEmpty = emptyService.progress();
      TEST_CHECK(measuredEmpty.bytesTotal == 0 && measuredEmpty.filesTotal == 2 && measuredEmpty.files == 2);
    }
    Fixture fixture;
    fixture.write("payload");
    std::binary_semaphore release(0);
    Workspace workspace;
    luciole::transfer::WritebackOps ops{
        .removable = [](int, dev_t) { return true; },
        .sync = [&](int) { TEST_CHECK(release.try_acquire_for(std::chrono::seconds(10))); }
    };
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page, JobScope::Follow, std::move(ops));
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("payload")}, fixture.at("destination"), luciole::TransferAction::Copy}));
    pump.until([&] { return service.flushPhase() == luciole::TransferFlush::Final; });
    const auto activity = workspace.hub.activities().front();
    const auto measured = service.progress();
    TEST_CHECK(measured.total == 1 && measured.completed == 1);
    TEST_CHECK(measured.filesTotal == 1 && measured.files == 1);
    TEST_CHECK(measured.bytesTotal == measured.bytes && measured.bytes > 0 && !measured.estimating);
    // The writeback phase has no measurable denominator: the row shows its flush summary and both the
    // row and Details omit progress/percentage, because a full bar would claim a write that has not landed yet.
    TEST_CHECK(activity.writingToDevice && activity.statusRight == "Writing to device…");
    TEST_CHECK(activity.info.contains("Transferred") && !activity.info.contains("Progress"));
    TEST_CHECK(!activity.progress && activity.progressText.empty());
    release.release();
    pump.until([&] { return !service.busy(); });
    // A finished job keeps its measured fields and gains the elapsed time; live meters belong to
    // a running job, so its row still shows the summary.
    const auto done = workspace.hub.activities().front();
    TEST_CHECK(done.state == ActivityState::Succeeded && done.statusRight.empty() && done.progressText.empty());
    TEST_CHECK(done.info.contains("Elapsed") && done.info.contains("Transferred"));
  }

  // A paused row must say so where it renders the speed, and drop the time left it no longer has.
  void pausedActivity(Pump& pump) {
    Fixture fixture;
    fs::create_directory(fixture.root / "tree");
    for (int i = 0; i < 400; ++i) {
      std::ofstream(fixture.root / (std::string("tree/leaf") + std::to_string(i))) << "x";
    }
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("tree")}, fixture.at("destination"), luciole::TransferAction::Copy}));
    service.pause();
    const auto paused = workspace.hub.activities().front();
    TEST_CHECK(paused.paused && paused.canPause && paused.state == ActivityState::Paused);
    TEST_CHECK(paused.statusRight == "Paused" && paused.detailRight.empty() && paused.summary.starts_with("Paused · "));
    TEST_CHECK(workspace.hub.resumeActivity(job->id()) && !service.paused());
    service.cancel();
    pump.until([&] { return !service.busy(); });
  }

  void archiveDragRetention(Pump& pump) {
    Fixture fixture;
    fixture.write("payload");
    luciole::ArchiveService browser;
    TEST_CHECK(browser.compress({fixture.at("payload")}, fixture.at("payload.zip"), luciole::ArchiveFormat::Zip));
    pump.until([&] { return !browser.busy(); });
    TEST_CHECK(!browser.error() && browser.inspect(fixture.at("payload.zip")));
    pump.until([&] { return !browser.busy(); });
    TEST_CHECK(browser.catalog() && !browser.error());
    Workspace workspace;
    const auto destinationWindow = workspace.model.addWindow();
    const auto destinationPage = workspace.model.addTab(destinationWindow);
    auto copy = workspace.hub.create<luciole::TransferService>(destinationPage);
    TEST_CHECK(copy->service<luciole::TransferService>().start(
        {{fixture.at("payload")}, fixture.at("destination"), luciole::TransferAction::Copy}
    ));
    pump.until([&] { return !copy->running(); });
    TEST_CHECK(workspace.hub.canUndo());
    auto job = workspace.hub.create<luciole::ArchiveService>(workspace.page);
    const auto id = job->id();
    auto& service = job->service<luciole::ArchiveService>();
    TEST_CHECK(service.exportMembers(browser.catalog(), {"payload"}));
    pump.until([&] { return !job->running(); });
    TEST_CHECK(!service.error() && service.exportedMembers().size() == 1 && workspace.hub.canUndo());
    const auto path = *service.exportedMembers().front().nativePath();
    TEST_CHECK(fs::exists(path));
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(destinationWindow);
    TEST_CHECK(workspace.hub.find(id) && fs::exists(path) && workspace.hub.canUndo());
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.shutdownPending(); });
    TEST_CHECK(!fs::exists(path));
  }

  void batchRenameHistory(Pump& pump) {
    Fixture fixture;
    fixture.write("a");
    fixture.write("b");
    Workspace workspace;
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    auto job = workspace.hub.create<luciole::BatchRenameService>(workspace.page);
    auto& service = job->service<luciole::BatchRenameService>();
    TEST_CHECK(service.prepare({entry(fixture.at("a")), entry(fixture.at("b"))}));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(service.apply());
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.batchRenameHistory());
    TEST_CHECK(!workspace.hub.canRedo());
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    TEST_CHECK(workspace.hub.canUndo());
    fixture.write("b");
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    TEST_CHECK(workspace.hub.historyReplayBusy() && !workspace.hub.canUndo());
    const auto undoActivity = workspace.hub.activities().front();
    TEST_CHECK(undoActivity.title == "Undo batch rename");
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(fs::exists(fixture.root / "a_001") && !fs::exists(fixture.root / "a"));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Failed);
    TEST_CHECK(fs::remove(fixture.root / "b"));
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && workspace.hub.canRedo());
    TEST_CHECK(fs::exists(fixture.root / "a") && fs::exists(fixture.root / "b"));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    TEST_CHECK(workspace.hub.activities().front().title == "Redo batch rename");
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(fs::exists(fixture.root / "a_001") && fs::exists(fixture.root / "b_002"));
    fixture.write("b_002");
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
    workspace.hub.detach(other);
  }

  void renameHistoryReplacement(Pump& pump) {
    Fixture fixture;
    fixture.write("a");
    fixture.write("b");
    fixture.write("c");
    fixture.write("d");
    Workspace workspace;
    auto first = workspace.hub.create<luciole::BatchRenameService>(workspace.page);
    auto second = workspace.hub.create<luciole::BatchRenameService>(workspace.page);
    TEST_CHECK(first->service<luciole::BatchRenameService>().prepare({entry(fixture.at("a")), entry(fixture.at("b"))}));
    TEST_CHECK(
        second->service<luciole::BatchRenameService>().prepare({entry(fixture.at("c")), entry(fixture.at("d"))})
    );
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(first->service<luciole::BatchRenameService>().apply());
    TEST_CHECK(second->service<luciole::BatchRenameService>().apply());
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo());
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(fs::exists(fixture.root / "a_001") && fs::exists(fixture.root / "b_002"));
    TEST_CHECK(fs::exists(fixture.root / "c") && fs::exists(fixture.root / "d"));
    TEST_CHECK(workspace.hub.canRedo());
    auto single = workspace.hub.create<luciole::RenameService>(workspace.page);
    TEST_CHECK(single->service<luciole::RenameService>().prepare(fixture.at("c")));
    pump.until([&] { return !single->running(); });
    TEST_CHECK(workspace.hub.canRedo());
    TEST_CHECK(single->service<luciole::RenameService>().rename("single"));
    TEST_CHECK(!workspace.hub.canRedo());
    pump.until([&] { return !single->running(); });
    TEST_CHECK(workspace.hub.canUndo() && !workspace.hub.batchRenameHistory());
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(fs::exists(fixture.root / "c"));
  }
  void creationHistory(Pump& pump) {
    Fixture fixture;
    Workspace workspace;
    auto job = workspace.hub.create<luciole::CreateService>(workspace.page);
    auto& service = job->service<luciole::CreateService>();
    TEST_CHECK(service.prepare(fixture.at("destination"), luciole::CreateKind::EmptyFile));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(service.create("created"));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Create File");
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    TEST_CHECK(workspace.hub.historyReplayBusy() && !workspace.hub.canUndo());
    const auto activity = workspace.hub.activities().front();
    TEST_CHECK(activity.title == "Undo: Create file" && activity.canCancel);
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!fs::exists(fixture.root / "destination/created") && workspace.hub.canRedo());
    fs::create_symlink("missing", fixture.root / "destination/created");
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canRedo() && fs::read_symlink(fixture.root / "destination/created") == "missing");
    TEST_CHECK(fs::remove(fixture.root / "destination/created"));
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && fs::is_regular_file(fixture.root / "destination/created"));
    fixture.write("destination/created");
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(fs::is_regular_file(fixture.root / "destination/created"));
    workspace.hub.detach(other);
  }

  void creationHistoryReplacement(Pump& pump) {
    Fixture fixture;
    fixture.write("source");
    Workspace workspace;
    auto first = workspace.hub.create<luciole::CreateService>(workspace.page);
    auto second = workspace.hub.create<luciole::CreateService>(workspace.page);
    TEST_CHECK(
        first->service<luciole::CreateService>().prepare(fixture.at("destination"), luciole::CreateKind::Folder)
    );
    TEST_CHECK(
        second->service<luciole::CreateService>().prepare(fixture.at("destination"), luciole::CreateKind::EmptyFile)
    );
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(first->service<luciole::CreateService>().create("older"));
    TEST_CHECK(second->service<luciole::CreateService>().create("newer"));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.historyLabel(false) == "Undo Create File");
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(fs::is_directory(fixture.root / "destination/older") && !fs::exists(fixture.root / "destination/newer"));
    TEST_CHECK(workspace.hub.canRedo());
    auto rename = workspace.hub.create<luciole::RenameService>(workspace.page);
    TEST_CHECK(rename->service<luciole::RenameService>().prepare(fixture.at("source")));
    pump.until([&] { return !rename->running(); });
    TEST_CHECK(workspace.hub.canRedo());
    TEST_CHECK(rename->service<luciole::RenameService>().rename("renamed"));
    TEST_CHECK(!workspace.hub.canRedo());
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Rename");
    auto create = workspace.hub.create<luciole::CreateService>(workspace.page);
    TEST_CHECK(
        create->service<luciole::CreateService>().prepare(fixture.at("destination"), luciole::CreateKind::Folder)
    );
    pump.until([&] { return !create->running(); });
    TEST_CHECK(workspace.hub.canUndo());
    TEST_CHECK(create->service<luciole::CreateService>().create("last"));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Create Folder");
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!fs::exists(fixture.root / "destination/last") && fs::exists(fixture.root / "renamed"));
  }

  void moveHistory(Pump& pump) {
    Fixture fixture;
    fixture.write("a");
    fixture.write("b");
    Workspace workspace;
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    TEST_CHECK(job->service<luciole::TransferService>().start(
        {{fixture.at("a"), fixture.at("b")}, fixture.at("destination"), luciole::TransferAction::Move}
    ));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Move");
    TEST_CHECK(!job->service<luciole::TransferService>().receipt());
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    fixture.write("b");
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    TEST_CHECK(workspace.hub.historyReplayBusy() && !workspace.hub.canUndo());
    TEST_CHECK(workspace.hub.activities().front().title == "Undo: Move files");
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(!fs::exists(fixture.root / "a") && fs::exists(fixture.root / "destination/a"));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Failed);
    TEST_CHECK(fs::remove(fixture.root / "b"));
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canRedo() && workspace.hub.historyLabel(true) == "Redo Move");
    TEST_CHECK(fs::exists(fixture.root / "a") && fs::exists(fixture.root / "b"));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    TEST_CHECK(workspace.hub.activities().front().title == "Redo: Move files");
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && !workspace.hub.canRedo());
    fixture.write("destination/b");
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
    TEST_CHECK(fs::exists(fixture.root / "destination/a") && fs::exists(fixture.root / "destination/b"));
    workspace.hub.detach(other);
  }

  void moveHistoryReplacement(Pump& pump) {
    Fixture fixture;
    fixture.write("a");
    fixture.write("b");
    Workspace workspace;
    auto first = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto second = workspace.hub.create<luciole::TransferService>(workspace.page);
    TEST_CHECK(first->service<luciole::TransferService>().start(
        {{fixture.at("a")}, fixture.at("destination"), luciole::TransferAction::Move}
    ));
    TEST_CHECK(second->service<luciole::TransferService>().start(
        {{fixture.at("b")}, fixture.at("destination"), luciole::TransferAction::Move}
    ));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.historyLabel(false) == "Undo Move");
    TEST_CHECK(
        !first->service<luciole::TransferService>().receipt() && !second->service<luciole::TransferService>().receipt()
    );
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(fs::exists(fixture.root / "destination/a") && fs::exists(fixture.root / "b"));
    TEST_CHECK(workspace.hub.canRedo());
    auto create = workspace.hub.create<luciole::CreateService>(workspace.page);
    TEST_CHECK(
        create->service<luciole::CreateService>().prepare(fixture.at("destination"), luciole::CreateKind::Folder)
    );
    pump.until([&] { return !create->running(); });
    TEST_CHECK(workspace.hub.canRedo());
    TEST_CHECK(create->service<luciole::CreateService>().create("newer"));
    TEST_CHECK(!workspace.hub.canRedo());
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.historyLabel(false) == "Undo Create Folder");
    auto copy = workspace.hub.create<luciole::TransferService>(workspace.page);
    TEST_CHECK(copy->service<luciole::TransferService>().start(
        {{fixture.at("b")}, fixture.at("destination"), luciole::TransferAction::Copy}
    ));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Copy");
  }

  void copyHistory(Pump& pump) {
    for (const auto action : {luciole::TransferAction::Copy, luciole::TransferAction::Link}) {
      Fixture fixture;
      fixture.write("a");
      fs::create_directory(fixture.root / "folder");
      fixture.write("folder/inside");
      Workspace workspace;
      const auto otherWindow = workspace.model.addWindow();
      const auto other = workspace.model.addTab(otherWindow);
      Owner otherOwner;
      workspace.hub.attach(other, otherOwner);
      auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
      TEST_CHECK(job->service<luciole::TransferService>().start(
          {{fixture.at("a"), fixture.at("folder")}, fixture.at("destination"), action}
      ));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canUndo() && !job->service<luciole::TransferService>().copyReceipt());
      TEST_CHECK(
          workspace.hub.historyLabel(false)
          == (action == luciole::TransferAction::Copy ? "Undo Copy" : "Undo Create Links")
      );
      job.reset();
      TEST_CHECK(workspace.model.close(workspace.page));
      workspace.hub.detach(workspace.page);
      workspace.hub.update(otherWindow);
      TEST_CHECK(workspace.hub.replayHistory(other, false));
      TEST_CHECK(
          workspace.hub.activities().front().title
          == (action == luciole::TransferAction::Copy ? "Undo: Copy files" : "Undo: Create links")
      );
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/a"));
      auto* undo =
          workspace.hub.newest(other, [](const OperationJob& item) { return item.kind() == JobKind::Transfer; });
      TEST_CHECK(undo);
      TEST_CHECK(undo->service<luciole::TransferService>().results()[0].outcome == luciole::TransferOutcome::Deleted);
      TEST_CHECK(!undo->service<luciole::TransferService>().results()[0].destination);
      TEST_CHECK(fs::is_empty(fixture.root / "destination"));
      fixture.write("destination/a");
      TEST_CHECK(workspace.hub.replayHistory(other, true));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/folder"));
      TEST_CHECK(fs::remove(fixture.root / "destination/a"));
      TEST_CHECK(workspace.hub.replayHistory(other, true));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/folder"));
      TEST_CHECK(workspace.hub.replayHistory(other, false));
      pump.until([&] { return !workspace.hub.busy(); });
      undo = workspace.hub.newest(other, [](const OperationJob& item) { return item.kind() == JobKind::Transfer; });
      TEST_CHECK(!undo->service<luciole::TransferService>().results()[0].destination);
      auto create = workspace.hub.create<luciole::CreateService>(other);
      TEST_CHECK(
          create->service<luciole::CreateService>().prepare(fixture.at("destination"), luciole::CreateKind::Folder)
      );
      pump.until([&] { return !create->running(); });
      TEST_CHECK(workspace.hub.canRedo());
      TEST_CHECK(create->service<luciole::CreateService>().create("newer"));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(fs::exists(fixture.root / "destination/newer") && fs::exists(fixture.root / "a"));
      TEST_CHECK(workspace.hub.historyLabel(false) == "Undo Create Folder");
      workspace.hub.shutdown();
      pump.until([&] { return !workspace.hub.busy(); });
      workspace.hub.detach(other);
    }
  }
  void overwriteHistory(Pump& pump, const fs::path& parent = {}) {
    for (const auto action :
         {luciole::TransferAction::Copy, luciole::TransferAction::Move, luciole::TransferAction::Link}) {
      for (bool cross : {false, true}) {
        if (cross && (!parent.empty() || ::access("/dev/shm", W_OK) != 0)) {
          continue;
        }
        for (unsigned shape = 0; shape < 5; ++shape) {
          Fixture source(parent), target(cross ? fs::path("/dev/shm") : parent);
          const auto incoming = source.root / "item", destination = target.root / "destination/item";
          const bool folder = shape < 4 && (shape & 1U), oldFolder = shape < 4 && (shape & 2U);
          if (folder) {
            fs::create_directory(incoming);
            std::ofstream(incoming / "new") << "incoming bytes";
          } else if (shape == 4) {
            fs::create_symlink("missing-new", incoming);
          } else {
            std::ofstream(incoming) << "incoming bytes";
          }
          if (oldFolder) {
            fs::create_directory(destination);
            std::ofstream(destination / "old") << "old bytes";
          } else if (shape == 4) {
            fs::create_symlink("missing-old", destination);
          } else {
            std::ofstream(destination) << "old bytes";
          }
          if (shape == 1) {
            fs::create_hard_link(destination, target.root / "outside-alias");
          }
          const auto old = luciole::checkedFd(::open(destination.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
          std::ofstream(source.root / "canary") << "unrelated bytes";
          Workspace workspace;
          auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
          auto& service = job->service<luciole::TransferService>();
          TEST_CHECK(service.start({{source.at("item")}, target.at("destination"), action}));
          std::uint64_t answered = 0;
          pump.until([&] {
            if (const auto conflict = service.conflict(); conflict && conflict->id != answered) {
              answered = conflict->id;
              TEST_CHECK(service.resolve(answered, luciole::TransferConflictChoice::Replace));
            }
            return !workspace.hub.busy();
          });
          TEST_CHECK(workspace.hub.canUndo());
          TEST_CHECK(luciole::statFd(old.get()).st_nlink == (shape == 1 ? 1U : 0U));
          const auto noBackups = [&] {
            for (const auto& entry : fs::recursive_directory_iterator(target.root)) {
              TEST_CHECK(!entry.path().filename().native().starts_with(".luciole-"));
            }
          };
          const auto verify = [&](const fs::path& path, bool linked) {
            if (linked) {
              TEST_CHECK(fs::read_symlink(path) == incoming);
            } else if (folder) {
              std::string bytes;
              std::getline(std::ifstream(path / "new"), bytes);
              TEST_CHECK(bytes == "incoming bytes" && !fs::exists(path / "old"));
            } else if (shape == 4) {
              TEST_CHECK(fs::read_symlink(path) == "missing-new");
            } else {
              std::string bytes;
              std::getline(std::ifstream(path), bytes);
              TEST_CHECK(bytes == "incoming bytes");
            }
          };
          noBackups();
          verify(destination, action == luciole::TransferAction::Link);
          if (shape == 1) {
            std::ofstream(target.root / "outside-alias") << "edited outside alias";
          }
          for (int cycle = 0; cycle < 2; ++cycle) {
            TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
            pump.until([&] { return !workspace.hub.busy(); });
            TEST_CHECK(workspace.hub.canRedo());
            TEST_CHECK(fs::symlink_status(destination).type() == fs::file_type::not_found);
            verify(incoming, false);
            TEST_CHECK(workspace.hub.replayHistory(workspace.page, true));
            pump.until([&] { return !workspace.hub.busy(); });
            TEST_CHECK(workspace.hub.canUndo());
            verify(destination, action == luciole::TransferAction::Link);
            noBackups();
          }
          std::string bytes;
          std::getline(std::ifstream(source.root / "canary"), bytes);
          TEST_CHECK(bytes == "unrelated bytes");
          workspace.hub.shutdown();
          pump.until([&] { return !workspace.hub.busy(); });
          workspace.hub.detach(workspace.page);
          noBackups();
        }
      }
    }
  }

  void replacementMergeHistory(Pump& pump) {
    Fixture fixture;
    fs::create_directory(fixture.root / "tree");
    fs::create_directory(fixture.root / "destination/tree");
    fixture.write("tree/document");
    fixture.write("tree/new");
    fixture.write("destination/tree/document");
    fixture.write("destination/tree/keep");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("tree")}, fixture.at("destination"), luciole::TransferAction::Copy}));
    std::uint64_t answeredConflict = 0;
    pump.until([&] {
      if (const auto conflict = service.conflict(); conflict && conflict->id != answeredConflict) {
        answeredConflict = conflict->id;
        TEST_CHECK(service.resolve(
            conflict->id,
            conflict->canMerge ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace
        ));
      }
      return !workspace.hub.busy();
    });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Copy");
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/tree/new"));
    TEST_CHECK(fs::exists(fixture.root / "destination/tree/keep"));
    TEST_CHECK(workspace.hub.activities().front().title == "Undo: Copy files");
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/tree/new"));
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/document"));
    fixture.write("destination/tree/document");
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && workspace.hub.canRedo());
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Failed);
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/new"));
    TEST_CHECK(fs::exists(fixture.root / "tree/new"));
    TEST_CHECK(fs::remove(fixture.root / "destination/tree/document"));
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/tree/new"));
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.busy(); });
    workspace.hub.detach(other);
  }

  void moveReplacementMergeHistory(Pump& pump) {
    Fixture fixture;
    fs::create_directory(fixture.root / "tree");
    fs::create_directory(fixture.root / "destination/tree");
    fixture.write("tree/document");
    fixture.write("tree/new");
    fixture.write("destination/tree/document");
    fixture.write("destination/tree/keep");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("tree")}, fixture.at("destination"), luciole::TransferAction::Move}));
    std::uint64_t answeredConflict = 0;
    pump.until([&] {
      if (const auto conflict = service.conflict(); conflict && conflict->id != answeredConflict) {
        answeredConflict = conflict->id;
        TEST_CHECK(service.resolve(
            conflict->id,
            conflict->canMerge ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace
        ));
      }
      return !workspace.hub.busy();
    });
    TEST_CHECK(workspace.hub.canUndo() && workspace.hub.historyLabel(false) == "Undo Move");
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/tree/new"));
    TEST_CHECK(fs::exists(fixture.root / "destination/tree/keep"));
    TEST_CHECK(workspace.hub.activities().front().title == "Undo: Move files");
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(
        workspace.hub.canUndo()
        && fs::exists(fixture.root / "destination/tree/new")
        && !fs::exists(fixture.root / "tree")
    );
    TEST_CHECK(workspace.hub.replayHistory(other, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/document"));
    fixture.write("destination/tree/document");
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(!workspace.hub.canUndo() && workspace.hub.canRedo());
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Failed);
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/new"));
    TEST_CHECK(fs::exists(fixture.root / "tree/new"));
    TEST_CHECK(fs::remove(fixture.root / "destination/tree/document"));
    TEST_CHECK(workspace.hub.replayHistory(other, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/tree/new"));
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.busy(); });
    workspace.hub.detach(other);
  }

  void repeatedTransferHistory(Pump& pump) {
    for (const auto action : {luciole::TransferAction::Copy, luciole::TransferAction::Move}) {
      Fixture fixture;
      fs::create_directory(fixture.root / "one");
      fs::create_directory(fixture.root / "two");
      fixture.write("one/item");
      fixture.write("two/item");
      fixture.write("destination/item");
      fs::create_hard_link(fixture.root / "destination/item", fixture.root / "alias");
      Workspace workspace;
      auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
      auto& service = job->service<luciole::TransferService>();
      TEST_CHECK(service.start({{fixture.at("one/item"), fixture.at("two/item")}, fixture.at("destination"), action}));
      std::uint64_t answeredConflict = 0;
      pump.until([&] {
        if (const auto conflict = service.conflict(); conflict && conflict->id != answeredConflict) {
          answeredConflict = conflict->id;
          TEST_CHECK(service.resolve(conflict->id, luciole::TransferConflictChoice::Replace));
        }
        return !workspace.hub.busy();
      });
      if (action == luciole::TransferAction::Move) {
        TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
        TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
        workspace.hub.shutdown();
        pump.until([&] { return !workspace.hub.busy(); });
        workspace.hub.detach(workspace.page);
        continue;
      }
      TEST_CHECK(workspace.hub.canUndo());
      const auto otherWindow = workspace.model.addWindow(), other = workspace.model.addTab(otherWindow);
      Owner otherOwner;
      workspace.hub.attach(other, otherOwner);
      job.reset();
      TEST_CHECK(workspace.model.close(workspace.page));
      workspace.hub.detach(workspace.page);
      workspace.hub.update(otherWindow);
      TEST_CHECK(workspace.hub.replayHistory(other, false));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/item"));
      TEST_CHECK(fs::exists(fixture.root / "one/item") && fs::exists(fixture.root / "two/item"));
      TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
      TEST_CHECK(workspace.hub.replayHistory(other, true));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canUndo());
      TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
      workspace.hub.shutdown();
      pump.until([&] { return !workspace.hub.busy(); });
      workspace.hub.detach(other);
      for (const auto& path : fs::recursive_directory_iterator(fixture.root)) {
        TEST_CHECK(!path.path().filename().native().starts_with(".luciole-create-"));
      }
      std::ifstream input(fixture.root / "alias");
      std::string contents;
      std::getline(input, contents);
      TEST_CHECK(contents == "destination/item");
    }
  }
  void overlappingTransferHistory(Pump& pump) {
    for (const auto action : {luciole::TransferAction::Copy, luciole::TransferAction::Move}) {
      Fixture fixture;
      fs::create_directories(fixture.root / "one/tree/sub");
      fs::create_directories(fixture.root / "two/tree/sub");
      fixture.write("one/tree/sub/item");
      fixture.write("one/tree/keep");
      fixture.write("two/tree/sub/item");
      fixture.write("two/tree/new");
      Workspace workspace;
      auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
      auto& service = job->service<luciole::TransferService>();
      TEST_CHECK(service.start({{fixture.at("one/tree"), fixture.at("two/tree")}, fixture.at("destination"), action}));
      std::uint64_t answeredConflict = 0;
      pump.until([&] {
        if (const auto conflict = service.conflict(); conflict && conflict->id != answeredConflict) {
          answeredConflict = conflict->id;
          TEST_CHECK(service.resolve(
              conflict->id,
              conflict->canMerge ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace
          ));
        }
        return !workspace.hub.busy();
      });
      if (action == luciole::TransferAction::Move) {
        TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
        TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
        workspace.hub.shutdown();
        pump.until([&] { return !workspace.hub.busy(); });
        workspace.hub.detach(workspace.page);
        continue;
      }
      TEST_CHECK(
          workspace.hub.canUndo()
          && workspace.hub.historyLabel(false) == (action == luciole::TransferAction::Copy ? "Undo Copy" : "Undo Move")
      );
      const auto otherWindow = workspace.model.addWindow(), other = workspace.model.addTab(otherWindow);
      Owner otherOwner;
      workspace.hub.attach(other, otherOwner);
      job.reset();
      TEST_CHECK(workspace.model.close(workspace.page));
      workspace.hub.detach(workspace.page);
      workspace.hub.update(otherWindow);
      TEST_CHECK(workspace.hub.replayHistory(other, false));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/tree"));
      TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
      TEST_CHECK(workspace.hub.replayHistory(other, true));
      pump.until([&] { return !workspace.hub.busy(); });
      TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/tree/keep"));
      TEST_CHECK(fs::exists(fixture.root / "destination/tree/new"));
      TEST_CHECK(fs::exists(fixture.root / "one/tree/sub/item") == (action == luciole::TransferAction::Copy));
      TEST_CHECK(fs::exists(fixture.root / "two/tree/sub/item") == (action == luciole::TransferAction::Copy));
      TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
      workspace.hub.shutdown();
      pump.until([&] { return !workspace.hub.busy(); });
      workspace.hub.detach(other);
      for (const auto& entry : fs::recursive_directory_iterator(fixture.root)) {
        TEST_CHECK(!entry.path().filename().native().starts_with(".luciole-create-"));
      }
    }
  }

  void ancestorTransferHistory(Pump& pump, luciole::TransferAction action) {
    Fixture fixture;
    for (const auto* name : {"one/tree", "two/tree", "destination/tree"}) {
      fs::create_directories(fixture.root / name);
    }
    fixture.write("one/tree/item");
    fixture.write("two/tree/final");
    fixture.write("destination/tree/item");
    fixture.write("destination/tree/keep");
    fs::create_hard_link(fixture.root / "destination/tree/item", fixture.root / "alias");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("one/tree"), fixture.at("two/tree")}, fixture.at("destination"), action}));
    std::uint64_t answered = 0;
    unsigned conflicts = 0;
    pump.until([&] {
      if (const auto conflict = service.conflict(); conflict && conflict->id != answered) {
        answered = conflict->id;
        TEST_CHECK(service.resolve(
            conflict->id,
            ++conflicts == 1 ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace
        ));
      }
      return !workspace.hub.busy();
    });
    TEST_CHECK(conflicts == 3);
    if (action == luciole::TransferAction::Move) {
      TEST_CHECK(!workspace.hub.canUndo() && !workspace.hub.canRedo());
      TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
      TEST_CHECK(fs::exists(fixture.root / "destination/tree/final"));
      TEST_CHECK(!fs::exists(fixture.root / "one/tree") && !fs::exists(fixture.root / "two/tree"));
      workspace.hub.shutdown();
      pump.until([&] { return !workspace.hub.busy(); });
      workspace.hub.detach(workspace.page);
      return;
    }
    TEST_CHECK(
        conflicts == 3
        && workspace.hub.canUndo()
        && workspace.hub.historyLabel(false) == (action == luciole::TransferAction::Copy ? "Undo Copy" : "Undo Move")
    );
    const auto window = workspace.model.addWindow(), page = workspace.model.addTab(window);
    Owner owner;
    workspace.hub.attach(page, owner);
    job.reset();
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(window);
    TEST_CHECK(workspace.hub.replayHistory(page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canRedo() && !fs::exists(fixture.root / "destination/tree"));
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/final"));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    TEST_CHECK(workspace.hub.replayHistory(page, true));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.canUndo() && fs::exists(fixture.root / "destination/tree/final"));
    TEST_CHECK(!fs::exists(fixture.root / "destination/tree/item"));
    TEST_CHECK(fs::exists(fixture.root / "one/tree/item") == (action == luciole::TransferAction::Copy));
    TEST_CHECK(fs::exists(fixture.root / "two/tree/final") == (action == luciole::TransferAction::Copy));
    TEST_CHECK(workspace.hub.activities().front().state == ActivityState::Succeeded);
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.busy(); });
    workspace.hub.detach(page);
    for (const auto& entry : fs::recursive_directory_iterator(fixture.root)) {
      TEST_CHECK(!entry.path().filename().native().starts_with(".luciole-create-"));
    }
    std::string contents;
    std::ifstream input(fixture.root / "alias");
    std::getline(input, contents);
    TEST_CHECK(contents == "destination/tree/item");
  }

  void copyCleanupReport(Pump& pump) {
    Fixture fixture;
    fixture.write("a");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    TEST_CHECK(job->service<luciole::TransferService>().start(
        {{fixture.at("a")}, fixture.at("destination"), luciole::TransferAction::Copy}
    ));
    pump.until([&] { return !workspace.hub.busy(); });
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, false));
    pump.until([&] { return !workspace.hub.busy(); });
    const auto* undo =
        workspace.hub.newest(workspace.page, [](const OperationJob& item) { return item.kind() == JobKind::Transfer; });
    TEST_CHECK(!undo->service<luciole::TransferService>().results()[0].destination);
    TEST_CHECK(fs::is_empty(fixture.root / "destination"));
    std::ofstream(fixture.root / "a") << "changed original source";
    TEST_CHECK(workspace.hub.replayHistory(workspace.page, true));
    pump.until([&] { return !workspace.hub.busy(); });
    std::string copied;
    std::getline(std::ifstream(fixture.root / "destination/a"), copied);
    TEST_CHECK(copied == "changed original source");
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.busy(); });
    workspace.hub.update(workspace.window);
    const auto activities = workspace.hub.activities();
    TEST_CHECK(activities.front().state == ActivityState::Succeeded);
    TEST_CHECK(fs::exists(fixture.root / "destination/a") && fs::exists(fixture.root / "a"));
    for (const auto& entry : fs::recursive_directory_iterator(fixture.root)) {
      TEST_CHECK(!entry.path().filename().native().starts_with(".luciole-"));
    }
    TEST_CHECK(!activities.front().canCancel && !activities.front().canRetry);
  }

  void transferLifecycle(Pump& pump) {
    Fixture fixture;
    fixture.write("success");
    fixture.write("missing");
    fixture.write("destination/missing");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(workspace.hub.activities().empty());
    TEST_CHECK(service.start(
        {{fixture.at("success"), fixture.at("missing")}, fixture.at("destination"), luciole::TransferAction::Copy}
    ));
    auto live = workspace.hub.activities();
    TEST_CHECK(live.size() == 1 && !live[0].finished && live[0].canCancel);
    pump.until([&] { return service.conflict().has_value(); });
    const auto destination = fixture.root / "destination";
    const auto held = fixture.root / "held-destination";
    // A changed destination identity forces failure for both root and ordinary users.
    fs::rename(destination, held);
    fs::create_directory(destination);
    TEST_CHECK(service.resolve(service.conflict()->id, luciole::TransferConflictChoice::Replace));
    pump.until([&] { return !service.busy(); });
    auto result = workspace.hub.activities();
    TEST_CHECK(
        result.size() == 1 && result[0].finished && result[0].state == ActivityState::Partial && result[0].canRetry
    );
    TEST_CHECK(service.results().size() == 2);
    TEST_CHECK(service.results()[0].outcome == luciole::TransferOutcome::Copied);
    TEST_CHECK(service.results()[1].outcome == luciole::TransferOutcome::Failed);
    TEST_CHECK(service.results()[1].error && service.results()[1].error->kind == luciole::FileErrorKind::Changed);
    TEST_CHECK(fs::is_regular_file(held / "success") && fs::is_empty(destination));
    TEST_CHECK(result[0].report && result[0].report->contains("missing"));
    TEST_CHECK(!workspace.hub.cancelActivity(job->id()));
    // Restore the same directory identity so the captured failed item can retry.
    TEST_CHECK(fs::remove(destination));
    fs::rename(held, destination);
    TEST_CHECK(service.retryFailed());
    live = workspace.hub.activities();
    TEST_CHECK(live.size() == 1 && live[0].id == job->id() && !live[0].finished);
    std::uint64_t answeredConflict = 0;
    pump.until([&] {
      if (const auto conflict = service.conflict(); conflict && conflict->id != answeredConflict) {
        answeredConflict = conflict->id;
        TEST_CHECK(service.resolve(conflict->id, luciole::TransferConflictChoice::Replace));
      }
      return !service.busy();
    });
    result = workspace.hub.activities();
    TEST_CHECK(result.size() == 1 && result[0].state == ActivityState::Succeeded && !result[0].canRetry);
    TEST_CHECK(fs::is_regular_file(fixture.root / "destination/missing"));
    TEST_CHECK(workspace.owner.changes >= 4);
    workspace.hub.clearFinishedActivities();
    TEST_CHECK(workspace.hub.activities().empty());
  }
  void conflictCancelAndRehome(Pump& pump) {
    Fixture fixture;
    fixture.write("conflict");
    fixture.write("destination/conflict");
    Workspace workspace;
    const auto other = workspace.model.addTab(workspace.window);
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("conflict")}, fixture.at("destination"), luciole::TransferAction::Copy}));
    pump.until([&] { return service.conflict().has_value(); });
    auto live = workspace.hub.activities();
    TEST_CHECK(live.size() == 1 && live[0].state == ActivityState::Waiting && live[0].canReview && live[0].canCancel);
    workspace.hub.clearFinishedActivities();
    TEST_CHECK(workspace.hub.activities().size() == 1 && service.busy());
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(workspace.window);
    TEST_CHECK(workspace.hub.owner(*job) == other && service.conflict());
    TEST_CHECK(workspace.hub.cancelActivity(job->id()));
    pump.until([&] { return !service.busy(); });
    auto result = workspace.hub.activities();
    TEST_CHECK(result.size() == 1 && result[0].state == ActivityState::Cancelled && result[0].finished);
    TEST_CHECK(!workspace.hub.cancelActivity(999999));
    TEST_CHECK(!workspace.hub.activityReport(999999));
  }
  void historyAndInspection(Pump& pump) {
    Fixture fixture;
    Workspace workspace;
    auto inspection = workspace.hub.create<luciole::PermissionService>(workspace.page, JobScope::Page);
    TEST_CHECK(inspection->service<luciole::PermissionService>().prepare(fixture.at("destination")));
    pump.until([&] { return !inspection->running(); });
    TEST_CHECK(workspace.hub.activities().empty());
    for (unsigned index = 0; index < 16; ++index) {
      auto job = workspace.hub.create<luciole::CreateService>(workspace.page, JobScope::Page);
      auto& service = job->service<luciole::CreateService>();
      TEST_CHECK(service.prepare(fixture.at("destination"), luciole::CreateKind::EmptyFile));
      pump.until([&] { return !service.busy(); });
      const auto ready = jobActivity(*job);
      TEST_CHECK(ready && !ready->finished && ready->canReview);
      TEST_CHECK(service.create(std::to_string(index)));
      pump.until([&] { return !service.busy(); });
      TEST_CHECK(service.snapshot().status == luciole::CreateStatus::Succeeded);
      job.reset();
      workspace.hub.update(workspace.window);
    }
    const auto results = workspace.hub.activities();
    TEST_CHECK(results.size() == 12);
    TEST_CHECK(workspace.hub.find(results[0].id) == nullptr);
    TEST_CHECK(workspace.hub.activityReport(results[0].id) && results[0].state == ActivityState::Succeeded);
    TEST_CHECK(g_utf8_validate(results[0].report->data(), static_cast<gssize>(results[0].report->size()), nullptr));
    workspace.hub.clearFinishedActivities();
    TEST_CHECK(workspace.hub.activities().empty());
  }
  void boundedReports(Pump& pump) {
    Fixture fixture;
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(workspace.page);
    auto& service = job->service<luciole::TransferService>();
    std::vector<luciole::Location> sources;
    for (unsigned index = 0; index < 600; ++index) {
      std::string name;
      for (unsigned letter = 0; letter < 60; ++letter) {
        name += "文";
      }
      sources.push_back(fixture.at(name + std::to_string(index)));
    }
    TEST_CHECK(service.start({std::move(sources), fixture.at("destination"), luciole::TransferAction::Copy}));
    pump.until([&] { return !service.busy(); });
    const auto report = workspace.hub.activityReport(job->id());
    TEST_CHECK(report && report->size() <= 64 * 1024 && report->contains("Report truncated."));
    TEST_CHECK(g_utf8_validate(report->data(), static_cast<gssize>(report->size()), nullptr));
    TEST_CHECK(workspace.hub.activities()[0].state == ActivityState::Failed);
  }
  void trashMoveNotifications(Pump& pump, bool provider) {
    struct Observer final : OperationHub::Owner {
      std::vector<luciole::TransferResult> effects;
      unsigned notifications = 0;
      void jobChanged(OperationJob&) override {}
      void activityChanged() override {}
      void transfersFinished(const std::vector<luciole::TransferResult>& results) override {
        effects = results;
        ++notifications;
      }
    } observer;
    Fixture fixture;
    fixture.write("source");
    auto source = luciole::Location::fromUri("trash:///missing-notification-source");
    if (provider) {
      const auto original = fixture.at("source");
      TEST_CHECK(g_file_trash(luciole::gioFile(original).get(), nullptr, nullptr));
      const auto items = luciole::listTrashItems(luciole::CancelToken{});
      const auto found = std::ranges::find_if(items, [&](const auto& item) {
        return item.identity.original == original.nativePath();
      });
      TEST_CHECK(found != items.end());
      source = found->location;
    }
    Workspace workspace;
    const auto other = workspace.model.addTab(workspace.model.addWindow());
    workspace.hub.attach(other, observer);
    const auto job = workspace.hub.create<luciole::RestoreService>(workspace.page);
    auto& service = job->service<luciole::RestoreService>();
    TEST_CHECK(service.move({source}, fixture.at("destination")));
    pump.until([&] { return !service.busy(); });
    TEST_CHECK(observer.notifications == 1 && observer.effects.size() == 1);
    TEST_CHECK(observer.effects[0].source == source);
    TEST_CHECK(luciole::transferAffectsLocation(observer.effects, luciole::Location::trash()));
    if (provider) {
      TEST_CHECK(observer.effects[0].outcome == luciole::TransferOutcome::Moved);
      TEST_CHECK(observer.effects[0].destination == fixture.at("destination/source"));
      TEST_CHECK(luciole::transferAffectsLocation(observer.effects, fixture.at("destination")));
      TEST_CHECK(fs::exists(fixture.root / "destination/source") && !fs::exists(fixture.root / "source"));
    } else {
      TEST_CHECK(observer.effects[0].outcome == luciole::TransferOutcome::Failed);
      TEST_CHECK(fs::exists(fixture.root / "source"));
    }
    workspace.hub.detach(other);
  }
  void preparedJobCompletion(Pump& pump) {
    Fixture fixture;
    fixture.write("keep");
    unsigned completions = 0;
    {
      Workspace workspace;
      const auto job = workspace.hub.create<luciole::TrashService>(workspace.page);
      auto& service = job->service<luciole::TrashService>();
      job->whenFinished([&](OperationJob& done) {
        ++completions;
        TEST_CHECK(done.service<luciole::TrashService>().snapshot().status == luciole::TrashStatus::Cancelled);
      });
      TEST_CHECK(service.prepare({fixture.at("keep")}));
      pump.until([&] { return !service.busy(); });
      TEST_CHECK(service.canTrash() && completions == 0);
      service.cancel();
      workspace.hub.update(workspace.window);
      TEST_CHECK(completions == 1 && fs::exists(fixture.root / "keep"));
      workspace.hub.update(workspace.window);
      TEST_CHECK(completions == 1);

      const auto failed = workspace.hub.create<luciole::TrashService>(workspace.page);
      auto& invalid = failed->service<luciole::TrashService>();
      failed->whenFinished([&](OperationJob& done) {
        ++completions;
        TEST_CHECK(done.service<luciole::TrashService>().snapshot().status == luciole::TrashStatus::Error);
      });
      TEST_CHECK(invalid.prepare({fixture.at("missing")}));
      pump.until([&] { return !invalid.busy(); });
      workspace.hub.update(workspace.window);
      TEST_CHECK(completions == 2);

      const auto pending = workspace.hub.create<luciole::TrashService>(workspace.page);
      auto& prepared = pending->service<luciole::TrashService>();
      pending->whenFinished([&](OperationJob&) { ++completions; });
      TEST_CHECK(prepared.prepare({fixture.at("keep")}));
      pump.until([&] { return !prepared.busy(); });
      TEST_CHECK(prepared.canTrash() && completions == 2);
      // Teardown releases the outstanding drop without starting a prepared mutation.
    }
    TEST_CHECK(completions == 3 && fs::exists(fixture.root / "keep"));
  }
  void batchArchiveActivity(Pump& pump) {
    Fixture fixture;
    fixture.write("alpha");
    fixture.write("beta");
    fixture.write("broken.zip");
    luciole::ArchiveService writer;
    for (const auto& name : {std::string("alpha"), std::string("beta")}) {
      TEST_CHECK(writer.compress({fixture.at(name)}, fixture.at(name + ".tar"), luciole::ArchiveFormat::Tar));
      pump.until([&] { return !writer.busy(); });
      TEST_CHECK(!writer.error());
    }
    Workspace workspace;
    const auto otherWindow = workspace.model.addWindow();
    const auto other = workspace.model.addTab(otherWindow);
    Owner otherOwner;
    workspace.hub.attach(other, otherOwner);
    auto job = workspace.hub.create<luciole::ArchiveService>(workspace.page);
    auto& batch = job->service<luciole::ArchiveService>();
    TEST_CHECK(batch.extractMany(
        {fixture.at("alpha.tar"), fixture.at("broken.zip"), fixture.at("beta.tar")}, fixture.at("destination")
    ));
    const auto preparing = workspace.hub.activities();
    TEST_CHECK(preparing.size() == 1 && preparing[0].title == "Extract archives" && preparing[0].canCancel);
    TEST_CHECK(preparing[0].summary.contains("0 of 3 archives"));
    TEST_CHECK(workspace.model.close(workspace.page));
    workspace.hub.detach(workspace.page);
    workspace.hub.update(otherWindow);
    TEST_CHECK(workspace.hub.owner(*job) == other);
    pump.until([&] { return !batch.busy(); });
    const auto finished = workspace.hub.activities();
    TEST_CHECK(finished.size() == 1 && finished[0].state == ActivityState::Partial && finished[0].finished);
    TEST_CHECK(finished[0].summary.contains("2 completed") && finished[0].summary.contains("1 failed"));
    const auto report = workspace.hub.activityReport(job->id());
    TEST_CHECK(
        report && report->contains("alpha.tar") && report->contains("broken.zip") && report->contains("beta.tar")
    );
    TEST_CHECK(report->contains("Extracted") && !report->contains("Moved"));
    std::string alpha, beta;
    std::getline(std::ifstream(fixture.root / "destination/alpha/alpha"), alpha);
    std::getline(std::ifstream(fixture.root / "destination/beta/beta"), beta);
    TEST_CHECK(alpha == "alpha" && beta == "beta");
    auto cancelled = workspace.hub.create<luciole::ArchiveService>(other);
    auto& pending = cancelled->service<luciole::ArchiveService>();
    TEST_CHECK(pending.extractMany({fixture.at("alpha.tar"), fixture.at("beta.tar")}, fixture.at("destination")));
    workspace.hub.shutdown();
    pump.until([&] { return !workspace.hub.shutdownPending(); });
    TEST_CHECK(!pending.busy() && pending.results().size() == 2);
    TEST_CHECK(std::ranges::all_of(pending.results(), [](const auto& result) {
      return result.outcome == luciole::TransferOutcome::Cancelled;
    }));
    TEST_CHECK(fs::exists(fixture.root / "destination/alpha/alpha"));
    workspace.hub.detach(other);
  }

  void cancelledArchive(Pump& pump) {
    Fixture fixture;
    fixture.write("input");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::ArchiveService>(workspace.page);
    auto& archive = job->service<luciole::ArchiveService>();
    TEST_CHECK(archive.compress({fixture.at("input")}, fixture.at("output.zip"), luciole::ArchiveFormat::Zip));
    TEST_CHECK(workspace.hub.cancelActivity(job->id()));
    pump.until([&] { return !archive.busy(); });
    const auto results = workspace.hub.activities();
    TEST_CHECK(results.size() == 1 && results[0].finished && results[0].state == ActivityState::Cancelled);
  }
  void meteredArchiveActivity(Pump& pump) {
    Fixture fixture;
    {
      std::ofstream out(fixture.root / "bulk.bin", std::ios::binary);
      const std::string block(1 << 20, 'B');
      for (int i = 0; i < 128; ++i) {
        out << block;
      }
    }
    luciole::ArchiveService writer;
    TEST_CHECK(writer.compress({fixture.at("bulk.bin")}, fixture.at("bulk.tar"), luciole::ArchiveFormat::Tar));
    pump.until([&] { return !writer.busy(); });
    TEST_CHECK(!writer.error());
    Workspace workspace;
    auto job = workspace.hub.create<luciole::ArchiveService>(workspace.page);
    auto& archive = job->service<luciole::ArchiveService>();
    TEST_CHECK(archive.extract(fixture.at("bulk.tar"), fixture.at("out")));
    pump.until([&] {
      return archive.totalBytes() > 0 && archive.totalItems() > 0;
    }); // Both denominators land before payload is written.
    std::optional<luciole::JobActivity> live;
    pump.until([&] {
      const auto activities = workspace.hub.activities();
      if (!activities.empty() && activities.front().progress) {
        live = activities.front();
        return true;
      }
      return !archive.busy();
    });
    TEST_CHECK(live && live->progress >= 0.0F && live->progress <= 1.0F);
    TEST_CHECK(live && !live->progressText.empty() && live->detailLeft.contains(" of "));
    TEST_CHECK(live && live->statusRight.contains("Extracting"));
    pump.until([&] { return !archive.busy(); });
    TEST_CHECK(!archive.error() && fs::exists(fixture.root / "out/bulk.bin"));
    auto batchJob = workspace.hub.create<luciole::ArchiveService>(workspace.page);
    auto& batch = batchJob->service<luciole::ArchiveService>();
    fs::create_directory(fixture.root / "batch-out");
    TEST_CHECK(batch.extractMany({fixture.at("bulk.tar")}, fixture.at("batch-out")));
    std::optional<luciole::JobActivity> batchMid;
    pump.until([&] {
      if (batch.totalBytes() > 0) {
        for (const auto& activity : workspace.hub.activities()) {
          if (activity.id == batchJob->id()) {
            batchMid = activity;
          }
        }
        return true;
      }
      return !batch.busy();
    });
    // A batch row keeps the per-archive fraction even while its running child publishes byte meters.
    TEST_CHECK(batchMid && batchMid->detailLeft.empty() && batchMid->statusRight.empty() && batchMid->progress);
    pump.until([&] { return !batch.busy(); });
    TEST_CHECK(!batch.error() && fs::exists(fixture.root / "batch-out/bulk/bulk.bin"));
  }
  void cancelledPacedTransferCleanup(Pump& pump) {
    Fixture fixture;
    {
      std::ofstream out(fixture.root / "big.bin", std::ios::binary);
      const std::string block(1024 * 1024, 'P');
      out << block << block << block;
    }
    std::binary_semaphore entered{0}, release{0};
    Workspace workspace;
    auto job = workspace.hub.create<luciole::TransferService>(
        workspace.page, JobScope::Follow,
        luciole::transfer::WritebackOps{
            .removable = [](int, dev_t) { return true; },
            .sync = [](int) {},
            .syncRange =
                [&](int, std::uint64_t, std::uint64_t) {
                  entered.release();
                  release.acquire();
                  return 0;
                },
            .closeFd =
                [](luciole::Fd& fd) {
                  (void)fd.close();
                  errno = EIO;
                  return -1;
                },
            .allowClone = false,
        }
    );
    auto& service = job->service<luciole::TransferService>();
    TEST_CHECK(service.start({{fixture.at("big.bin")}, fixture.at("destination"), luciole::TransferAction::Copy}));
    entered.acquire();
    std::string stagePath;
    for (const auto& entry : fs::directory_iterator(fixture.root / "destination")) {
      if (entry.path().filename().native().starts_with(".luciole-transfer-")) {
        stagePath = entry.path().native();
      }
    }
    TEST_CHECK(!stagePath.empty());
    TEST_CHECK(workspace.hub.cancelActivity(job->id()));
    pump.until([&] { return !service.busy(); });
    // App stays usable while detached cleanup runs; shutdown and removal of this mount wait, unrelated mounts do not.
    TEST_CHECK(!workspace.hub.busy() && workspace.hub.shutdownPending());
    TEST_CHECK(!workspace.hub.removalReady(fixture.at("destination")));
    TEST_CHECK(workspace.hub.removalReady(luciole::Location::fromPath("/proc")));
    // A hung cleanup must wake the GLib main loop and release shutdown once the shutdown timeout expires.
    workspace.hub.shutdown(std::chrono::milliseconds(50));
    pump.untilTimer([&] { return !workspace.hub.shutdownPending(); });
    TEST_CHECK(luciole::transfer::cleanupPending());
    workspace.hub.shutdown(std::chrono::milliseconds(50));
    TEST_CHECK(!workspace.hub.shutdownPending());
    release.release();
    pump.until([] { return !luciole::transfer::cleanupPending(); });
    TEST_CHECK(!workspace.hub.shutdownPending() && workspace.hub.removalReady(fixture.at("destination")));
    workspace.hub.update(workspace.window);
    const auto activities = workspace.hub.activities();
    const auto found = std::ranges::find_if(activities, [](const auto& item) {
      return item.title == "Clean up cancelled transfer" && item.state == ActivityState::Failed && item.report;
    });
    TEST_CHECK(found != activities.end() && found->report->contains(stagePath));
  }

  void detachedPreparingRenameCommit(Pump& pump) {
    Fixture fixture;
    fixture.write("before.txt");
    Workspace workspace;
    auto job = workspace.hub.create<luciole::RenameService>(workspace.page, JobScope::Page);
    auto& service = job->service<luciole::RenameService>();
    TEST_CHECK(service.prepare(fixture.at("before.txt")));
    // Follow and queue the rename via whenIdle while Preparing (simulating focus loss or tab switch before prepare).
    workspace.hub.follow(*job);
    job->whenIdle([](OperationJob& done) {
      auto& renamer = done.service<luciole::RenameService>();
      if (renamer.canRename()) {
        (void)renamer.rename("after.txt");
      }
    });
    job.reset();
    pump.until([&] { return !workspace.hub.busy(); });
    workspace.hub.update(workspace.window);
    TEST_CHECK(!fs::exists(fixture.root / "before.txt") && fs::exists(fixture.root / "after.txt"));
    TEST_CHECK(workspace.hub.canUndo());
  }
} // namespace

int main(int argc, char** argv) {
  Pump pump;
  if (argc == 3 && std::string_view(argv[1]) == "--overwrite-filesystem") {
    overwriteHistory(pump, argv[2]);
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--trash-provider") {
    trashMoveNotifications(pump, true);
    return 0;
  }
  TEST_CHECK(argc == 1);
  activityAttention();
  removableFlushActivity(pump);
  transferMetersLine();
  transferProgressActivity(pump);
  pausedActivity(pump);
  overwriteHistory(pump);
  trashMoveNotifications(pump, false);
  transferLifecycle(pump);
  conflictCancelAndRehome(pump);
  historyAndInspection(pump);
  cancelledArchive(pump);
  meteredArchiveActivity(pump);
  batchArchiveActivity(pump);
  preparedJobCompletion(pump);
  boundedReports(pump);
  archiveDragRetention(pump);
  batchRenameHistory(pump);
  renameHistoryReplacement(pump);
  creationHistory(pump);
  creationHistoryReplacement(pump);
  moveHistory(pump);
  moveHistoryReplacement(pump);
  copyHistory(pump);
  replacementMergeHistory(pump);
  moveReplacementMergeHistory(pump);
  repeatedTransferHistory(pump);
  overlappingTransferHistory(pump);
  ancestorTransferHistory(pump, luciole::TransferAction::Copy);
  ancestorTransferHistory(pump, luciole::TransferAction::Move);
  copyCleanupReport(pump);
  cancelledPacedTransferCleanup(pump);
  detachedPreparingRenameCommit(pump);
  pump.until([] { return !luciole::CopyReceipt::cleanupPending() && !luciole::transfer::cleanupPending(); });
}
