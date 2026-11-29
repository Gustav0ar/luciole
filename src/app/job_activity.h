#pragma once

#include "model/job_activity.h"

class OperationJob;
namespace luciole {
  struct TransferProgress;
}

// Main-thread snapshots of service facts only. Never performs filesystem I/O or provider queries.
std::optional<luciole::JobActivity> jobActivity(const OperationJob& job, bool details = false);
// Populates the inline progress, percentage, speed, totals, ETA and current item fields for a running transfer.
// A paused job shows "Paused" where the speed would be, since it has no speed or time left.
void applyTransferMeters(
    const luciole::TransferProgress& measured, luciole::JobActivity& activity, bool paused = false
);
