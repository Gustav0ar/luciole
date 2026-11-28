#include "operations/transfer_estimate.h"

#include "fs/gio_interop.h"
#include "fs/native_listing.h"
#include "fs/transfer_types.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <system_error>
#include <thread>
#include <unistd.h>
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

  struct CloseDir {
    void operator()(DIR* value) const { ::closedir(value); }
  };

  // Owned POSIX descriptor supporting ownership handoff to fdopendir().
  struct OwnedFd {
    int fd = -1;
    explicit OwnedFd(int value = -1) noexcept : fd(value) {}
    ~OwnedFd() { reset(); }
    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    OwnedFd& operator=(OwnedFd&& other) noexcept {
      if (this != &other) {
        reset();
        fd = std::exchange(other.fd, -1);
      }
      return *this;
    }
    int get() const noexcept { return fd; }
    bool valid() const noexcept { return fd >= 0; }
    int release() noexcept { return std::exchange(fd, -1); }
    void reset() noexcept {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  };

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

  // Cancels a scan-local GCancellable when either the parent job token cancels or the scan deadline expires.
  // Interrupts blocking GIO calls cleanly without cancelling the transfer itself.
  class ScanCancellation {
  public:
    ScanCancellation(const luciole::CancelToken& parent, std::chrono::steady_clock::time_point deadline)
        : m_local(g_cancellable_new()),
          m_connection(
              luciole::gioCancellable(parent),
              G_CALLBACK(+[](GCancellable*, gpointer data) { g_cancellable_cancel(static_cast<GCancellable*>(data)); }),
              m_local.get()
          ),
          m_deadline(deadline) {
      if (parent.cancelled()) {
        g_cancellable_cancel(m_local.get());
        return;
      }
      if (std::chrono::steady_clock::now() >= m_deadline) {
        m_timedOut.store(true);
        g_cancellable_cancel(m_local.get());
        return;
      }
      try {
        m_watchdog = std::thread([this] {
          std::unique_lock lock(m_mutex);
          if (!m_done.wait_until(lock, m_deadline, [this] { return m_finished; })) {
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
    std::chrono::steady_clock::time_point m_deadline;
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

  // Measures a native path inline with a single-mount fstatat walker.
  // Local directories walk up to entry/depth bounds without a wall-clock cap; kernel network mounts
  // additionally stop once the scan budget expires so large remote trees fall back to an honest lower bound.
  luciole::SourceEstimate estimateNative(
      const std::string& rootPath, const luciole::CancelToken& token,
      const std::function<void(const luciole::SourceEstimate&)>& publish, std::chrono::milliseconds budget,
      bool regularFilesOnly, bool forceNetworkWalk
  ) {
    using Clock = std::chrono::steady_clock;
    if (token.cancelled()) {
      return luciole::SourceEstimate{.partial = true};
    }

    const auto probeStart = Clock::now();
    struct stat entryStat{};
    if (::lstat(rootPath.c_str(), &entryStat) != 0) {
      return luciole::SourceEstimate{
          .partial = true,
          .probeDuration = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - probeStart),
      };
    }
    if (!S_ISDIR(entryStat.st_mode)) {
      // Only regular files move payload bytes while a link is recreated and a special file is never opened.
      // Never follow symlinks or call statfs() for non-directories so a link into a dead mount cannot hang.
      luciole::SourceEstimate estimate{
          .probeDuration = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - probeStart),
      };
      if (regularFilesOnly) {
        if (S_ISREG(entryStat.st_mode)) {
          estimate.files = 1;
          if (entryStat.st_size >= 0) {
            estimate.bytes = static_cast<std::uint64_t>(entryStat.st_size);
          } else {
            estimate.partial = true;
          }
        } else {
          estimate.partial = true;
        }
      } else {
        estimate.files = 1;
        if (S_ISREG(entryStat.st_mode) && entryStat.st_size >= 0) {
          estimate.bytes = static_cast<std::uint64_t>(entryStat.st_size);
        }
        // The copier rejects special nodes, so their count can never land.
        estimate.partial = !S_ISREG(entryStat.st_mode) && !S_ISLNK(entryStat.st_mode);
      }
      return estimate;
    }

    OwnedFd rootFd(::open(rootPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!rootFd.valid()) {
      return luciole::SourceEstimate{
          .partial = true,
          .probeDuration = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - probeStart),
      };
    }
    struct stat rootStat{};
    if (::fstat(rootFd.get(), &rootStat) != 0) {
      return luciole::SourceEstimate{
          .partial = true,
          .probeDuration = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - probeStart),
      };
    }
    struct statfs fs{};
    const bool isNetwork =
        forceNetworkWalk || ::fstatfs(rootFd.get(), &fs) != 0 || luciole::networkFilesystem(fs, rootStat.st_dev);
    const auto now = Clock::now();
    const auto deadline = probeStart + std::max(budget, std::chrono::milliseconds(0));

    luciole::SourceEstimate estimate{
        .network = isNetwork,
        .probeDuration = std::chrono::duration_cast<std::chrono::microseconds>(now - probeStart),
    };
    report(publish, estimate);

    std::size_t items = 0;
    std::set<std::pair<dev_t, ino_t>> seenDirs{{rootStat.st_dev, rootStat.st_ino}};
    const auto stopped = [&] -> bool {
      if (token.cancelled()) {
        estimate.partial = true;
        return true;
      }
      if (items >= kNativeItems || (isNetwork && Clock::now() >= deadline)) {
        estimate.partial = true;
        return true;
      }
      return false;
    };

    const auto walk = [&](auto&& self, OwnedFd dirFd, std::size_t depth) -> void {
      const std::unique_ptr<DIR, CloseDir> dir(::fdopendir(dirFd.get()));
      if (!dir) {
        estimate.partial = true;
        return;
      }
      (void)dirFd.release();
      std::vector<std::string> subdirs;
      while (!stopped()) {
        errno = 0;
        const auto* entry = ::readdir(dir.get());
        if (!entry) {
          if (errno != 0) {
            estimate.partial = true;
          }
          break;
        }
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") {
          continue;
        }
        ++items;
        struct stat child{};
        if (::fstatat(::dirfd(dir.get()), entry->d_name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
          estimate.partial = true;
          continue;
        }
        if (S_ISDIR(child.st_mode)) {
          // Stay within the root mount and avoid cycles, marking skipped subtrees partial since
          // the native copier still traverses mounted descendants.
          if (child.st_dev != rootStat.st_dev || seenDirs.contains({child.st_dev, child.st_ino})) {
            estimate.partial = true;
          } else if (depth >= kMaxDepth) {
            estimate.partial = true;
          } else {
            subdirs.emplace_back(name);
          }
        } else if (regularFilesOnly) {
          if (S_ISREG(child.st_mode)) {
            ++estimate.files;
            if (child.st_size < 0) {
              estimate.partial = true;
            } else {
              addBytes(estimate.bytes, static_cast<std::uint64_t>(child.st_size), estimate.partial);
            }
          } else {
            estimate.partial = true;
          }
        } else {
          ++estimate.files;
          if (S_ISREG(child.st_mode)) {
            if (child.st_size < 0) {
              estimate.partial = true;
            } else {
              addBytes(estimate.bytes, static_cast<std::uint64_t>(child.st_size), estimate.partial);
            }
          } else if (!S_ISLNK(child.st_mode)) {
            estimate.partial = true;
          }
        }
        if (items % 64 == 0) {
          report(publish, estimate);
        }
      }
      const int parentFd = ::dirfd(dir.get());
      for (const auto& sub : subdirs) {
        if (stopped()) {
          break;
        }
        OwnedFd childFd(::openat(parentFd, sub.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!childFd.valid()) {
          estimate.partial = true;
          continue;
        }
        // Re-validate the opened descriptor so a mount or directory swap after fstatat() cannot escape the root mount.
        struct stat subStat{};
        if (::fstat(childFd.get(), &subStat) != 0
            || subStat.st_dev != rootStat.st_dev
            || !seenDirs.emplace(subStat.st_dev, subStat.st_ino).second) {
          estimate.partial = true;
          continue;
        }
        self(self, std::move(childFd), depth + 1);
      }
    };

    walk(walk, std::move(rootFd), 0);
    report(publish, estimate);
    return estimate;
  }

  // Estimates a non-native GIO provider source (smb://, sftp://, dav://, mtp://, admin://).
  // Uses a deadline-cancellable GCancellable from the root query onward and closes each enumerator
  // before descending so remote handle limits stay low.
  luciole::SourceEstimate estimateProvider(
      const luciole::Location& source, const luciole::CancelToken& token,
      const std::function<void(const luciole::SourceEstimate&)>& publish, std::chrono::milliseconds budget
  ) {
    using Clock = std::chrono::steady_clock;
    if (token.cancelled()) {
      return luciole::SourceEstimate{.partial = true, .network = true};
    }
    const auto deadline = Clock::now() + std::max(budget, std::chrono::milliseconds(0));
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
      return luciole::SourceEstimate{.partial = true, .network = true};
    }
    const auto rootType = g_file_info_get_file_type(rootInfo.get());
    const bool rootLink = luciole::readIsSymlink(rootInfo.get());
    if (rootType != G_FILE_TYPE_DIRECTORY || rootLink) {
      if (rootLink || rootType != G_FILE_TYPE_REGULAR) {
        // Provider copies count only regular files as done, so links and special entries leave a partial total.
        return luciole::SourceEstimate{.partial = true, .network = true};
      }
      luciole::SourceEstimate estimate{.files = 1, .network = true};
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

    luciole::SourceEstimate estimate{.network = true};
    std::size_t items = 0;
    report(publish, estimate);

    const auto stopped = [&] -> bool {
      if (token.cancelled() || scan.timedOut()) {
        estimate.partial = true;
        return true;
      }
      if (items >= kProviderItems || Clock::now() >= deadline) {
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
  return estimateProvider(source, token, publish, std::chrono::seconds(5));
}

bool luciole::measurableSource(const Location& source) {
  return transferLocationSupported(source) || transferDeviceSource(source);
}

luciole::SourceEstimate luciole::estimateSource(
    const Location& source, const CancelToken& token, const std::function<void(const SourceEstimate&)>& publish,
    SourceEstimateOptions options
) {
  // Always route non-native URIs (including phones/cameras and GVfs FUSE mounts) through the cancellable GIO path.
  if (!source.isNative()) {
    return estimateProvider(source, token, publish, options.networkBudget);
  }
  const auto path = source.nativePath();
  if (!path) {
    return estimateProvider(source, token, publish, options.networkBudget);
  }
  return estimateNative(
      *path, token, publish, options.networkBudget, options.regularFilesOnly, options.forceNetworkWalk
  );
}
