#include "app/job_activity.h"

#include "app/operation_hub.h"
#include "fs/filename.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <glib.h>
#include <string_view>

namespace {
  using luciole::ActivityState;
  using luciole::JobActivity;
  constexpr std::size_t kReportBytes = 64 * 1024;
  std::string bounded(std::string_view text) {
    const std::string suffix = "\n" + i18n::tr("app.job-activity.report-truncated") + "\n";
    const auto count = std::min(text.size(), kReportBytes);
    const luciole::GString valid(g_utf8_make_valid(text.data(), static_cast<gssize>(count)));
    std::string result(valid.get());
    if (result.size() > kReportBytes - suffix.size() || text.size() > count) {
      auto limit = std::min(result.size(), kReportBytes - suffix.size());
      while (limit && (static_cast<unsigned char>(result[limit]) & 0xc0U) == 0x80U) {
        --limit;
      }
      result.resize(limit);
      result += suffix;
    }
    return result;
  }
  std::string sizeText(std::uint64_t bytes) {
    const luciole::GString text(g_format_size_full(bytes, G_FORMAT_SIZE_IEC_UNITS));
    return text.get();
  }
  std::string itemName(const luciole::Location& location) {
    return location.displayName().value_or(i18n::tr("app.job-activity.item"));
  }
  struct Report {
    std::string text;
    std::size_t rows = 0;
    void add(const std::string& name, const std::string& outcome, const std::optional<luciole::FileError>& error = {}) {
      if (rows++ >= 2048 || text.size() >= kReportBytes) {
        return;
      }
      text += name + "\n  " + outcome + (error ? ": " + error->message : "") + '\n';
    }
    void publish(JobActivity& activity, bool details) const {
      if (details) {
        activity.report = std::make_shared<const std::string>(bounded(
            activity.title
            + "\n"
            + activity.summary
            + "\n\n"
            + text
            + (rows > 2048 ? "\n" + i18n::tr("app.job-activity.item-list-truncated") + "\n" : "")
        ));
      }
    }
  };
  struct Counts {
    std::size_t done = 0, failed = 0, cancelled = 0, skipped = 0;
    bool partial = false;
    // `duration` follows the completed count ("3 completed in 1m 12s") when the service timed the job.
    void finish(JobActivity& activity, std::string_view duration = {}) const {
      activity.finished = true;
      activity.state = failed || partial ? (done || partial ? ActivityState::Partial : ActivityState::Failed)
          : cancelled                    ? ActivityState::Cancelled
                                         : ActivityState::Succeeded;
      activity.summary = duration.empty()
          ? i18n::trp("app.job-activity.count-completed", static_cast<long>(done))
          : i18n::trp("app.job-activity.count-completed-in", static_cast<long>(done), "duration", duration);
      if (failed) {
        activity.summary += " · " + i18n::trp("app.job-activity.count-failed", static_cast<long>(failed));
      }
      if (skipped) {
        activity.summary += " · " + i18n::trp("app.job-activity.count-skipped", static_cast<long>(skipped));
      }
      if (cancelled) {
        activity.summary += " · " + i18n::trp("app.job-activity.count-cancelled", static_cast<long>(cancelled));
      }
      if (partial) {
        activity.summary += " · " + i18n::tr("app.job-activity.incomplete-changes");
      }
    }
  };
  // Formats a [0, 1] fraction once for both the row and Details, keeping incomplete work at 99% at most.
  std::string percentText(float fraction, bool complete) {
    const float clamped = std::clamp(fraction, 0.0F, 1.0F);
    int percent = static_cast<int>(std::lround(clamped * 100.0F));
    if (!complete && percent >= 100) {
      percent = 99;
    }
    return std::format("{}%", percent);
  }
  void progress(JobActivity& activity, std::size_t done, std::size_t total) {
    activity.state = ActivityState::Working;
    activity.summary = total ? i18n::trp("app.job-activity.done-of-count-items", static_cast<long>(total), "done", done)
                             : i18n::trp("app.job-activity.count-items", static_cast<long>(done));
    if (total) {
      const float ratio = std::clamp(static_cast<float>(done) / static_cast<float>(total), 0.0F, 1.0F);
      activity.progress = ratio;
      activity.progressText = percentText(ratio, done >= total);
    }
  }
  void transferResults(
      JobActivity& activity, const std::vector<luciole::TransferResult>& results, bool details,
      std::string_view completedLabel = {}, std::string_view duration = {}
  ) {
    constexpr std::array<std::string_view, 8> nameKeys{"app.job-activity.moved",  "app.job-activity.copied",
                                                       "common.skipped",          "common.failed",
                                                       "common.cancelled",        "app.job-activity.partial",
                                                       "app.job-activity.linked", "app.job-activity.deleted"};
    Counts counts;
    Report report;
    for (const auto& result : results) {
      switch (result.outcome) {
      case luciole::TransferOutcome::Moved:
      case luciole::TransferOutcome::Copied:
      case luciole::TransferOutcome::Linked:
      case luciole::TransferOutcome::Deleted:
        ++counts.done;
        break;
      case luciole::TransferOutcome::Skipped:
        ++counts.skipped;
        break;
      case luciole::TransferOutcome::Failed:
        ++counts.failed;
        break;
      case luciole::TransferOutcome::Cancelled:
        ++counts.cancelled;
        break;
      case luciole::TransferOutcome::Partial:
        counts.partial = true;
        break;
      }
      if (details) {
        const auto append = [&](auto&& self, const luciole::TransferResult& item, unsigned depth) -> void {
          if (report.rows >= 2048 || report.text.size() >= kReportBytes || depth > 128) {
            report.rows = 2049;
            return;
          }
          const auto label = item.outcome == luciole::TransferOutcome::Moved && !completedLabel.empty()
              ? std::string(completedLabel)
              : i18n::tr(nameKeys.at(static_cast<std::size_t>(item.outcome)));
          report.add(itemName(item.source), label, item.error);
          for (const auto& child : item.children) {
            self(self, child, depth + 1);
          }
        };
        append(append, result, 0);
      }
    }
    counts.finish(activity, duration);
    report.publish(activity, details);
  }
  void simple(
      JobActivity& activity, bool running, bool ready, bool succeeded, bool cancelled,
      const std::optional<luciole::FileError>& error, bool details, const std::string& name = ""
  ) {
    activity.finished = !running && !ready;
    activity.state = error && error->kind != luciole::FileErrorKind::Cancelled     ? ActivityState::Failed
        : cancelled || (error && error->kind == luciole::FileErrorKind::Cancelled) ? ActivityState::Cancelled
        : succeeded                                                                ? ActivityState::Succeeded
        : ready                                                                    ? ActivityState::Waiting
                                                                                   : ActivityState::Preparing;
    activity.summary = error ? error->message
        : cancelled          ? i18n::tr("common.cancelled")
        : succeeded          ? i18n::tr("app.job-activity.completed")
        : ready              ? i18n::tr("app.job-activity.waiting-for-confirmation")
                             : i18n::tr("app.job-activity.preparing");
    if (running && activity.state != ActivityState::Preparing) {
      activity.state = ActivityState::Working;
    }
    activity.canReview = ready;
    Report report;
    if (!name.empty()) {
      report.add(name, activity.summary);
    }
    report.publish(activity, details);
  }
  // Duration string for remaining/elapsed time: days and hours past 24h, hours and minutes past 1h.
  std::string timeText(std::uint64_t seconds) {
    if (seconds >= 86400) {
      return i18n::tr(
          "app.job-activity.days-hours", "days", seconds / 86400, "hours",
          std::format("{:02}", (seconds % 86400) / 3600)
      );
    }
    if (seconds >= 3600) {
      return i18n::tr(
          "app.job-activity.hours-minutes", "hours", seconds / 3600, "minutes",
          std::format("{:02}", (seconds % 3600) / 60)
      );
    }
    if (seconds >= 60) {
      return i18n::tr(
          "app.job-activity.minutes-seconds", "minutes", seconds / 60, "seconds", std::format("{:02}", seconds % 60)
      );
    }
    return i18n::tr("app.job-activity.seconds", "seconds", seconds);
  }
  // Splits a GLib formatted size ("5.9\u00a0GiB") into value and unit suffix for compact ratios.
  std::pair<std::string_view, std::string_view> splitSizeUnit(std::string_view formatted) {
    constexpr std::string_view kNbsp = "\u00a0";
    if (const auto pos = formatted.rfind(kNbsp); pos != std::string_view::npos) {
      return {formatted.substr(0, pos), formatted.substr(pos)};
    }
    if (const auto pos = formatted.rfind(' '); pos != std::string_view::npos) {
      return {formatted.substr(0, pos), formatted.substr(pos)};
    }
    return {formatted, {}};
  }
  // Compact byte ratio for the inline row ("5.9 / 12.3 GiB", or "48.2 GiB / 1.4 TiB+").
  std::string compactBytesText(std::uint64_t done, const std::optional<std::uint64_t>& total, bool partial) {
    const std::string doneText = sizeText(done);
    if (!total || !*total) {
      return i18n::tr("app.job-activity.size-transferred", "size", doneText);
    }
    const std::string totalText = sizeText(*total);
    const auto [doneVal, doneUnit] = splitSizeUnit(doneText);
    const auto [totalVal, totalUnit] = splitSizeUnit(totalText);
    const char* suffix = partial ? "+" : "";
    if (!doneUnit.empty() && doneUnit == totalUnit) {
      return std::format("{} / {}{}{}", doneVal, totalVal, totalUnit, suffix);
    }
    return std::format("{} / {}{}", doneText, totalText, suffix);
  }
  std::string compactBytesText(const luciole::TransferProgress& measured) {
    return compactBytesText(measured.bytes, measured.bytesTotal, measured.partial);
  }
  // Compact file count for the inline row; hides noisy "0/1 files" on single-file transfers.
  std::string compactFilesText(const luciole::TransferProgress& measured) {
    if (!measured.filesTotal || !*measured.filesTotal) {
      return {};
    }
    if (*measured.filesTotal == 1 && !measured.partial && measured.total <= 1) {
      return {};
    }
    if (measured.estimating) {
      return i18n::trp("app.job-activity.count-files-estimate", static_cast<long>(*measured.filesTotal));
    }
    return i18n::trp(
        "app.job-activity.done-count-files", static_cast<long>(*measured.filesTotal), "done",
        measured.files.value_or(0), "plus", measured.partial ? "+" : ""
    );
  }
  struct ProgressFraction {
    float value = 0.0F;
    bool complete = false;
  };
  // Determinate progress fraction for a measured transfer; drops the fraction once work surpasses a
  // bounded partial lower bound so the bar turns indeterminate instead of claiming 100%.
  std::optional<ProgressFraction> transferFraction(const luciole::TransferProgress& measured) {
    if (!measured.estimating && measured.bytesTotal && *measured.bytesTotal) {
      if (measured.partial && measured.bytes >= *measured.bytesTotal) {
        return {};
      }
      const double ratio = static_cast<double>(measured.bytes) / static_cast<double>(*measured.bytesTotal);
      return ProgressFraction{
          .value = std::clamp(static_cast<float>(ratio), 0.0F, 1.0F), .complete = measured.bytes >= *measured.bytesTotal
      };
    }
    // Zero-payload transfers (empty regular files or symlink-only folders) progress by measured files.
    if (!measured.estimating && measured.filesTotal && *measured.filesTotal) {
      const auto done = measured.files.value_or(0);
      if (measured.partial && done >= *measured.filesTotal) {
        return {};
      }
      const float ratio = static_cast<float>(done) / static_cast<float>(*measured.filesTotal);
      return ProgressFraction{.value = std::clamp(ratio, 0.0F, 1.0F), .complete = done >= *measured.filesTotal};
    }
    if (!measured.estimating && measured.completed && measured.total) {
      const float ratio = static_cast<float>(measured.completed) / static_cast<float>(measured.total);
      return ProgressFraction{.value = std::clamp(ratio, 0.0F, 1.0F), .complete = measured.completed >= measured.total};
    }
    return {};
  }
  // What the size scan has found so far, for the details dialog.
  std::string measuringText(const luciole::TransferProgress& measured) {
    return measured.bytesTotal && *measured.bytesTotal
        ? i18n::tr("app.job-activity.at-least-size-so-far", "size", sizeText(*measured.bytesTotal))
        : i18n::tr("app.job-activity.size-transferred-so-far", "size", sizeText(measured.bytes));
  }
  // Bytes moved, against the measured total when there is one.
  std::string transferredText(const luciole::TransferProgress& measured) {
    if (!measured.bytesTotal || !*measured.bytesTotal) {
      return sizeText(measured.bytes);
    }
    return i18n::tr(
        measured.partial ? "app.job-activity.done-of-at-least-total" : "app.job-activity.done-of-total", "done",
        sizeText(measured.bytes), "total", sizeText(*measured.bytesTotal)
    );
  }
  // Files landed against the measured count; empty when nothing was counted.
  std::string filesText(const luciole::TransferProgress& measured) {
    if (!measured.filesTotal || !*measured.filesTotal) {
      return {};
    }
    return i18n::trp(
        "app.job-activity.done-of-count-files", static_cast<long>(*measured.filesTotal), "done",
        measured.files.value_or(0), "plus", measured.partial ? "+" : ""
    );
  }
  // Time left at the smoothed ETA speed (falling back to live speed); empty without total and rate.
  std::string remainingText(const luciole::TransferProgress& measured) {
    const auto rate = measured.etaBytesPerSecond.value_or(measured.bytesPerSecond.value_or(0));
    if (!measured.bytesTotal || rate == 0 || *measured.bytesTotal <= measured.bytes) {
      return {};
    }
    const auto left = (*measured.bytesTotal - measured.bytes) / rate;
    // A lower-bound total makes the estimate optimistic, so it says so.
    return left ? std::string(measured.partial ? "~" : "") + timeText(left)
                : i18n::tr("app.job-activity.less-than-one-second");
  }
} // namespace

void applyTransferMeters(const luciole::TransferProgress& measured, luciole::JobActivity& activity, bool paused) {
  activity.progress.reset();
  activity.progressText.clear();
  activity.progressPending = measured.estimating;
  activity.statusRight.clear();
  activity.detailLeft.clear();
  activity.detailRight.clear();
  activity.currentItem.clear();
  if (const auto fraction = transferFraction(measured)) {
    activity.progress = fraction->value;
    activity.progressText = percentText(fraction->value, fraction->complete);
  } else if (measured.estimating) {
    activity.progressText = "…";
  }
  if (measured.estimating) {
    activity.statusRight = paused ? i18n::tr("app.job-activity.paused") : i18n::tr("app.job-activity.measuring-size");
    std::string found;
    if (measured.bytesTotal && *measured.bytesTotal) {
      found = i18n::tr("app.job-activity.size-found", "size", sizeText(*measured.bytesTotal));
    } else if (measured.bytes) {
      found = i18n::tr("app.job-activity.size-transferred", "size", sizeText(measured.bytes));
    }
    if (const auto files = compactFilesText(measured); !files.empty()) {
      if (!found.empty()) {
        found += " · ";
      }
      found += files;
    }
    activity.detailLeft = std::move(found);
  } else {
    // A paused job has no speed or time left, so "Paused" takes the speed's place.
    if (paused) {
      activity.statusRight = i18n::tr("app.job-activity.paused");
    } else if (measured.bytesPerSecond && *measured.bytesPerSecond) {
      activity.statusRight = sizeText(*measured.bytesPerSecond) + "/s";
    }
    std::string left = compactBytesText(measured);
    if (const auto files = compactFilesText(measured); !files.empty()) {
      left += " · " + files;
    } else if (!(measured.bytesTotal && *measured.bytesTotal) && measured.total) {
      left += " · "
          + i18n::trp(
                  "app.job-activity.done-of-count-items", static_cast<long>(measured.total), "done", measured.completed
          );
    }
    activity.detailLeft = std::move(left);
    if (const auto eta = paused ? std::string() : remainingText(measured); !eta.empty()) {
      activity.detailRight = i18n::tr("app.job-activity.time-left", "time", eta);
    }
  }
  if (!measured.current.empty()) {
    activity.currentItem = measured.current;
  }
}

namespace {
  // One measured field per line, labels padded to a column, for the details dialog.
  void addField(std::string& text, const std::string& label, const std::string& value) {
    if (value.empty()) {
      return;
    }
    if (!text.empty()) {
      text += '\n';
    }
    text += std::format("{:<13}{}", label, value);
  }
  // Everything the transfer measured, including the elapsed time of a finished attempt.
  std::string infoText(
      const luciole::TransferProgress& measured, bool done, std::optional<std::chrono::milliseconds> elapsed,
      bool activeMeters
  ) {
    std::string text;
    addField(
        text, measured.estimating ? i18n::tr("app.job-activity.measuring") : i18n::tr("app.job-activity.transferred"),
        measured.estimating ? measuringText(measured) : transferredText(measured)
    );
    if (done || activeMeters) {
      const std::optional<std::uint64_t> speed = done && elapsed && elapsed->count() > 0 && measured.bytes
          ? std::optional<std::uint64_t>(measured.bytes * 1000U / static_cast<std::uint64_t>(elapsed->count()))
          : measured.bytesPerSecond;
      if (speed && *speed) {
        addField(text, i18n::tr("app.job-activity.speed"), sizeText(*speed) + "/s");
      }
    }
    addField(text, i18n::tr("app.job-activity.files"), filesText(measured));
    if (measured.total) {
      // Selected sources, so a folder is one item until it finishes; the file count is the live one.
      addField(
          text, i18n::tr("app.job-activity.source-items"),
          i18n::tr("app.job-activity.done-of-total", "done", measured.completed, "total", measured.total)
      );
    }
    if (done) {
      if (elapsed) {
        addField(
            text, i18n::tr("app.job-activity.elapsed"), timeText(static_cast<std::uint64_t>(elapsed->count() / 1000))
        );
      }
    } else if (activeMeters) {
      addField(text, i18n::tr("app.job-activity.remaining"), remainingText(measured));
    }
    if (!measured.current.empty()) {
      addField(text, i18n::tr("app.job-activity.current"), measured.current);
    }
    return text;
  }
  std::string replayTitle(HistoryReplay replay, const std::string& title) {
    return replay == HistoryReplay::Undo ? i18n::tr("app.job-activity.undo-title", "title", title)
                                         : i18n::tr("app.job-activity.redo-title", "title", title);
  }
  void transfer(const OperationJob& job, JobActivity& activity, bool details) {
    const auto& service = job.service<luciole::TransferService>();
    activity.title = service.action() == luciole::TransferAction::Copy ? i18n::tr("app.job-activity.copy-files")
        : service.action() == luciole::TransferAction::Move            ? i18n::tr("app.job-activity.move-files")
                                                                       : i18n::tr("app.job-activity.create-links");
    if (job.historyReplay() != HistoryReplay::None) {
      activity.title = replayTitle(job.historyReplay(), activity.title);
    }
    const auto measured = service.progress();
    if (job.running()) {
      const bool flushing = service.flushPhase() != luciole::TransferFlush::None;
      const bool waiting = job.conflict().has_value();
      // A parked job has no live speed or time left, so the dialog leaves them out as the row does.
      activity.info = infoText(measured, false, {}, !flushing && !waiting && !service.paused());
      if (flushing) {
        activity.state = ActivityState::Working;
        activity.summary = i18n::tr("app.job-activity.writing-to-device");
        activity.statusRight = activity.summary;
        activity.writingToDevice = true;
        if (measured.bytes) {
          activity.detailLeft = i18n::tr("app.job-activity.size-transferred", "size", sizeText(measured.bytes));
        }
        return;
      }
      activity.canPause = service.canPause();
      activity.paused = service.paused();
      activity.state = activity.paused
          ? ActivityState::Paused
          : (measured.bytes || measured.completed ? ActivityState::Working : ActivityState::Preparing);
      activity.summary = (activity.paused ? i18n::tr("app.job-activity.paused") + " · " : std::string())
          + i18n::trp("app.job-activity.size-transferred-done-of-count", static_cast<long>(measured.total), "size",
                      sizeText(measured.bytes), "done", measured.completed);
      applyTransferMeters(measured, activity, activity.paused);
    } else {
      activity.info = infoText(measured, true, service.elapsed(), false);
      // Details hide on a clean success, so the row carries the time it took; history-loaded jobs have none.
      std::string duration;
      if (const auto elapsed = service.elapsed()) {
        const auto seconds = static_cast<std::uint64_t>(elapsed->count() / 1000);
        duration = seconds ? timeText(seconds) : i18n::tr("app.job-activity.less-than-one-second");
      }
      transferResults(activity, service.results(), details, {}, duration);
      activity.canRetry = service.retryable() > 0;
      if (details && !service.report().empty()) {
        activity.report = std::make_shared<const std::string>(bounded(service.report()));
      }
    }
  }
  void archive(const OperationJob& job, JobActivity& activity, bool details) {
    const auto& service = job.service<luciole::ArchiveService>();
    activity.title = service.archiveCount() ? i18n::tr("app.job-activity.extract-archives")
                                            : i18n::tr("app.job-activity.archive-operation");
    if (job.running()) {
      const auto phase = service.phase();
      std::string phaseLabel;
      switch (phase) {
      case luciole::ArchivePhase::Reading:
        phaseLabel = i18n::tr("app.job-activity.reading-archive");
        break;
      case luciole::ArchivePhase::Compressing:
        phaseLabel = i18n::tr("app.job-activity.compressing");
        break;
      case luciole::ArchivePhase::Extracting:
        phaseLabel = i18n::tr("app.job-activity.extracting");
        break;
      case luciole::ArchivePhase::Transferring:
        phaseLabel = service.flushPhase() == luciole::TransferFlush::None
            ? i18n::tr("app.job-activity.publishing-output")
            : i18n::tr("app.job-activity.writing-to-device");
        break;
      case luciole::ArchivePhase::Cleaning:
        phaseLabel = i18n::tr("app.job-activity.cleaning-up");
        break;
      case luciole::ArchivePhase::WaitingPassword:
        phaseLabel = i18n::tr("app.job-activity.waiting-for-password");
        activity.canReview = true;
        break;
      case luciole::ArchivePhase::Idle:
        phaseLabel = i18n::tr("app.job-activity.preparing");
        break;
      }
      activity.summary = phaseLabel;
      activity.summary += " · "
          + i18n::trp("app.job-activity.count-entries-size-processed", static_cast<long>(service.items()), "size",
                      sizeText(service.bytes()));
      if (service.archiveCount()) {
        const auto count = static_cast<long>(service.archiveCount());
        activity.summary = service.currentArchive()
            ? i18n::trp(
                  "app.job-activity.done-of-count-archives-name", count, "done", service.completedArchives(), "name",
                  itemName(*service.currentArchive()), "summary", activity.summary
              )
            : i18n::trp(
                  "app.job-activity.done-of-count-archives", count, "done", service.completedArchives(), "summary",
                  activity.summary
              );
        const float ratio = std::clamp(
            static_cast<float>(service.completedArchives()) / static_cast<float>(service.archiveCount()), 0.0F, 1.0F
        );
        activity.progress = ratio;
        activity.progressText = percentText(ratio, service.completedArchives() >= service.archiveCount());
      } else if (phase == luciole::ArchivePhase::Extracting || phase == luciole::ArchivePhase::Compressing) {
        const auto totalBytes = service.totalBytes();
        const auto totalItems = service.totalItems();
        if (totalBytes || totalItems) {
          activity.statusRight = phaseLabel;
          // One sample, so the surpassed check, text and fraction agree while the worker keeps counting.
          const auto bytes = service.bytes();
          const bool surpassed = totalBytes && bytes > totalBytes;
          std::string left = totalBytes && !surpassed
              ? compactBytesText(bytes, totalBytes, false)
              : i18n::tr("app.job-activity.size-transferred", "size", sizeText(bytes));
          if (totalItems) {
            const auto done = std::min(
                phase == luciole::ArchivePhase::Compressing ? service.items() : service.completedItems(), totalItems
            );
            left +=
                " · " + i18n::trp("app.job-activity.done-of-count-items", static_cast<long>(totalItems), "done", done);
          }
          activity.detailLeft = std::move(left);
          if (totalBytes && !surpassed) {
            const float ratio = std::clamp(static_cast<float>(bytes) / static_cast<float>(totalBytes), 0.0F, 1.0F);
            activity.progress = ratio;
            activity.progressText = percentText(ratio, bytes >= totalBytes);
          }
        }
      }
      activity.state = activity.canReview ? ActivityState::Waiting : ActivityState::Working;
    } else if (!service.results().empty()) {
      transferResults(
          activity, service.results(), details,
          service.archiveCount() ? i18n::tr("app.job-activity.extracted") : std::string()
      );
    } else {
      simple(activity, false, false, !service.error(), false, service.error(), details);
    }
    if (service.error()) {
      const bool hasResults = !service.results().empty();
      if (!hasResults || !activity.failed()) {
        activity.state = service.error()->kind == luciole::FileErrorKind::Cancelled ? ActivityState::Cancelled
                                                                                    : ActivityState::Failed;
      }
      activity.summary = (hasResults ? activity.summary + " · " : "") + service.error()->message;
      if (details) {
        activity.report = std::make_shared<const std::string>(
            bounded((activity.report ? *activity.report + "\n" : "") + service.error()->message)
        );
      }
    }
  }
  void single(const OperationJob& job, JobActivity& activity, bool details) {
    if (job.kind() == JobKind::Rename) {
      const auto& service = job.service<luciole::RenameService>();
      const auto& snapshot = service.snapshot();
      activity.title = job.historyReplay() == HistoryReplay::Undo ? i18n::tr("app.job-activity.undo-rename")
          : job.historyReplay() == HistoryReplay::Redo            ? i18n::tr("app.job-activity.redo-rename")
                                                                  : i18n::tr("app.job-activity.rename-item");
      simple(
          activity, job.running(), service.canRename(), snapshot.status == luciole::RenameStatus::Succeeded,
          snapshot.status == luciole::RenameStatus::Cancelled, snapshot.error, details,
          snapshot.source ? itemName(*snapshot.source) : ""
      );
      if (snapshot.status == luciole::RenameStatus::Renaming) {
        activity.state = ActivityState::Working;
        activity.summary = i18n::tr("common.renaming");
      }
    } else {
      const auto& service = job.service<luciole::CreateService>();
      const auto& snapshot = service.snapshot();
      activity.title = snapshot.kind == luciole::CreateKind::Folder ? i18n::tr("app.job-activity.create-folder")
          : snapshot.kind == luciole::CreateKind::EmptyFile         ? i18n::tr("app.job-activity.create-file")
          : snapshot.kind == luciole::CreateKind::Document          ? i18n::tr("app.job-activity.create-document")
          : snapshot.kind == luciole::CreateKind::Image             ? i18n::tr("app.job-activity.save-image")
                                                                    : i18n::tr("app.job-activity.create-link");
      if (job.historyReplay() != HistoryReplay::None) {
        activity.title = replayTitle(job.historyReplay(), activity.title);
      }
      simple(
          activity, job.running(), service.canCreate(), snapshot.status == luciole::CreateStatus::Succeeded,
          snapshot.status == luciole::CreateStatus::Cancelled, snapshot.error, details,
          snapshot.destination ? itemName(*snapshot.destination) : ""
      );
      if (snapshot.status == luciole::CreateStatus::Creating) {
        activity.state = ActivityState::Working;
        activity.summary = job.historyReplay() == HistoryReplay::Undo ? i18n::tr("app.job-activity.undoing-creation")
                                                                      : i18n::tr("common.creating");
      }
      if (snapshot.status == luciole::CreateStatus::Partial) {
        activity.state = ActivityState::Partial;
      }
    }
  }
  void trash(const OperationJob& job, JobActivity& activity, bool details) {
    Counts counts;
    Report report;
    if (job.kind() == JobKind::Trash) {
      const auto& service = job.service<luciole::TrashService>();
      const auto& snapshot = service.snapshot();
      activity.title = i18n::tr("app.job-activity.move-to-trash");
      if (job.historyReplay() != HistoryReplay::None) {
        activity.title = replayTitle(job.historyReplay(), activity.title);
      }
      simple(
          activity, job.running(), service.canTrash(), snapshot.status == luciole::TrashStatus::Finished,
          snapshot.status == luciole::TrashStatus::Cancelled, snapshot.error, false
      );
      if (job.running()
          && (snapshot.status == luciole::TrashStatus::Trashing
              || snapshot.status == luciole::TrashStatus::Restoring)) {
        progress(activity, service.completed(), snapshot.results.size());
      }
      if (!job.running()) {
        for (const auto& result : snapshot.results) {
          if (result.outcome == luciole::TrashOutcome::Trashed || result.outcome == luciole::TrashOutcome::Restored) {
            ++counts.done;
          } else if (result.outcome == luciole::TrashOutcome::Failed) {
            ++counts.failed;
          } else {
            ++counts.cancelled;
          }
          if (details) {
            report.add(
                itemName(result.source),
                result.outcome == luciole::TrashOutcome::Trashed        ? i18n::tr("app.job-activity.trashed")
                    : result.outcome == luciole::TrashOutcome::Restored ? i18n::tr("app.job-activity.restored")
                    : job.historyReplay() == HistoryReplay::Undo        ? i18n::tr("app.job-activity.not-restored")
                                                                        : i18n::tr("app.job-activity.not-trashed"),
                result.error
            );
          }
        }
      }
      if (snapshot.status == luciole::TrashStatus::Finished) {
        counts.finish(activity);
      }
    } else {
      const auto& service = job.service<luciole::EmptyTrashService>();
      const auto& snapshot = service.snapshot();
      activity.title = snapshot.outsideTrash ? i18n::tr("app.job-activity.delete-permanently")
          : snapshot.selection               ? i18n::tr("app.job-activity.delete-from-trash")
                                             : i18n::tr("app.job-activity.empty-trash");
      simple(
          activity, job.running(), service.canEmpty(), snapshot.status == luciole::EmptyTrashStatus::Finished,
          snapshot.status == luciole::EmptyTrashStatus::Cancelled, snapshot.error, false
      );
      if (job.running() && snapshot.status == luciole::EmptyTrashStatus::Emptying) {
        progress(activity, service.completed(), snapshot.results.size());
      }
      if (!job.running()) {
        for (const auto& result : snapshot.results) {
          if (result.outcome == luciole::EmptyTrashOutcome::Deleted) {
            ++counts.done;
          } else if (result.outcome == luciole::EmptyTrashOutcome::Skipped) {
            ++counts.skipped;
          } else if (result.outcome == luciole::EmptyTrashOutcome::Cancelled) {
            ++counts.cancelled;
          } else {
            ++counts.failed;
            counts.partial |= result.outcome == luciole::EmptyTrashOutcome::Unconfirmed;
          }
          if (details) {
            report.add(
                result.displayName,
                result.outcome == luciole::EmptyTrashOutcome::Deleted ? i18n::tr("app.job-activity.deleted")
                    : result.outcome == luciole::EmptyTrashOutcome::Unconfirmed
                    ? i18n::tr("app.job-activity.deletion-unconfirmed")
                    : i18n::tr("app.job-activity.not-deleted"),
                result.error
            );
          }
        }
      }
      if (snapshot.status == luciole::EmptyTrashStatus::Finished) {
        counts.finish(activity);
      }
    }
    report.publish(activity, details);
  }
  void restore(const OperationJob& job, JobActivity& activity, bool details) {
    const auto& service = job.service<luciole::RestoreService>();
    activity.title = service.moving() ? i18n::tr("app.job-activity.move-out-of-trash")
                                      : i18n::tr("app.job-activity.restore-from-trash");
    if (job.running()) {
      activity.state = ActivityState::Working;
      progress(activity, service.completed(), service.total());
      return;
    }
    Counts counts;
    Report report;
    for (const auto& result : service.results()) {
      if (result.outcome == luciole::RestoreOutcome::Restored) {
        ++counts.done;
      } else if (result.outcome == luciole::RestoreOutcome::Skipped) {
        ++counts.skipped;
      } else if (result.outcome == luciole::RestoreOutcome::Cancelled) {
        ++counts.cancelled;
      } else {
        ++counts.failed;
        counts.partial |= result.outcome == luciole::RestoreOutcome::Unconfirmed;
      }
      if (details) {
        report.add(
            result.displayName,
            result.outcome == luciole::RestoreOutcome::Restored
                ? (service.moving() ? i18n::tr("app.job-activity.moved") : i18n::tr("app.job-activity.restored"))
                : result.outcome == luciole::RestoreOutcome::Unconfirmed
                ? (service.moving() ? i18n::tr("app.job-activity.move-unconfirmed")
                                    : i18n::tr("app.job-activity.restoration-unconfirmed"))
                : (service.moving() ? i18n::tr("app.job-activity.not-moved")
                                    : i18n::tr("app.job-activity.not-restored")),
            result.error
        );
      }
    }
    counts.finish(activity);
    report.publish(activity, details);
  }
  void editing(const OperationJob& job, JobActivity& activity, bool details) {
    activity.state = ActivityState::Working;
    if (job.kind() == JobKind::BatchRename) {
      const auto& service = job.service<luciole::BatchRenameService>();
      const auto& snapshot = service.snapshot();
      activity.title = job.historyReplay() == HistoryReplay::Undo ? i18n::tr("app.job-activity.undo-batch-rename")
          : job.historyReplay() == HistoryReplay::Redo            ? i18n::tr("app.job-activity.redo-batch-rename")
                                                                  : i18n::tr("app.job-activity.batch-rename");
      if (job.running()) {
        if (service.applying()) {
          progress(activity, service.completed(), snapshot.rows ? snapshot.rows->size() : 0);
        } else {
          activity.state = ActivityState::Preparing;
          activity.summary = i18n::tr("app.job-activity.checking-rename-preview");
        }
      } else {
        simple(
            activity, false, snapshot.phase == luciole::BatchRenamePhase::Ready,
            snapshot.phase == luciole::BatchRenamePhase::Finished,
            snapshot.phase == luciole::BatchRenamePhase::Cancelled, snapshot.error, details
        );
        if (snapshot.results) {
          Counts counts;
          for (const auto& result : *snapshot.results) {
            if (result.outcome == luciole::BatchRenameOutcome::Renamed
                || result.outcome == luciole::BatchRenameOutcome::Unchanged) {
              ++counts.done;
            } else if (result.outcome == luciole::BatchRenameOutcome::Cancelled) {
              ++counts.cancelled;
            } else {
              ++counts.failed;
              counts.partial |= result.outcome != luciole::BatchRenameOutcome::Failed;
            }
          }
          counts.finish(activity);
        }
      }
      if (details && !snapshot.report.empty()) {
        activity.report = std::make_shared<const std::string>(bounded(snapshot.report));
      }
    } else {
      const auto& service = job.service<luciole::PermissionService>();
      const auto& snapshot = service.snapshot();
      activity.title = i18n::tr("app.job-activity.change-permissions");
      activity.finished = !job.running();
      if (job.running()) {
        if (service.collecting()) {
          activity.summary = i18n::tr("app.job-activity.collecting-targets");
        } else {
          progress(activity, service.completed(), service.total());
        }
      } else {
        activity.state = snapshot.failed() ? (snapshot.applied ? ActivityState::Partial : ActivityState::Failed)
            : snapshot.cancelRequested     ? ActivityState::Cancelled
                                           : ActivityState::Succeeded;
        activity.summary =
            snapshot.message.empty() ? i18n::tr("app.job-activity.permissions-updated") : snapshot.message;
        if (snapshot.error) {
          activity.summary = snapshot.error->message;
        }
      }
      if (details) {
        activity.report =
            std::make_shared<const std::string>(bounded(snapshot.report.empty() ? activity.summary : snapshot.report));
      }
    }
  }
} // namespace

std::optional<luciole::JobActivity> jobActivity(const OperationJob& job, bool details) {
  if (!job.ran() || (job.kind() == JobKind::Permission && !job.activityStarted())) {
    return {};
  }
  luciole::JobActivity activity;
  activity.id = job.id();
  activity.canCancel = job.cancellable();
  switch (job.kind()) {
  case JobKind::Transfer:
    transfer(job, activity, details);
    break;
  case JobKind::Archive:
    archive(job, activity, details);
    break;
  case JobKind::Rename:
  case JobKind::Create:
    single(job, activity, details);
    break;
  case JobKind::Trash:
  case JobKind::EmptyTrash:
    trash(job, activity, details);
    break;
  case JobKind::Restore:
    restore(job, activity, details);
    break;
  case JobKind::BatchRename:
  case JobKind::Permission:
    editing(job, activity, details);
    break;
  }
  if (job.conflict()) {
    activity.state = luciole::ActivityState::Waiting;
    activity.summary = i18n::tr("app.job-activity.waiting-for-conflict-decision");
    activity.progressText.clear();
    activity.statusRight.clear();
    activity.detailLeft.clear();
    activity.detailRight.clear();
    activity.currentItem.clear();
    activity.progress.reset();
    activity.progressPending = false;
    activity.canReview = true;
  }
  if (activity.finished && !job.activityStarted() && !activity.failed() && job.kind() != JobKind::Archive) {
    return {};
  }
  if (details && !activity.report) {
    Report{}.publish(activity, true);
  }
  activity.title = bounded(activity.title);
  activity.summary = bounded(activity.summary);
  activity.statusRight = bounded(activity.statusRight);
  activity.detailLeft = bounded(activity.detailLeft);
  activity.detailRight = bounded(activity.detailRight);
  activity.currentItem = bounded(activity.currentItem);
  return activity;
}
