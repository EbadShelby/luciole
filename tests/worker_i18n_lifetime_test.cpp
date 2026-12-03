#include "core/application_identity.h"
#include "core/files/resource_paths.h"
#include "fs/background_job.h"
#include "i18n/i18n.h"
#include "i18n/i18n_service.h"
#include "test_check.h"

#include <condition_variable>
#include <cstdlib>
#include <glib.h>
#include <mutex>
#include <print>
#include <string>

namespace {
  struct ExitState {
    std::mutex mutex;
    std::condition_variable changed;
    bool started = false;
    bool released = false;
    bool done = false;
    std::string expected;
    std::string actual;
  };
  ExitState state;

  void finishWorker() {
    {
      const std::scoped_lock lock(state.mutex);
      state.released = true;
    }
    state.changed.notify_one();
    while (!state.done) {
      g_main_context_iteration(nullptr, TRUE);
    }
    TEST_CHECK(state.actual == state.expected);
    std::println("worker translation survives process teardown");
  }
} // namespace

int main() {
  // Registered before service initialization: ordinary static destruction reaches
  // the service before this callback lets the already-running worker translate.
  TEST_CHECK(std::atexit(finishWorker) == 0);
  setApplicationIdentity({.name = "luciole", .envPrefix = "LUCIOLE"});
  paths::setAssetRoots({.application = LUCIOLE_SOURCE_ROOT "/assets", .library = LUCIOLE_SOURCE_ROOT "/lib/assets"});
  i18n::Service::instance().init("en");
  state.expected = i18n::tr("common.cancelled-message");
  TEST_CHECK(!state.expected.empty() && !state.expected.starts_with("!!"));
  luciole::runJob<std::string>(
      [] {
        {
          std::unique_lock lock(state.mutex);
          state.started = true;
          state.changed.notify_one();
          state.changed.wait(lock, [] { return state.released; });
        }
        return i18n::tr("common.cancelled-message");
      },
      [](luciole::JobResult<std::string> result) {
        TEST_CHECK(result.has_value());
        state.actual = std::move(*result);
        state.done = true;
      }
  );
  std::unique_lock lock(state.mutex);
  state.changed.wait(lock, [] { return state.started; });
}
