#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace luciole {
  enum class ActivityState { Preparing, Working, Waiting, Paused, Succeeded, Failed, Partial, Cancelled };
  struct JobActivity {
    std::uint64_t id = 0;
    std::string title, summary;
    ActivityState state = ActivityState::Preparing;
    std::optional<float> progress;
    std::shared_ptr<const std::string> report;
    // Transfer only: every measured field for the details dialog.
    std::string info;
    // Inline row presentation for running jobs: formatted percentage beside the bar, header right
    // (speed or phase), split telemetry row (bytes/files left, remaining time right), and active item name.
    std::string progressText, statusRight, detailLeft, detailRight, currentItem;
    bool progressPending = false; // Show an empty track while measuring source size.
    bool writingToDevice = false; // Removable-media writeback, which the row tints apart from ordinary work.
    bool finished = false, canCancel = false, canRetry = false, canReview = false;
    // True while the job offers pause (native transfers), and while it is currently parked.
    bool canPause = false, paused = false;
    bool failed() const { return state == ActivityState::Failed || state == ActivityState::Partial; }
  };

  // True while a job is still running or a failed one is still listed, so the user has something to look at.
  inline bool activitiesNeedAttention(std::span<const JobActivity> activities) {
    return std::ranges::any_of(activities, [](const JobActivity& item) { return !item.finished || item.failed(); });
  }

  // Average progress of the running jobs, for the toolbar button. Empty when none runs or any of them does not know
  // its progress, so the bar never claims more than is known.
  inline std::optional<float> runningProgress(std::span<const JobActivity> activities) {
    float sum = 0.0F;
    int running = 0;
    for (const auto& item : activities) {
      if (item.finished) {
        continue;
      }
      if (!item.progress) {
        return std::nullopt;
      }
      sum += *item.progress;
      ++running;
    }
    return running ? std::optional(sum / static_cast<float>(running)) : std::nullopt;
  }
} // namespace luciole
