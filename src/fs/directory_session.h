#pragma once

#include "fs/cancel_token.h"
#include "fs/directory_entries.h"
#include "fs/file_error.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace luciole {
  enum class DirectoryStatus : std::uint8_t { Idle, Loading, Ready, Error, Cancelled };

  struct DirectorySnapshot {
    std::uint64_t generation = 0;
    std::optional<Location> location;
    DirectoryStatus status = DirectoryStatus::Idle;
    DirectoryEntries entries;
    std::optional<FileError> error;
    std::optional<FileError> monitorError;
    DirectoryMetadata metadata{};
    bool metadataLoading = false;
    std::optional<FileError> accessError = std::nullopt;
    std::optional<FileError> filesystemError = std::nullopt;
    bool incrementalResults = false; // Fresh current-scan batches, rather than retained refresh entries.
    // Some local entries still carry a name-based content type; sniffed types follow as further publications.
    bool contentTypesPending = false;
    // Recursive searches append in breadth-first order. Empty depths share the next depth's start.
    std::vector<std::size_t> searchDepthStarts{}; // NOLINT(readability-redundant-member-init): designated initializers.
  };

  // Main/default-context service. Observers run there and must not throw.
  // IDs last for this session; they are neither inodes nor persistent bookmarks.
  class DirectorySession {
  public:
    // Optional consumer-owned IDs allow several immutable sessions to share one projection.
    using IdResolver = std::function<std::uint64_t(const DirectoryEntry&)>;
    // Whether the link at a local path leads to a folder. It runs on a worker thread and may block.
    using LinkTargetCheck = std::function<bool(const std::string& path)>;
    // Reads one file's media facts on a worker thread, observing the token; empty facts mean unavailable.
    using MediaFactsCheck =
        std::function<EntryMedia(const std::string& path, const std::string& contentType, const CancelToken& cancel)>;
    // An empty linksToDirectory asks the filesystem.
    explicit DirectorySession(
        std::size_t entryLimit = 0, IdResolver resolveId = {}, LinkTargetCheck linksToDirectory = {},
        MediaFactsCheck mediaFacts = {}
    );
    ~DirectorySession();
    DirectorySession(const DirectorySession&) = delete;
    DirectorySession& operator=(const DirectorySession&) = delete;
    DirectorySession(DirectorySession&&) = delete;
    DirectorySession& operator=(DirectorySession&&) = delete;

    // Optional test hooks: override network/automount classification, probe interval bounds, probe counter, or local
    // inotify.
    struct ProbePolicy {
      std::function<bool(const std::string& path)> networkCheck;
      std::chrono::milliseconds minInterval = std::chrono::seconds(1);
      std::chrono::milliseconds maxInterval = std::chrono::seconds(5);
      std::chrono::milliseconds fallbackMinInterval = std::chrono::seconds(10);
      std::chrono::milliseconds fallbackMaxInterval = std::chrono::seconds(30);
      std::chrono::milliseconds reconcileMinInterval = std::chrono::seconds(30);
      std::chrono::milliseconds reconcileMaxInterval = std::chrono::seconds(60);
      bool skipLocalMonitor = false;
      bool forceUnstamped = false;
      bool forceStaticStamp = false;
      bool forceProviderProbe = false;
      bool forceAutomount = false;
      // Mount and device checks also run on worker threads.
      std::function<bool()> automountMountedCheck = nullptr;
      std::function<std::optional<std::uint64_t>()> probeDeviceOverride = nullptr;
      // Scan results and probe notifications run on the main thread.
      std::function<std::optional<FileError>()> backgroundScanErrorOverride = nullptr;
      std::function<void()> onProbe;
    };

    void open(const Location& location);
    void refresh();
    // Silent refresh for an already-ready folder: keeps current entries visible during the scan,
    // preserves IDs for entries whose file identity matches, and skips publication if unchanged.
    // Set invalidateCatalogueFacts for metadata-only mutations (e.g. permissions) on large catalogues.
    void revalidate(bool invalidateCatalogueFacts = false);
    // Incrementally updates specific direct child names when possible; falls back to revalidate() if needed.
    void revalidateChildren(std::vector<std::string> names, bool invalidateMetadata = false);
    // Rechecks the published local symlink targets (and their icons) without relisting the folder, for example
    // after a drive mounts and makes an earlier dangling target reachable.
    void recheckLinks();
    void cancel();
    // True when a live OS or provider monitor reports changes without periodic checks.
    bool monitored() const;
    // True when the open folder sits on a systemd automount.
    bool automount() const;
    // Cached native folder device and inode, for symlink and bind-mount alias matching.
    std::optional<FolderIdentity> folderIdentity() const;
    // Enables periodic stamp and visible-child polling on unmonitored folders while visible.
    void setPollingActive(bool active);
    // Defers live background publications during active drags or open context menus so rows do not shift mid-gesture.
    void setUpdatesDeferred(bool deferred);
    // Bounds in-place child edit probing on network folders to currently visible/selected entry IDs.
    void setVisibleEntries(std::vector<std::uint64_t> ids);
    void setProbePolicy(ProbePolicy policy);
    // Ordinary native browsing can retain names/kinds and query a bounded row working set.
    // Changes restart an open listing, retaining the ordinary monitored ID contract.
    void setCatalogueEnabled(bool enabled);
    void requestMetadata(std::size_t index, std::uint64_t id, std::uint8_t details = 0);
    // Search results are not probed; the listing's facts cover the folder's own files, the rest answers Unknown.
    DirectorySnapshot withSearchMedia(DirectorySnapshot search) const;
    void setChangedCallback(std::function<void()> callback);
    const DirectorySnapshot& snapshot() const;

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
