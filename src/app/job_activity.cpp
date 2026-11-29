#include "app/job_activity.h"

#include "app/operation_hub.h"
#include "fs/filename.h"
#include "fs/gio_ptr.h"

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
    constexpr std::string_view suffix = "\nReport truncated.\n";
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
  std::string itemName(const luciole::Location& location) { return location.displayName().value_or("Item"); }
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
            activity.title + "\n" + activity.summary + "\n\n" + text + (rows > 2048 ? "\nItem list truncated.\n" : "")
        ));
      }
    }
  };
  struct Counts {
    std::size_t done = 0, failed = 0, cancelled = 0, skipped = 0;
    bool partial = false;
    void finish(JobActivity& activity) const {
      activity.finished = true;
      activity.state = failed || partial ? (done || partial ? ActivityState::Partial : ActivityState::Failed)
          : cancelled                    ? ActivityState::Cancelled
                                         : ActivityState::Succeeded;
      activity.summary = std::format("{} completed", done);
      if (failed) {
        activity.summary += std::format(" · {} failed", failed);
      }
      if (skipped) {
        activity.summary += std::format(" · {} skipped", skipped);
      }
      if (cancelled) {
        activity.summary += std::format(" · {} cancelled", cancelled);
      }
      if (partial) {
        activity.summary += " · Incomplete changes";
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
    activity.summary = total ? std::format("{} of {} items", done, total) : std::format("{} items", done);
    if (total) {
      const float ratio = std::clamp(static_cast<float>(done) / static_cast<float>(total), 0.0F, 1.0F);
      activity.progress = ratio;
      activity.progressText = percentText(ratio, done >= total);
    }
  }
  void transferResults(
      JobActivity& activity, const std::vector<luciole::TransferResult>& results, bool details,
      std::string_view completedLabel = {}
  ) {
    constexpr std::array names{"Moved", "Copied", "Skipped", "Failed", "Cancelled", "Partial", "Linked", "Deleted"};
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
              ? completedLabel
              : std::string_view(names.at(static_cast<std::size_t>(item.outcome)));
          report.add(itemName(item.source), std::string(label), item.error);
          for (const auto& child : item.children) {
            self(self, child, depth + 1);
          }
        };
        append(append, result, 0);
      }
    }
    counts.finish(activity);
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
        : cancelled          ? "Cancelled"
        : succeeded          ? "Completed"
        : ready              ? "Waiting for confirmation"
                             : "Preparing…";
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
      return std::format("{}d {:02}h", seconds / 86400, (seconds % 86400) / 3600);
    }
    if (seconds >= 3600) {
      return std::format("{}h {:02}m", seconds / 3600, (seconds % 3600) / 60);
    }
    if (seconds >= 60) {
      return std::format("{}m {:02}s", seconds / 60, seconds % 60);
    }
    return std::format("{}s", seconds);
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
  std::string compactBytesText(const luciole::TransferProgress& measured) {
    const std::string done = sizeText(measured.bytes);
    if (!measured.bytesTotal || !*measured.bytesTotal) {
      return done + " transferred";
    }
    const std::string total = sizeText(*measured.bytesTotal);
    const auto [doneVal, doneUnit] = splitSizeUnit(done);
    const auto [totalVal, totalUnit] = splitSizeUnit(total);
    const char* plus = measured.partial ? "+" : "";
    if (!doneUnit.empty() && doneUnit == totalUnit) {
      return std::format("{} / {}{}{}", doneVal, totalVal, totalUnit, plus);
    }
    return std::format("{} / {}{}", done, total, plus);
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
      return std::format("{}+ files", *measured.filesTotal);
    }
    return std::format("{}/{}{} files", measured.files.value_or(0), *measured.filesTotal, measured.partial ? "+" : "");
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
        ? std::format("at least {} so far", sizeText(*measured.bytesTotal))
        : std::format("{} transferred so far", sizeText(measured.bytes));
  }
  // Bytes moved, against the measured total when there is one.
  std::string transferredText(const luciole::TransferProgress& measured) {
    if (!measured.bytesTotal || !*measured.bytesTotal) {
      return sizeText(measured.bytes);
    }
    return std::format(
        "{} of {}{}", sizeText(measured.bytes), measured.partial ? "at least " : "", sizeText(*measured.bytesTotal)
    );
  }
  // Files landed against the measured count; empty when nothing was counted.
  std::string filesText(const luciole::TransferProgress& measured) {
    if (!measured.filesTotal || !*measured.filesTotal) {
      return {};
    }
    return std::format(
        "{} of {}{} files", measured.files.value_or(0), *measured.filesTotal, measured.partial ? "+" : ""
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
    return left ? std::string(measured.partial ? "~" : "") + timeText(left) : std::string("<1s");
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
    activity.statusRight = paused ? "Paused" : "Measuring size…";
    std::string found;
    if (measured.bytesTotal && *measured.bytesTotal) {
      found = sizeText(*measured.bytesTotal) + "+ found";
    } else if (measured.bytes) {
      found = sizeText(measured.bytes) + " transferred";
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
      activity.statusRight = "Paused";
    } else if (measured.bytesPerSecond && *measured.bytesPerSecond) {
      activity.statusRight = sizeText(*measured.bytesPerSecond) + "/s";
    }
    std::string left = compactBytesText(measured);
    if (const auto files = compactFilesText(measured); !files.empty()) {
      left += " · " + files;
    } else if (!(measured.bytesTotal && *measured.bytesTotal) && measured.total) {
      left += std::format(" · {} of {} items", measured.completed, measured.total);
    }
    activity.detailLeft = std::move(left);
    if (const auto eta = paused ? std::string() : remainingText(measured); !eta.empty()) {
      activity.detailRight = eta + " left";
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
        text, measured.estimating ? "Measuring" : "Transferred",
        measured.estimating ? measuringText(measured) : transferredText(measured)
    );
    if (done || activeMeters) {
      const std::optional<std::uint64_t> speed = done && elapsed && elapsed->count() > 0 && measured.bytes
          ? std::optional<std::uint64_t>(measured.bytes * 1000U / static_cast<std::uint64_t>(elapsed->count()))
          : measured.bytesPerSecond;
      if (speed && *speed) {
        addField(text, "Speed", sizeText(*speed) + "/s");
      }
    }
    addField(text, "Files", filesText(measured));
    if (measured.total) {
      // Selected sources, so a folder is one item until it finishes; the file count is the live one.
      addField(text, "Source items", std::format("{} of {}", measured.completed, measured.total));
    }
    if (done) {
      if (elapsed) {
        addField(text, "Elapsed", timeText(static_cast<std::uint64_t>(elapsed->count() / 1000)));
      }
    } else if (activeMeters) {
      addField(text, "Remaining", remainingText(measured));
    }
    if (!measured.current.empty()) {
      addField(text, "Current", measured.current);
    }
    return text;
  }
  void transfer(const OperationJob& job, JobActivity& activity, bool details) {
    const auto& service = job.service<luciole::TransferService>();
    activity.title = service.action() == luciole::TransferAction::Copy ? "Copy files"
        : service.action() == luciole::TransferAction::Move            ? "Move files"
                                                                       : "Create links";
    if (job.historyReplay() != HistoryReplay::None) {
      activity.title = (job.historyReplay() == HistoryReplay::Undo ? "Undo: " : "Redo: ") + activity.title;
    }
    const auto measured = service.progress();
    if (job.running()) {
      const bool flushing = service.flushPhase() != luciole::TransferFlush::None;
      const bool waiting = job.conflict().has_value();
      // A parked job has no live speed or time left, so the dialog leaves them out as the row does.
      activity.info = infoText(measured, false, {}, !flushing && !waiting && !service.paused());
      if (flushing) {
        activity.state = ActivityState::Working;
        activity.summary = "Writing to device…";
        activity.statusRight = "Writing to device…";
        activity.writingToDevice = true;
        if (measured.bytes) {
          activity.detailLeft = sizeText(measured.bytes) + " transferred";
        }
        return;
      }
      activity.canPause = service.canPause();
      activity.paused = service.paused();
      activity.state = activity.paused
          ? ActivityState::Paused
          : (measured.bytes || measured.completed ? ActivityState::Working : ActivityState::Preparing);
      activity.summary = (activity.paused ? "Paused · " : "")
          + std::format("{} transferred · {} of {} source items", sizeText(measured.bytes), measured.completed,
                        measured.total);
      applyTransferMeters(measured, activity, activity.paused);
    } else {
      activity.info = infoText(measured, true, service.elapsed(), false);
      transferResults(activity, service.results(), details);
      activity.canRetry = service.retryable() > 0;
      if (details && !service.report().empty()) {
        activity.report = std::make_shared<const std::string>(bounded(service.report()));
      }
    }
  }
  void archive(const OperationJob& job, JobActivity& activity, bool details) {
    const auto& service = job.service<luciole::ArchiveService>();
    activity.title = service.archiveCount() ? "Extract archives" : "Archive operation";
    if (job.running()) {
      switch (service.phase()) {
      case luciole::ArchivePhase::Reading:
        activity.summary = "Reading archive…";
        break;
      case luciole::ArchivePhase::Compressing:
        activity.summary = "Compressing…";
        break;
      case luciole::ArchivePhase::Extracting:
        activity.summary = "Extracting…";
        break;
      case luciole::ArchivePhase::Transferring:
        activity.summary =
            service.flushPhase() == luciole::TransferFlush::None ? "Publishing output…" : "Writing to device…";
        break;
      case luciole::ArchivePhase::Cleaning:
        activity.summary = "Cleaning up…";
        break;
      case luciole::ArchivePhase::WaitingPassword:
        activity.summary = "Waiting for a password";
        activity.canReview = true;
        break;
      case luciole::ArchivePhase::Idle:
        activity.summary = "Preparing…";
        break;
      }
      activity.summary += std::format(" · {} entries · {} processed", service.items(), sizeText(service.bytes()));
      if (service.archiveCount()) {
        activity.summary = std::format(
            "{} of {} archives · {}{}", service.completedArchives(), service.archiveCount(),
            service.currentArchive() ? itemName(*service.currentArchive()) + " · " : "", activity.summary
        );
        const float ratio = std::clamp(
            static_cast<float>(service.completedArchives()) / static_cast<float>(service.archiveCount()), 0.0F, 1.0F
        );
        activity.progress = ratio;
        activity.progressText = percentText(ratio, service.completedArchives() >= service.archiveCount());
      }
      activity.state = activity.canReview ? ActivityState::Waiting : ActivityState::Working;
    } else if (!service.results().empty()) {
      transferResults(activity, service.results(), details, service.archiveCount() ? "Extracted" : "");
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
      activity.title = job.historyReplay() == HistoryReplay::Undo ? "Undo rename"
          : job.historyReplay() == HistoryReplay::Redo            ? "Redo rename"
                                                                  : "Rename item";
      simple(
          activity, job.running(), service.canRename(), snapshot.status == luciole::RenameStatus::Succeeded,
          snapshot.status == luciole::RenameStatus::Cancelled, snapshot.error, details,
          snapshot.source ? itemName(*snapshot.source) : ""
      );
      if (snapshot.status == luciole::RenameStatus::Renaming) {
        activity.state = ActivityState::Working;
        activity.summary = "Renaming…";
      }
    } else {
      const auto& service = job.service<luciole::CreateService>();
      const auto& snapshot = service.snapshot();
      activity.title = snapshot.kind == luciole::CreateKind::Folder ? "Create folder"
          : snapshot.kind == luciole::CreateKind::EmptyFile         ? "Create file"
          : snapshot.kind == luciole::CreateKind::Document          ? "Create document"
          : snapshot.kind == luciole::CreateKind::Image             ? "Save image"
                                                                    : "Create link";
      if (job.historyReplay() != HistoryReplay::None) {
        activity.title = (job.historyReplay() == HistoryReplay::Undo ? "Undo: " : "Redo: ") + activity.title;
      }
      simple(
          activity, job.running(), service.canCreate(), snapshot.status == luciole::CreateStatus::Succeeded,
          snapshot.status == luciole::CreateStatus::Cancelled, snapshot.error, details,
          snapshot.destination ? itemName(*snapshot.destination) : ""
      );
      if (snapshot.status == luciole::CreateStatus::Creating) {
        activity.state = ActivityState::Working;
        activity.summary = job.historyReplay() == HistoryReplay::Undo ? "Undoing creation…" : "Creating…";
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
      activity.title = "Move to Trash";
      simple(
          activity, job.running(), service.canTrash(), snapshot.status == luciole::TrashStatus::Finished,
          snapshot.status == luciole::TrashStatus::Cancelled, snapshot.error, false
      );
      if (job.running() && snapshot.status == luciole::TrashStatus::Trashing) {
        progress(activity, service.completed(), snapshot.results.size());
      }
      if (!job.running()) {
        for (const auto& result : snapshot.results) {
          if (result.outcome == luciole::TrashOutcome::Trashed) {
            ++counts.done;
          } else if (result.outcome == luciole::TrashOutcome::Failed) {
            ++counts.failed;
          } else {
            ++counts.cancelled;
          }
          if (details) {
            report.add(
                itemName(result.source), result.outcome == luciole::TrashOutcome::Trashed ? "Trashed" : "Not trashed",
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
      activity.title = snapshot.outsideTrash ? "Delete permanently"
          : snapshot.selection               ? "Delete from Trash"
                                             : "Empty Trash";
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
                result.outcome == luciole::EmptyTrashOutcome::Deleted           ? "Deleted"
                    : result.outcome == luciole::EmptyTrashOutcome::Unconfirmed ? "Deletion unconfirmed"
                                                                                : "Not deleted",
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
    activity.title = service.moving() ? "Move out of Trash" : "Restore from Trash";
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
            result.outcome == luciole::RestoreOutcome::Restored ? (service.moving() ? "Moved" : "Restored")
                : result.outcome == luciole::RestoreOutcome::Unconfirmed
                ? (service.moving() ? "Move unconfirmed" : "Restoration unconfirmed")
                : (service.moving() ? "Not moved" : "Not restored"),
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
      activity.title = job.historyReplay() == HistoryReplay::Undo ? "Undo batch rename"
          : job.historyReplay() == HistoryReplay::Redo            ? "Redo batch rename"
                                                                  : "Batch rename";
      if (job.running()) {
        if (service.applying()) {
          progress(activity, service.completed(), snapshot.rows ? snapshot.rows->size() : 0);
        } else {
          activity.state = ActivityState::Preparing;
          activity.summary = "Checking rename preview…";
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
      activity.title = "Change permissions";
      activity.finished = !job.running();
      if (job.running()) {
        if (service.collecting()) {
          activity.summary = "Collecting targets…";
        } else {
          progress(activity, service.completed(), service.total());
        }
      } else {
        activity.state = snapshot.failed() ? (snapshot.applied ? ActivityState::Partial : ActivityState::Failed)
            : snapshot.cancelRequested     ? ActivityState::Cancelled
                                           : ActivityState::Succeeded;
        activity.summary = snapshot.message.empty() ? "Permissions updated" : snapshot.message;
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
    activity.summary = "Waiting for a conflict decision";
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
