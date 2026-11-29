#pragma once

#include "fs/cancel_token.h"
#include "fs/location.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace luciole {
  struct SourceEstimate {
    std::uint64_t bytes = 0;
    std::size_t files = 0;
    bool partial = false;
    // True when network or remote provider I/O was used (charged to the shared network budget). Phones and cameras
    // are never charged: their USB listing is slow but finite, so they always measure in full.
    bool network = false;
    std::chrono::microseconds probeDuration{0}; // Time spent in native lstat/open/fstatfs classification probes.
  };

  struct SourceEstimateOptions {
    // Wall-clock cap for recursive directory scans on network mounts and remote providers, never phones or cameras.
    std::chrono::milliseconds networkBudget = std::chrono::seconds(5);
    // Count regular files only and mark links/special entries partial (matches ProviderTransfer file counting).
    bool regularFilesOnly = false;
    // Forces the bounded network-mount deadline even on local storage (used by unit tests).
    bool forceNetworkWalk = false;
  };

  // Supported local, device and remote provider sources whose size can be measured up front.
  bool measurableSource(const Location& source);

  // Measures any GIO location by listing it: regular files and their bytes. Links, special files, unreadable folders,
  // cancellation and the provider transfer's limits leave a partial total.
  SourceEstimate estimateGioSource(
      const Location& source, const CancelToken& token, const std::function<void(const SourceEstimate&)>& publish
  );

  SourceEstimate estimateSource(
      const Location& source, const CancelToken& token, const std::function<void(const SourceEstimate&)>& publish,
      SourceEstimateOptions options = {}
  );
} // namespace luciole
