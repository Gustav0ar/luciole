#include "operations/transfer_estimate.h"

#include "fs/directory_entries.h"
#include "fs/file_error.h"
#include "fs/folder_totals.h"
#include "fs/folder_totals_walk.h"
#include "fs/gio_interop.h"
#include "fs/native_listing.h"
#include "fs/transfer_types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
  // Bounds the extra traversal one estimate may add to a transfer.
  constexpr std::size_t kNativeItems = 200000;
  // The provider transfer refuses a tree past this many entries, so measuring further would describe a failed copy.
  constexpr std::size_t kProviderItems = 100000;
  constexpr std::size_t kMaxDepth = 128;
  constexpr const char* kProviderQueryAttrs = "standard::type,standard::is-symlink,standard::size";
  constexpr const char* kProviderEnumAttrs = "standard::name,standard::type,standard::is-symlink,standard::size";

  // RAII wrapper for g_cancellable_connect so constructor unwinding cannot leave a dangling callback.
  class CancelConnection {
  public:
    CancelConnection() = default;
    CancelConnection(GCancellable* target, GCallback callback, gpointer data) : m_target(target) {
      if (m_target) {
        m_handler = g_cancellable_connect(m_target, callback, data, nullptr);
      }
    }
    ~CancelConnection() {
      if (m_target && m_handler != 0) {
        g_cancellable_disconnect(m_target, m_handler);
      }
    }
    CancelConnection(const CancelConnection&) = delete;
    CancelConnection& operator=(const CancelConnection&) = delete;

  private:
    GCancellable* m_target = nullptr;
    gulong m_handler = 0;
  };

  // Cancels a scan-local GCancellable when the parent job token cancels or the scan deadline expires, so blocking
  // GIO calls stop cleanly without cancelling the transfer itself. Without a deadline it only follows the job.
  class ScanCancellation {
  public:
    ScanCancellation(const luciole::CancelToken& parent, std::optional<std::chrono::steady_clock::time_point> deadline)
        : m_local(g_cancellable_new()),
          m_connection(
              luciole::gioCancellable(parent),
              G_CALLBACK(+[](GCancellable*, gpointer data) { g_cancellable_cancel(static_cast<GCancellable*>(data)); }),
              m_local.get()
          ) {
      if (parent.cancelled()) {
        g_cancellable_cancel(m_local.get());
        return;
      }
      if (!deadline) {
        return;
      }
      if (std::chrono::steady_clock::now() >= *deadline) {
        m_timedOut.store(true);
        g_cancellable_cancel(m_local.get());
        return;
      }
      try {
        m_watchdog = std::thread([this, until = *deadline] {
          std::unique_lock lock(m_mutex);
          if (!m_done.wait_until(lock, until, [this] { return m_finished; })) {
            m_timedOut.store(true);
            g_cancellable_cancel(m_local.get());
          }
        });
      } catch (const std::system_error&) {
        m_timedOut.store(true);
        g_cancellable_cancel(m_local.get());
      }
    }
    ~ScanCancellation() {
      {
        const std::scoped_lock lock(m_mutex);
        m_finished = true;
      }
      m_done.notify_one();
      if (m_watchdog.joinable()) {
        m_watchdog.join();
      }
    }
    ScanCancellation(const ScanCancellation&) = delete;
    ScanCancellation& operator=(const ScanCancellation&) = delete;

    GCancellable* get() const noexcept { return m_local.get(); }
    bool timedOut() const noexcept { return m_timedOut.load(); }

  private:
    // m_connection is declared after m_local so it disconnects before m_local is unreferenced.
    luciole::GioPtr<GCancellable> m_local;
    CancelConnection m_connection;
    std::atomic<bool> m_timedOut{false};
    std::mutex m_mutex;
    std::condition_variable m_done;
    bool m_finished = false;
    std::thread m_watchdog;
  };

  // Running totals are optional presentation.
  void report(const std::function<void(const luciole::SourceEstimate&)>& sink, const luciole::SourceEstimate& value) {
    if (sink) {
      sink(value);
    }
  }

  void addBytes(std::uint64_t& total, std::uint64_t delta, bool& partial) {
    if (delta > std::numeric_limits<std::uint64_t>::max() - total) {
      total = std::numeric_limits<std::uint64_t>::max();
      partial = true;
    } else {
      total += delta;
    }
  }

  // The folder walk only needs the entry's place and name.
  luciole::DirectoryEntry rootEntry(const luciole::Location& location, const std::string& path) {
    luciole::DirectoryEntry entry;
    entry.place = luciole::EntryPlace(location);
    entry.name = std::filesystem::path(path).filename().native();
    return entry;
  }

  // What a snapshot of the shared folder walk adds to an estimate. A provider copy counts only regular files as
  // done; a native copy also lands links, and neither ever moves a special node.
  luciole::SourceEstimate fromWalk(const luciole::FolderTotalsSnapshot& walked, bool regularFilesOnly) {
    luciole::SourceEstimate estimate{.bytes = walked.bytes};
    if (regularFilesOnly) {
      estimate.files = walked.files;
      estimate.partial = walked.partial() || walked.links != 0 || walked.other != 0;
    } else {
      estimate.files = walked.files + walked.links + walked.other;
      estimate.partial = walked.partial() || walked.other != 0;
    }
    return estimate;
  }

  // Measures a native path with the shared folder walk, within entry and depth bounds. Local folders walk without a
  // wall-clock cap; kernel network mounts also stop once the scan budget expires, so a large remote tree falls back to
  // an honest lower bound.
  luciole::SourceEstimate estimateNative(
      const luciole::Location& source, const std::string& rootPath, const luciole::CancelToken& token,
      const std::function<void(const luciole::SourceEstimate&)>& publish, std::chrono::milliseconds budget,
      bool regularFilesOnly, bool forceNetworkWalk
  ) {
    using Clock = std::chrono::steady_clock;
    if (token.cancelled()) {
      return luciole::SourceEstimate{.partial = true};
    }
    const auto probeStart = Clock::now();
    const auto probed = [&] {
      return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - probeStart);
    };
    struct stat entryStat{};
    if (::lstat(rootPath.c_str(), &entryStat) != 0) {
      return luciole::SourceEstimate{.partial = true, .probeDuration = probed()};
    }
    if (!S_ISDIR(entryStat.st_mode)) {
      // Only regular files move payload bytes while a link is recreated and a special file is never opened.
      // Never follow symlinks or call statfs() for non-directories so a link into a dead mount cannot hang.
      luciole::SourceEstimate estimate{.probeDuration = probed()};
      if (S_ISREG(entryStat.st_mode)) {
        estimate.files = 1;
        if (entryStat.st_size >= 0) {
          estimate.bytes = static_cast<std::uint64_t>(entryStat.st_size);
        } else {
          estimate.partial = true;
        }
      } else if (S_ISLNK(entryStat.st_mode) && !regularFilesOnly) {
        estimate.files = 1;
      } else {
        // The copier rejects special nodes and a provider copy does not count links, so neither can land.
        estimate.files = regularFilesOnly ? 0 : 1;
        estimate.partial = true;
      }
      return estimate;
    }
    const bool isNetwork = forceNetworkWalk || luciole::networkFilesystem(rootPath);
    luciole::SourceEstimate estimate{.network = isNetwork, .probeDuration = probed()};
    try {
      const auto walked = luciole::walkFolderTotals(
          {rootEntry(source, rootPath)}, token,
          [&](const luciole::FolderTotalsSnapshot& snapshot) {
            auto running = fromWalk(snapshot, regularFilesOnly);
            running.network = isNetwork;
            report(publish, running);
          },
          {.items = kNativeItems,
           .depth = kMaxDepth,
           .deadline =
               isNetwork ? std::optional(probeStart + std::max(budget, std::chrono::milliseconds(0))) : std::nullopt,
           .linkBytes = false}
      );
      const auto measured = fromWalk(walked, regularFilesOnly);
      estimate.bytes = measured.bytes;
      estimate.files = measured.files;
      estimate.partial = measured.partial;
    } catch (const luciole::FileErrorException&) {
      // A changed or unreadable tree leaves an unknown remainder while the transfer still runs.
      estimate.partial = true;
    }
    return estimate;
  }

  // Estimates a non-native GIO source (smb://, sftp://, dav://, mtp://, admin://) by listing it. A budget bounds
  // remote providers; phones and cameras pass none, since their USB listing is slow but finite. Each enumerator
  // closes before descending so remote handle limits stay low.
  luciole::SourceEstimate estimateProvider(
      const luciole::Location& source, const luciole::CancelToken& token,
      const std::function<void(const luciole::SourceEstimate&)>& publish,
      std::optional<std::chrono::milliseconds> budget
  ) {
    using Clock = std::chrono::steady_clock;
    const bool network = budget.has_value();
    if (token.cancelled()) {
      return luciole::SourceEstimate{.partial = true, .network = network};
    }
    const auto deadline =
        budget ? std::optional(Clock::now() + std::max(*budget, std::chrono::milliseconds(0))) : std::nullopt;
    const ScanCancellation scan(token, deadline);

    GError* error = nullptr;
    const luciole::GioPtr<GFileInfo> rootInfo(g_file_query_info(
        luciole::gioFile(source).get(), kProviderQueryAttrs, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, scan.get(), &error
    ));
    if (!rootInfo) {
      if (error) {
        g_error_free(error);
      }
      // Unreadable, missing, timed-out or cancelled roots leave a partial lower bound so earlier
      // measured sources in the same selection remain intact.
      return luciole::SourceEstimate{.partial = true, .network = network};
    }
    const auto rootType = g_file_info_get_file_type(rootInfo.get());
    const bool rootLink = luciole::readIsSymlink(rootInfo.get());
    if (rootType != G_FILE_TYPE_DIRECTORY || rootLink) {
      if (rootLink || rootType != G_FILE_TYPE_REGULAR) {
        // Provider copies count only regular files as done, so links and special entries leave a partial total.
        return luciole::SourceEstimate{.partial = true, .network = network};
      }
      luciole::SourceEstimate estimate{.files = 1, .network = network};
      if (g_file_info_has_attribute(rootInfo.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE)) {
        const auto size = g_file_info_get_size(rootInfo.get());
        if (size >= 0) {
          estimate.bytes = static_cast<std::uint64_t>(size);
        } else {
          estimate.partial = true;
        }
      } else {
        estimate.partial = true;
      }
      return estimate;
    }

    luciole::SourceEstimate estimate{.network = network};
    std::size_t items = 0;
    report(publish, estimate);

    const auto stopped = [&] -> bool {
      if (token.cancelled() || scan.timedOut()) {
        estimate.partial = true;
        return true;
      }
      if (items >= kProviderItems || (deadline && Clock::now() >= *deadline)) {
        estimate.partial = true;
        return true;
      }
      return false;
    };

    const auto walk = [&](auto&& self, const luciole::Location& folder, std::size_t depth) -> void {
      std::vector<std::string> subdirs;
      {
        GError* enumError = nullptr;
        const luciole::GioPtr<GFileEnumerator> reader(g_file_enumerate_children(
            luciole::gioFile(folder).get(), kProviderEnumAttrs, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, scan.get(),
            &enumError
        ));
        if (!reader) {
          if (enumError) {
            g_error_free(enumError);
          }
          estimate.partial = true;
          return;
        }
        while (!stopped()) {
          GError* nextError = nullptr;
          const luciole::GioPtr<GFileInfo> child(g_file_enumerator_next_file(reader.get(), scan.get(), &nextError));
          if (!child) {
            if (nextError) {
              g_error_free(nextError);
              estimate.partial = true;
            }
            break;
          }
          const char* rawName = g_file_info_get_name(child.get());
          if (!rawName || *rawName == '\0' || std::string_view(rawName) == "." || std::string_view(rawName) == "..") {
            continue;
          }
          // ProviderTransfer rejects any entry past depth 128 (regular files, links, and folders alike).
          if (depth >= kMaxDepth) {
            estimate.partial = true;
            break;
          }
          ++items;
          const auto type = g_file_info_get_file_type(child.get());
          const bool link = luciole::readIsSymlink(child.get());
          if (type == G_FILE_TYPE_DIRECTORY && !link) {
            subdirs.emplace_back(rawName);
          } else if (!link && type == G_FILE_TYPE_REGULAR) {
            ++estimate.files;
            if (g_file_info_has_attribute(child.get(), G_FILE_ATTRIBUTE_STANDARD_SIZE)) {
              const auto size = g_file_info_get_size(child.get());
              if (size < 0) {
                estimate.partial = true;
              } else {
                addBytes(estimate.bytes, static_cast<std::uint64_t>(size), estimate.partial);
              }
            } else {
              estimate.partial = true;
            }
          } else {
            // Provider copies count only regular files as done, so anything else leaves a partial total.
            estimate.partial = true;
          }
          if (items % 64 == 0) {
            report(publish, estimate);
          }
        }
        g_file_enumerator_close(reader.get(), scan.get(), nullptr);
      }
      for (const auto& sub : subdirs) {
        if (stopped()) {
          break;
        }
        self(self, folder.child(sub), depth + 1);
      }
    };

    walk(walk, source, 0);
    if (scan.timedOut()) {
      estimate.partial = true;
    }
    report(publish, estimate);
    return estimate;
  }
} // namespace

luciole::SourceEstimate luciole::estimateGioSource(
    const Location& source, const CancelToken& token, const std::function<void(const SourceEstimate&)>& publish
) {
  return estimateProvider(source, token, publish, std::nullopt);
}

bool luciole::measurableSource(const Location& source) {
  return transferLocationSupported(source) || transferDeviceSource(source);
}

luciole::SourceEstimate luciole::estimateSource(
    const Location& source, const CancelToken& token, const std::function<void(const SourceEstimate&)>& publish,
    SourceEstimateOptions options
) {
  // Non-native URIs (including phones/cameras and GVfs FUSE mounts) go through the cancellable GIO listing; only
  // remote providers spend the time budget.
  if (!source.isNative() || !source.nativePath()) {
    return estimateProvider(
        source, token, publish, transferDeviceSource(source) ? std::nullopt : std::optional(options.networkBudget)
    );
  }
  return estimateNative(
      source, *source.nativePath(), token, publish, options.networkBudget, options.regularFilesOnly,
      options.forceNetworkWalk
  );
}
