#include "fs/directory_session.h"

#include "fs/background_job.h"
#include "fs/custom_icons.h"
#include "fs/filename.h"
#include "fs/gio_interop.h"
#include "fs/heap_trim.h"
#include "fs/native_listing.h"
#include "fs/network_listing.h"
#include "fs/system_mounts.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
  constexpr const char* kProviderStampAttributes = G_FILE_ATTRIBUTE_TIME_MODIFIED
      ",time::modified-nsec," G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_ETAG_VALUE;
  constexpr const char* kProviderChildStampAttributes = G_FILE_ATTRIBUTE_STANDARD_TYPE
      "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_TIME_MODIFIED
      "," G_FILE_ATTRIBUTE_TIME_CHANGED ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC
      "," G_FILE_ATTRIBUTE_UNIX_MODE "," G_FILE_ATTRIBUTE_ETAG_VALUE "," G_FILE_ATTRIBUTE_ID_FILE
      "," G_FILE_ATTRIBUTE_ID_FILESYSTEM;
  constexpr const char* kProviderEnumStampAttributes = G_FILE_ATTRIBUTE_STANDARD_NAME
      "," G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK "," G_FILE_ATTRIBUTE_STANDARD_SIZE
      "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_UNIX_MODE
      "," G_FILE_ATTRIBUTE_ETAG_VALUE "," G_FILE_ATTRIBUTE_ID_FILE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM;
  constexpr const char* kFolderMetadataAttributes = G_FILE_ATTRIBUTE_ACCESS_CAN_READ
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE "," G_FILE_ATTRIBUTE_ACCESS_CAN_EXECUTE
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_RENAME "," G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE "," G_FILE_ATTRIBUTE_TIME_MODIFIED
      ",time::modified-nsec," G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_ETAG_VALUE
      "," G_FILE_ATTRIBUTE_UNIX_INODE "," G_FILE_ATTRIBUTE_UNIX_NLINK;
  constexpr const char* kFilesystemAttributes = G_FILE_ATTRIBUTE_FILESYSTEM_READONLY
      "," G_FILE_ATTRIBUTE_FILESYSTEM_REMOTE "," G_FILE_ATTRIBUTE_FILESYSTEM_TYPE "," G_FILE_ATTRIBUTE_FILESYSTEM_FREE;
  constexpr const char* kAttributes = G_FILE_ATTRIBUTE_STANDARD_NAME
      "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE
      "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK
      "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_TIME_ACCESS
      "," G_FILE_ATTRIBUTE_TIME_CREATED "," G_FILE_ATTRIBUTE_OWNER_USER "," G_FILE_ATTRIBUTE_OWNER_GROUP
      "," G_FILE_ATTRIBUTE_UNIX_MODE "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_ETAG_VALUE
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_RENAME "," G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE "," G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE
      "," G_FILE_ATTRIBUTE_ID_FILE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM;
  // Mounted network shares omit per-child access(R/W/X) and content sniffing: on NFS/SMB those send synchronous
  // ACCESS and OPEN/READ RPCs per entry instead of letting READDIRPLUS satisfy enumeration.
  constexpr const char* kProbeAttributes =
      "," G_FILE_ATTRIBUTE_ACCESS_CAN_READ "," G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE "," G_FILE_ATTRIBUTE_ACCESS_CAN_EXECUTE
      "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE;
  std::string browseAttributes(std::uint8_t details, bool network) {
    std::string attributes = G_FILE_ATTRIBUTE_STANDARD_NAME
        "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE
        "," G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK
        "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_TIME_CHANGED
        ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_ETAG_VALUE
        "," G_FILE_ATTRIBUTE_ACCESS_CAN_RENAME "," G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH
        "," G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE "," G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE
        "," G_FILE_ATTRIBUTE_ID_FILE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM;
    if (network) {
      // Without access::can-execute, the context menu's Run entry falls back to the mode's execute bits.
      details |= luciole::EntryDetails::Permissions;
    } else {
      attributes.append(kProbeAttributes);
    }
    for (const auto& [flag, attribute] :
         {std::pair{luciole::EntryDetails::Accessed, G_FILE_ATTRIBUTE_TIME_ACCESS},
          std::pair{luciole::EntryDetails::Created, G_FILE_ATTRIBUTE_TIME_CREATED},
          std::pair{luciole::EntryDetails::Owner, G_FILE_ATTRIBUTE_OWNER_USER},
          std::pair{luciole::EntryDetails::Group, G_FILE_ATTRIBUTE_OWNER_GROUP},
          std::pair{luciole::EntryDetails::Permissions, G_FILE_ATTRIBUTE_UNIX_MODE}}) {
      if ((details & flag) != 0) {
        attributes.append(",").append(attribute);
      }
    }
    return attributes;
  }
  // Local folders derive icons from the content type instead; see FileIconPool::getLocal.
  constexpr const char* kIconAttribute = G_FILE_ATTRIBUTE_STANDARD_ICON;
  constexpr const char* kTrashAttributes = G_FILE_ATTRIBUTE_TRASH_ORIG_PATH "," G_FILE_ATTRIBUTE_TRASH_DELETION_DATE;
  // When a Recent item was last used; GVfs's recent backend reports it.
  constexpr const char* kRecentModified = "recent::modified";
  constexpr int kBatchSize = 64;
  // Media probes run in small batches so a folder of videos never holds a worker for long.
  constexpr std::size_t kMediaBatch = 8;
  constexpr std::chrono::milliseconds kMediaPublishInterval{100};
  constexpr std::chrono::milliseconds kMaxMediaPublishInterval{1600};
  // Delay between a change notification and its rescan; slow scans extend it up to the maximum.
  constexpr std::chrono::milliseconds kMonitorDelay{80};
  // Collects writes to existing files in large folders before patching their rows.
  constexpr std::chrono::milliseconds kMonitorWriteDelay{400};
  constexpr std::chrono::milliseconds kMaxMonitorDelay{2000};
  constexpr std::size_t kLargeDirPatchThreshold = 512;
  constexpr std::size_t kIncrementalPublishMinEntries = 512;
  constexpr std::chrono::milliseconds kIncrementalInitialInterval{150};
  constexpr std::chrono::milliseconds kIncrementalMaxInterval{1000};
  // A scan that finishes after further changes is discarded, unless nothing was published for this long.
  constexpr std::chrono::seconds kChurnPublishInterval{1};
  // Publishing at least this many entries, or replacing that many, frees enough heap to return it to the system.
  constexpr std::size_t kHeapTrimEntries = 10'000;
  // The first sniffed content types publish after this long; each later batch waits twice as long as the previous
  // one, up to the maximum, so a large folder republishes only a few times.
  constexpr std::chrono::milliseconds kSniffPublishInterval{100};
  constexpr std::chrono::milliseconds kMaxSniffPublishInterval{1600};
  // The icon pass publishes and gives up its link worker after this long or this many entries, then queues again
  // behind the other passes; each later slice may run twice as long, up to the maximum.
  constexpr std::chrono::milliseconds kIconSliceInterval{100};
  constexpr std::chrono::milliseconds kMaxIconSliceInterval{1600};
  constexpr std::size_t kIconSliceEntries = 4096;
  // Following a link can block without end on an unresponsive network or FUSE mount, and cancellation cannot
  // interrupt it. The link passes of every session share these workers, so hung targets hold at most this many of
  // GIO's pool threads.
  constexpr std::size_t kLinkWorkers = 2;
  // Beyond this many waiting passes the oldest is dropped, and its links keep the kind they were published with.
  constexpr std::size_t kMaxWaitingLinkPasses = 64;
  // Upper cap for slow-server backoff.
  constexpr std::chrono::milliseconds kMaxSlowProbeInterval{30'000};
  constexpr std::chrono::milliseconds kMaxSlowFallbackInterval{60'000};
  constexpr std::chrono::milliseconds kMaxSlowReconcileInterval{120'000};
  constexpr std::chrono::milliseconds kUnstampedFocusCooldown{5'000};
  // Bounds incremental single-entry patching, visible-child in-place edit probes, and fallback enumeration.
  constexpr std::size_t kMaxIncrementalBatch = 32;
  constexpr std::size_t kMaxVisibleProbeEntries = 32;
  constexpr std::size_t kMaxCombinedProbeEntries = 512;
  constexpr std::size_t kMaxChildrenPerProbe = 8;
  constexpr std::size_t kMaxFallbackEnumEntries = 200'000;
  // Back off for 5, 15, then 30 seconds, scaled down for shorter probe policies.
  constexpr std::array<int, 3> kProbeErrorBackoffFactors{1, 3, 6};

  void recordProbeError(std::uint8_t& errors) {
    if (errors < kProbeErrorBackoffFactors.size()) {
      ++errors;
    }
  }

  enum class ProbeStatus : std::uint8_t { Ok, Failed, Unmounted };

  // Order-independent 128-bit streaming multiset digest plus exact count of directory child names (24 bytes total).
  luciole::DirectoryStamp staticDirectoryStamp() {
    luciole::DirectoryStamp stamp;
    stamp.etag = "static";
    return stamp;
  }

  struct NameFingerprint {
    std::size_t count = 0;
    std::uint64_t xorHash = 0;
    std::uint64_t sumHash = 0;

    bool operator==(const NameFingerprint&) const = default;

    void add(std::string_view name) noexcept {
      std::uint64_t hash = 14695981039346656037ULL;
      for (const unsigned char ch : name) {
        hash ^= ch;
        hash *= 1099511628211ULL;
      }
      const auto mix = [](std::uint64_t value) noexcept {
        value += 0x9e3779b97f4a7c15ULL;
        value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31U);
      };
      ++count;
      xorHash ^= mix(hash);
      sumHash += mix(hash ^ 0x517cc1b727220a95ULL);
    }
  };

  NameFingerprint computeNamesFingerprint(const luciole::DirectoryEntries& entries) {
    NameFingerprint result;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      result.add(entries.brief(i).name);
    }
    return result;
  }

  struct ChildObservation {
    std::string name;
    bool exists = false;
    bool fromStatx = false;
    luciole::FileType type = luciole::FileType::Unknown;
    bool symlink = false;
    std::optional<std::uint64_t> size;
    std::optional<std::uint64_t> modifiedSeconds;
    std::optional<luciole::ChangeRevision> contentRevision;
    std::optional<std::uint32_t> mode;
    std::optional<std::uint64_t> inode;
    std::optional<std::string> etag;
    std::optional<luciole::FileIdentity> identity;
  };

  luciole::FileType statxFileType(std::uint16_t mode) {
    if (S_ISREG(mode)) {
      return luciole::FileType::Regular;
    }
    if (S_ISDIR(mode)) {
      return luciole::FileType::Directory;
    }
    if (S_ISLNK(mode)) {
      return luciole::FileType::Symlink;
    }
    if (S_ISCHR(mode) || S_ISBLK(mode) || S_ISFIFO(mode) || S_ISSOCK(mode)) {
      return luciole::FileType::Special;
    }
    return luciole::FileType::Unknown;
  }

  ChildObservation observeStatxChild(std::string name, const struct statx& st) {
    ChildObservation obs;
    obs.name = std::move(name);
    obs.exists = true;
    obs.fromStatx = true;
    obs.type = statxFileType(st.stx_mode);
    obs.symlink = S_ISLNK(st.stx_mode);
    if ((st.stx_mask & STATX_INO) != 0) {
      obs.inode = st.stx_ino;
    }
    if ((st.stx_mask & STATX_SIZE) != 0 && st.stx_size <= G_MAXINT64) {
      obs.size = static_cast<std::uint64_t>(st.stx_size);
    }
    if ((st.stx_mask & STATX_MTIME) != 0) {
      obs.modifiedSeconds = static_cast<std::uint64_t>(st.stx_mtime.tv_sec);
    }
    if ((st.stx_mask & STATX_CTIME) != 0) {
      obs.contentRevision = luciole::ChangeRevision{
          .seconds = static_cast<std::uint64_t>(st.stx_ctime.tv_sec), .nanoseconds = st.stx_ctime.tv_nsec
      };
    }
    if ((st.stx_mask & STATX_MODE) != 0) {
      obs.mode = st.stx_mode & 07777U;
    }
    return obs;
  }

  ChildObservation observeInfoChild(std::string name, GFileInfo* info) {
    ChildObservation obs;
    obs.name = std::move(name);
    obs.exists = true;
    obs.type = luciole::fileType(g_file_info_get_file_type(info));
    obs.symlink = luciole::readIsSymlink(info) != FALSE;
    if (const auto size = luciole::infoUint64(info, G_FILE_ATTRIBUTE_STANDARD_SIZE); size && *size <= G_MAXINT64) {
      obs.size = size;
    }
    obs.modifiedSeconds = luciole::infoUint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    obs.contentRevision = luciole::readChangeRevision(info);
    if (const auto mode = luciole::infoUint32(info, G_FILE_ATTRIBUTE_UNIX_MODE)) {
      obs.mode = *mode & 07777U;
    }
    if (const char* etag = luciole::infoString(info, G_FILE_ATTRIBUTE_ETAG_VALUE); etag && *etag) {
      obs.etag = etag;
    }
    obs.identity = luciole::readFileIdentity(info);
    return obs;
  }

  bool childObservationChanged(const luciole::DirectoryEntry& entry, const ChildObservation& obs, bool& structural) {
    if (!obs.exists || obs.type != entry.type || obs.symlink != entry.symlink) {
      structural = true;
      return true;
    }
    if (obs.inode && entry.tags.identity && *obs.inode != entry.tags.inode) {
      structural = true;
      return true;
    }
    if (obs.identity && entry.identity() && *obs.identity != *entry.identity()) {
      structural = true;
      return true;
    }
    if (obs.size && entry.size && *obs.size != *entry.size) {
      return true;
    }
    if (obs.modifiedSeconds && entry.modifiedSeconds && *obs.modifiedSeconds != *entry.modifiedSeconds) {
      return true;
    }
    if (obs.contentRevision && entry.contentRevision) {
      const auto& a = *obs.contentRevision;
      const auto& b = *entry.contentRevision;
      // GIO falls back to microsecond ctime on some backends; compare microseconds when one side is µs-aligned.
      const bool same = a.seconds == b.seconds
          && (a.nanoseconds == b.nanoseconds
              || (obs.fromStatx && b.nanoseconds % 1000U == 0 && (a.nanoseconds / 1000U) == (b.nanoseconds / 1000U))
              || (!obs.fromStatx && a.nanoseconds % 1000U == 0 && (a.nanoseconds / 1000U) == (b.nanoseconds / 1000U)));
      if (!same) {
        return true;
      }
    }
    if (obs.mode && entry.details.mode && *obs.mode != *entry.details.mode) {
      return true;
    }
    if (obs.etag && entry.etag() && *obs.etag != *entry.etag()) {
      return true;
    }
    return false;
  }

  std::optional<luciole::ChangeRevision> readModifiedRevision(GFileInfo* info) {
    const auto seconds = luciole::infoUint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    if (!seconds) {
      return std::nullopt;
    }
    auto nanos = luciole::infoUint32(info, "time::modified-nsec");
    if (!nanos) {
      nanos = luciole::infoUint32(info, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC).value_or(0) * 1000U;
    }
    return luciole::ChangeRevision{.seconds = *seconds, .nanoseconds = *nanos};
  }

  luciole::DirectoryStamp readInfoStamp(GFileInfo* info, bool native) {
    luciole::DirectoryStamp stamp;
    stamp.modified = readModifiedRevision(info);
    stamp.changed = luciole::readChangeRevision(info);
    if (native) {
      stamp.inode = luciole::infoUint64(info, G_FILE_ATTRIBUTE_UNIX_INODE);
      if (const auto links = luciole::infoUint32(info, G_FILE_ATTRIBUTE_UNIX_NLINK)) {
        stamp.nlink = *links;
      }
    } else if (const char* etag = luciole::infoString(info, G_FILE_ATTRIBUTE_ETAG_VALUE); etag && *etag) {
      stamp.etag = etag;
    }
    return stamp;
  }

  bool supportsProviderMonitor(const luciole::Location& location) {
    return location.isNetworkDiscovery() || location.isRecent() || location.isTrash();
  }

  bool sameEntry(const luciole::DirectoryEntry& left, const luciole::DirectoryEntry& right) {
    return left.name == right.name
        && left.type == right.type
        && left.hidden == right.hidden
        && left.symlink == right.symlink
        && left.linksToDirectory == right.linksToDirectory
        && left.size == right.size
        && left.modifiedSeconds == right.modifiedSeconds
        && left.contentRevision == right.contentRevision
        && left.access == right.access
        && left.details == right.details
        && left.displayName() == right.displayName()
        && left.identity() == right.identity()
        && left.etag() == right.etag();
  }

  bool sameListing(const luciole::DirectoryEntries& a, const luciole::DirectoryEntries& b) {
    if (a.size() != b.size() || a.isCatalogue() != b.isCatalogue()) {
      return false;
    }
    if (a.isCatalogue()) {
      const auto& left = *a.catalogue();
      const auto& right = *b.catalogue();
      if (left.device != right.device || left.inode != right.inode || left.names != right.names) {
        return false;
      }
      for (std::size_t i = 0; i < left.items.size(); ++i) {
        const auto& li = left.items[i];
        const auto& ri = right.items[i];
        if (li.id != ri.id
            || li.offset != ri.offset
            || li.length != ri.length
            || li.type != ri.type
            || li.hidden != ri.hidden
            || li.symlink != ri.symlink
            || li.inodeHint != ri.inodeHint
            || a.brief(i).linksToDirectory != b.brief(i).linksToDirectory) {
          return false;
        }
      }
      return true;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (a[i].id != b[i].id || !sameEntry(a[i], b[i])) {
        return false;
      }
    }
    return true;
  }

  void closeEnumerator(GFileEnumerator* enumerator) {
    if (enumerator == nullptr || g_file_enumerator_is_closed(enumerator)) {
      return;
    }
    g_file_enumerator_close_async(
        enumerator, G_PRIORITY_DEFAULT, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer) {
          g_file_enumerator_close_finish(G_FILE_ENUMERATOR(source), result, nullptr);
        },
        nullptr
    );
  }

  struct NameHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
  };

  // Bounds blocking worker passes that run at once; later passes wait for a free worker. Main thread only.
  class LinkWorkers {
  public:
    // Returns false when its pass is no longer wanted. A started pass calls finished() once its worker returns.
    using Start = std::move_only_function<bool()>;
    using Drop = std::move_only_function<void()>;

    static LinkWorkers& shared() {
      static LinkWorkers workers;
      return workers;
    }

    static LinkWorkers& probes() {
      static LinkWorkers workers;
      return workers;
    }

    void run(Start start, Drop onDrop = {}) {
      if (m_waiting.size() >= kMaxWaitingLinkPasses) {
        auto evicted = std::move(m_waiting.front());
        m_waiting.pop_front();
        if (evicted.onDrop) {
          evicted.onDrop();
        }
      }
      m_waiting.push_back({.start = std::move(start), .onDrop = std::move(onDrop)});
      startWaiting();
    }

    void finished() {
      --m_running;
      startWaiting();
    }

  private:
    struct Pending {
      Start start;
      Drop onDrop;
    };

    void startWaiting() {
      while (m_running < kLinkWorkers && !m_waiting.empty()) {
        auto item = std::move(m_waiting.front());
        m_waiting.pop_front();
        if (item.start()) {
          ++m_running;
        }
      }
    }

    std::size_t m_running = 0;
    std::deque<Pending> m_waiting;
  };

  // Session IDs by child name. Published entries already carry both, so the table indexes them (4 bytes a slot)
  // and only keeps the names monitor events changed since that publication.
  class NameIds {
  public:
    void clear() {
      m_entries = {};
      m_slots.clear();
      m_changes.clear();
    }

    // The first entry of a name wins, like the scan that assigned the IDs.
    void index(const luciole::DirectoryEntries& entries) {
      m_entries = entries;
      m_changes.clear();
      m_slots.assign(entries.empty() ? 0 : std::bit_ceil(entries.size() * 2), kEmpty);
      for (std::uint32_t i = 0; i < entries.size(); ++i) {
        const auto slot = probe(entries.brief(i).name);
        if (m_slots[slot] == kEmpty) {
          m_slots[slot] = i;
        }
      }
    }

    std::optional<std::size_t> findIndex(std::string_view name) const {
      if (m_slots.empty()) {
        return std::nullopt;
      }
      const auto slot = m_slots[probe(name)];
      return slot == kEmpty ? std::nullopt : std::optional<std::size_t>(slot);
    }

    std::optional<std::uint64_t> find(std::string_view name) const {
      if (const auto changed = m_changes.find(name); changed != m_changes.end()) {
        return changed->second;
      }
      if (m_slots.empty()) {
        return std::nullopt;
      }
      const auto slot = m_slots[probe(name)];
      return slot == kEmpty ? std::nullopt : std::optional(m_entries.brief(slot).id);
    }

    bool changed(std::string_view name) const { return m_changes.contains(name); }

    // For unmonitored refreshes: preserves an entry's ID when name, kind and (if reported) file identity match.
    std::optional<std::uint64_t> findMatching(const luciole::DirectoryEntry& entry) const {
      if (m_slots.empty() || m_changes.contains(entry.name)) {
        return std::nullopt;
      }
      const auto slot = m_slots[probe(entry.name)];
      if (slot == kEmpty) {
        return std::nullopt;
      }
      const auto* previous = m_entries.known(slot);
      if (!previous || previous->type != entry.type || previous->symlink != entry.symlink) {
        return std::nullopt;
      }
      const auto oldId = previous->identity();
      const auto newId = entry.identity();
      if (oldId && newId) {
        return *oldId == *newId ? std::optional(previous->id) : std::nullopt;
      }
      return !oldId && !newId ? std::optional(previous->id) : std::nullopt;
    }

    std::optional<std::uint64_t>
    findMatchingCatalogue(std::string_view name, std::uint64_t inodeHint, luciole::FileType type, bool symlink) const {
      if (m_slots.empty() || m_changes.contains(name) || !m_entries.isCatalogue()) {
        return std::nullopt;
      }
      const auto slot = m_slots[probe(name)];
      if (slot == kEmpty) {
        return std::nullopt;
      }
      const auto& previous = m_entries.catalogue()->items[slot];
      const bool sameInode = (previous.inodeHint == 0 && inodeHint == 0)
          || (previous.inodeHint != 0 && inodeHint != 0 && previous.inodeHint == inodeHint);
      return sameInode && previous.type == type && previous.symlink == symlink ? std::optional(previous.id)
                                                                               : std::nullopt;
    }

    // The indexed entries were replaced by copies in the same order with the same names and IDs.
    void rebase(const luciole::DirectoryEntries& entries) {
      if (!m_slots.empty()) {
        m_entries = entries;
      }
    }

    // nullopt forgets the name.
    void set(std::string_view name, std::optional<std::uint64_t> id) {
      if (const auto changed = m_changes.find(name); changed != m_changes.end()) {
        changed->second = id;
      } else {
        m_changes.emplace(std::string(name), id);
      }
    }

    // Every name with an ID.
    void forEach(const std::function<void(std::string_view, std::uint64_t)>& visit) const {
      for (const auto slot : m_slots) {
        if (slot != kEmpty && !m_changes.contains(std::string_view(m_entries.brief(slot).name))) {
          visit(m_entries.brief(slot).name, m_entries.brief(slot).id);
        }
      }
      for (const auto& [name, id] : m_changes) {
        if (id) {
          visit(name, *id);
        }
      }
    }

  private:
    static constexpr std::uint32_t kEmpty = UINT32_MAX;

    // The slot holding `name`, or the empty slot where it would go.
    std::size_t probe(std::string_view name) const {
      const auto mask = m_slots.size() - 1;
      for (auto slot = NameHash{}(name)&mask;; slot = (slot + 1) & mask) {
        if (m_slots[slot] == kEmpty || m_entries.brief(m_slots[slot]).name == name) {
          return slot;
        }
      }
    }

    luciole::DirectoryEntries m_entries;
    std::vector<std::uint32_t> m_slots;
    std::unordered_map<std::string, std::optional<std::uint64_t>, NameHash, std::equal_to<>> m_changes;
  };
} // namespace

namespace {
  // A Recent item stands for its target file. Its folder is shown as context, and the time it was last used, which
  // Recent sorts by, is its access time.
  void readRecentItem(GFileInfo* info, luciole::DirectoryEntry& entry) {
    if (const auto used = luciole::infoUint64(info, kRecentModified)) {
      entry.details.accessedSeconds = used;
    }
    const char* target = luciole::infoString(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
    if (target == nullptr) {
      return;
    }
    try {
      auto location = luciole::Location::fromUri(target);
      const auto parent = location.parent();
      const auto path = parent ? parent->nativePath() : std::nullopt;
      entry.setParentDisplayName(path ? luciole::filenameDisplayText(*path) : "");
      entry.setShortcutTarget(std::move(location));
    } catch (const std::invalid_argument&) {
      // A malformed target leaves the item without a file to open; it is never guessed from its name.
    }
  }
} // namespace

namespace luciole {
  luciole::DirectoryEntry readEntry(
      GFileInfo* info, const std::shared_ptr<const luciole::Location>& folder, luciole::FileIconPool& icons, bool local,
      bool trashFolder
  ) {
    const char* name = g_file_info_get_name(info);
    DirectoryEntry entry{
        .id = 0,
        .place = EntryPlace::inFolder(folder),
        .name = name,
        .type = fileType(g_file_info_get_file_type(info)),
        .hidden = infoBoolean(info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN).value_or(false) || name[0] == '.',
        .symlink = readIsSymlink(info) != FALSE,
        .size = std::nullopt,
        .modifiedSeconds = std::nullopt,
        .access = readFileAccess(info),
    };
    entry.setDisplayName(g_file_info_get_display_name(info));
    if (entry.type == FileType::Shortcut) {
      if (const char* target = infoString(info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI)) {
        try {
          entry.setShortcutTarget(Location::fromUri(target));
        } catch (const std::invalid_argument&) {
          // A malformed provider target stays non-navigable; it is never guessed from display text.
        }
      }
    }
    entry.contentType = readContentType(info);
    entry.icon = local
        ? icons.getLocal(
              name, g_file_info_get_file_type(info), entry.contentType ? entry.contentType->c_str() : nullptr, *folder
          )
        : icons.get(info, *folder);
    if (trashFolder) {
      auto trash = readTrashInfo(info);
      entry.setParentDisplayName(trashOriginalParentText(trash));
      entry.setTrash(std::move(trash));
    }
    entry.details = readEntryMetadata(info);
    if (folder->isRecent()) {
      readRecentItem(info, entry);
    }
    entry.setIdentity(readFileIdentity(info));
    if (const auto size = infoUint64(info, G_FILE_ATTRIBUTE_STANDARD_SIZE); size && *size <= G_MAXINT64) {
      entry.size = size;
    }
    entry.contentRevision = readChangeRevision(info);
    entry.modifiedSeconds = infoUint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    // Unlike g_file_info_get_etag, absent on children GIO could not stat is not a programming error here.
    if (const char* etag = infoString(info, G_FILE_ATTRIBUTE_ETAG_VALUE); etag != nullptr) {
      entry.setEtag(etag);
    }
    return entry;
  }
} // namespace luciole

struct luciole::DirectorySession::State : std::enable_shared_from_this<State> {
  std::size_t entryLimit = 0;
  bool catalogueEnabled = false;
  guint factsIdle = 0;
  std::unordered_map<std::size_t, std::uint8_t> factsRequested;
  std::unordered_set<std::size_t> factsForced;
  std::deque<std::size_t> factsOrder;
  FileIconPool icons;
  struct Scan {
    CancelToken preparation;
    Fd mount;
    GioPtr<GCancellable> cancellable{g_cancellable_new()};
    GioPtr<GFileEnumerator> enumerator;
    std::vector<DirectoryEntry> entries;
    std::optional<BrowseCatalogue> catalogue;
    bool factsRunning = false;
    std::unordered_map<std::size_t, std::uint8_t> factsInFlight;
    GioPtr<GFile> parent;
    // Shared by every entry of the scan; each entry's location is this folder's child.
    std::shared_ptr<const Location> folder;
    // Local path of a native listing, and the names whose contents its sniffing pass still has to read.
    std::string path;
    std::shared_ptr<const std::vector<std::string>> sniff = std::make_shared<const std::vector<std::string>>();
    std::size_t sniffed = 0;
    std::chrono::milliseconds sniffInterval = kSniffPublishInterval;
    // A native listing's symlinks by index, and the indices of those that lead to folders.
    std::shared_ptr<const std::vector<std::pair<std::size_t, std::string>>> links =
        std::make_shared<const std::vector<std::pair<std::size_t, std::string>>>();
    std::unordered_set<std::size_t> directoryLinks;
    // The newest link pass; older ones may still wait or run, and their results are dropped.
    std::uint64_t linkPass = 0;
    // A local listing's folders by name, for the icon pass. Links get their icons from the link pass, which already
    // follows them, so a link to a hung mount blocks one worker rather than both.
    std::shared_ptr<const std::vector<std::string>> iconCandidates = std::make_shared<const std::vector<std::string>>();
    // How many candidates the icon pass has read, the names among them with an icon, and those icons, shared between
    // entries with equal ones.
    std::size_t iconsChecked = 0;
    std::unordered_set<std::string, NameHash, std::equal_to<>> iconNames;
    std::vector<SharedFileIcon> iconShared;
    std::chrono::milliseconds iconInterval = kIconSliceInterval;
    // Identities of this scan's entries by name; the published entries replace State::identities, and this table
    // is dropped then.
    std::unordered_map<std::string, std::uint64_t> identities;
    bool local = false;
    bool network = false;
    bool trash = false;
    bool silent = false;
    bool background = false;
    bool invalidateCatalogueFacts = false;
    bool matchByIdentity = false;
    std::optional<DirectoryStamp> stamp;
    DirectoryMetadata metadata;
    std::optional<FileError> accessError;
    std::optional<FileError> filesystemError;
    bool enumerating = true;
    bool accessPending = true;
    bool filesystemPending = true;
    std::chrono::steady_clock::time_point lastIncrementalPublish = std::chrono::steady_clock::now();
    std::chrono::milliseconds incrementalInterval = kIncrementalInitialInterval;
    std::size_t incrementalPublishedCount = 0;
    ~Scan() { closeEnumerator(enumerator.get()); }
  };

  struct Request {
    std::weak_ptr<State> state;
    std::shared_ptr<Scan> scan;
  };

  DirectorySnapshot snapshot;
  std::function<void()> changed;
  std::shared_ptr<Scan> scan;
  GioPtr<GFileMonitor> monitor;
  std::unique_ptr<NetworkListing> network;
  std::optional<CancelToken> monitorToken;
  bool monitorPending = false;
  NameIds identities;
  // A refresh can discover a new entry before its first addition notification arrives.
  std::unordered_set<std::uint64_t> unannouncedIds;
  bool haveListing = false;
  // Names in the published entries whose content type is still the name-based guess.
  std::unordered_set<std::string> unsniffed;
  std::uint64_t nextId = 1;
  IdResolver resolveId;
  LinkTargetCheck linksToDirectory;
  MediaFactsCheck mediaFacts;
  // Probed media facts by name; a rescan keeps them while the file's stamp is unchanged.
  struct MediaFact {
    FileType type = FileType::Unknown;
    InternedText contentType;
    std::optional<std::uint64_t> size;
    std::optional<std::uint64_t> modifiedSeconds;
    std::optional<ChangeRevision> contentRevision;
    std::shared_ptr<const EntryMedia> facts;

    static MediaFact stampOf(const DirectoryEntry& entry) {
      return {
          .type = entry.type,
          .contentType = entry.contentType,
          .size = entry.size,
          .modifiedSeconds = entry.modifiedSeconds,
          .contentRevision = entry.contentRevision,
          .facts = {}
      };
    }
    bool sameStamp(const MediaFact& other) const {
      return type == other.type
          && contentType == other.contentType
          && size == other.size
          && modifiedSeconds == other.modifiedSeconds
          && contentRevision == other.contentRevision;
    }
  };
  std::unordered_map<std::string, MediaFact, NameHash, std::equal_to<>> mediaByName;
  struct MediaRow {
    std::string name;
    MediaFact stamp;
    bool eligible = false;
  };
  struct MediaJob {
    std::string folder;
    std::vector<MediaRow> rows;
    MediaFactsCheck probe;
    CancelToken cancel;
  };
  std::unordered_map<std::size_t, std::uint64_t> mediaRequested;
  guint mediaIdle = 0;
  std::unordered_map<std::string, MediaFact, NameHash, std::equal_to<>> mediaPending;
  guint mediaPublishTimer = 0;
  std::chrono::milliseconds mediaPublishInterval{kMediaPublishInterval};
  bool mediaPublished = false;
  // The media pipeline outlives scan generations: rescans cancel the listing passes but keep pending requests and
  // in-flight probes, so churn cannot stall publication.
  bool mediaRunning = false;
  CancelToken mediaCancel;
  // Names of the published links that lead to folders. A rescan keeps them there until its own pass checks again.
  std::unordered_set<std::string, NameHash, std::equal_to<>> directoryLinkNames;
  // Icons that replace the listing's own: a link's target icon, a folder's custom icon. A rescan keeps them until its
  // own icon pass checks again.
  std::unordered_map<std::string, SharedFileIcon, NameHash, std::equal_to<>> iconOverrides;
  guint timer = 0;
  bool dirty = false;
  bool entriesAccessInvalidated = false;
  // Written files waiting for a patch; a full rescan requested by `dirty` covers them.
  std::unordered_set<std::string> monitorChangedChildren;
  bool monitorHasContentChange = false;
  bool networkFs = false;
  bool automount = false;
  bool sawUnmounted = false;
  bool remountOnUnmounted = false;
  std::uint8_t silentScanErrors = 0;
  std::optional<MountConfiguration> automountConfig;
  std::optional<FolderIdentity> folderIdentity;
  bool pollingActive = false;
  std::string probeUri;
  bool updatesDeferred = false;
  std::vector<std::uint64_t> visibleEntries;
  bool deferredRefresh = false;
  bool deferredInvalidateFacts = false;
  bool patchRunning = false;
  std::uint64_t patchSerial = 0;
  GioPtr<GCancellable> patchCancellable;
  DirectorySession::ProbePolicy probePolicy;
  std::optional<DirectoryStamp> lastStamp;
  bool stampSupported = true;
  bool stampNonAuthoritative = false;
  NameFingerprint namesFingerprint;
  bool namesFingerprintValid = false;
  std::chrono::steady_clock::time_point lastChecked;
  std::chrono::steady_clock::time_point scanStarted;
  std::chrono::steady_clock::time_point lastPublished;
  std::chrono::milliseconds lastScanDuration{0};

  ~State() { stop(); }

  bool monitored() const { return monitor != nullptr && !networkFs && !automount; }

  bool needsProbe() const {
    if (!snapshot.location || network || snapshot.location->isAdmin() || snapshot.location->isNetworkDiscovery()) {
      return false;
    }
    return !monitored();
  }

  bool hasProbeChildren() const {
    if (snapshot.status != DirectoryStatus::Ready || snapshot.entries.empty()) {
      return false;
    }
    return !snapshot.entries.isCatalogue() || !visibleEntries.empty() || !factsOrder.empty();
  }

  bool canProbe() const {
    return pollingActive
        && !updatesDeferred
        && !monitorPending
        && needsProbe()
        && snapshot.status == DirectoryStatus::Ready
        && (!scan || !scan->enumerating)
        && !patchRunning;
  }

  struct ProbeCoordinator;
  void syncProbe(bool kickImmediate = false);
  void unregisterProbe();
  void notifyProbeActivity();

  void stopProbe() { unregisterProbe(); }

  void updateStamp(const DirectoryStamp& stamp) {
    if (probePolicy.forceStaticStamp) {
      stampSupported = true;
      lastStamp = staticDirectoryStamp();
    } else if (probePolicy.forceUnstamped) {
      stampSupported = false;
      stampNonAuthoritative = false;
      lastStamp.reset();
    } else {
      stampSupported = stamp.usable();
      if (stampSupported) {
        if (lastStamp && *lastStamp != stamp) {
          stampNonAuthoritative = false;
        }
        lastStamp = stamp;
      } else {
        stampNonAuthoritative = false;
        lastStamp.reset();
      }
    }
    syncProbe();
  }

  const NameFingerprint& currentNamesFingerprint() {
    if (!namesFingerprintValid) {
      namesFingerprint = computeNamesFingerprint(snapshot.entries);
      namesFingerprintValid = true;
    }
    return namesFingerprint;
  }

  std::vector<std::string> collectProbeChildNames() const {
    std::vector<std::string> names;
    if (snapshot.status != DirectoryStatus::Ready || snapshot.entries.empty()) {
      return names;
    }
    std::unordered_set<std::string> seen;
    const auto addEntry = [&](const DirectoryEntry& entry) {
      if (names.size() >= kMaxVisibleProbeEntries || entry.name.empty()) {
        return;
      }
      if (seen.insert(entry.name).second) {
        names.push_back(entry.name);
      }
    };
    if (!visibleEntries.empty()) {
      std::unordered_set<std::uint64_t> wanted(visibleEntries.begin(), visibleEntries.end());
      for (std::size_t i = 0; i < snapshot.entries.size() && names.size() < kMaxVisibleProbeEntries; ++i) {
        if (wanted.contains(snapshot.entries.brief(i).id)) {
          if (const auto* known = snapshot.entries.known(i)) {
            addEntry(*known);
          }
        }
      }
      if (!names.empty()) {
        return names;
      }
    }
    if (snapshot.entries.isCatalogue()) {
      for (const auto index : factsOrder) {
        if (names.size() >= kMaxVisibleProbeEntries) {
          break;
        }
        if (const auto* known = snapshot.entries.known(index)) {
          addEntry(*known);
        }
      }
      return names;
    }
    for (std::size_t i = 0; i < snapshot.entries.size() && names.size() < kMaxVisibleProbeEntries; ++i) {
      addEntry(snapshot.entries[i]);
    }
    return names;
  }

  void handleProbeResult(
      ProbeStatus status, const std::optional<DirectoryStamp>& stamp, std::optional<std::uint64_t> observedDevice,
      const std::vector<ChildObservation>& observations, bool enumerated, bool enumerationComplete,
      const NameFingerprint& enumeratedFingerprint, bool& detectedChange, bool& stampChanged,
      bool& nonAuthoritativeStamp
  ) {
    const auto now = std::chrono::steady_clock::now();
    lastChecked = now;
    if (status == ProbeStatus::Unmounted || status == ProbeStatus::Failed) {
      return;
    }
    remountOnUnmounted = false;
    const bool wasUnmounted = std::exchange(sawUnmounted, false);
    const bool deviceChanged =
        automount && observedDevice && folderIdentity && *observedDevice != folderIdentity->device;
    // A successful stat cannot vouch for a failed directory read. Only a completed listing clears its backoff.
    if (wasUnmounted || deviceChanged || silentScanErrors != 0) {
      stampNonAuthoritative = false;
      detectedChange = true;
      if (stamp && stamp->usable()) {
        stampChanged = true;
      }
      begin(true, silentScanErrors != 0);
      return;
    }
    bool stampMatched = false;
    if (!probePolicy.forceUnstamped && stamp && stamp->usable()) {
      if (!lastStamp) {
        lastStamp = *stamp;
      } else if (*stamp != *lastStamp) {
        stampNonAuthoritative = false;
        detectedChange = true;
        stampChanged = true;
        begin(true);
        return;
      } else {
        stampMatched = true;
      }
    } else if (stamp && !probePolicy.forceStaticStamp) {
      stampSupported = false;
      stampNonAuthoritative = false;
      lastStamp.reset();
    }
    if (snapshot.status != DirectoryStatus::Ready || (scan && scan->enumerating) || patchRunning) {
      return;
    }
    const bool canCompareFingerprint = enumerated
        && enumerationComplete
        && (entryLimit == 0
            || snapshot.entries.size() < entryLimit
            || enumeratedFingerprint.count < snapshot.entries.size());
    if (canCompareFingerprint && enumeratedFingerprint != currentNamesFingerprint()) {
      if (stampMatched) {
        stampNonAuthoritative = true;
        nonAuthoritativeStamp = true;
      }
      detectedChange = true;
      begin(true);
      return;
    }
    if (observations.empty()) {
      return;
    }
    std::vector<std::string> changedNames;
    bool structural = false;
    for (const auto& obs : observations) {
      const auto idx = identities.findIndex(obs.name);
      if (!idx || *idx >= snapshot.entries.size()) {
        continue;
      }
      const auto* known = snapshot.entries.known(*idx);
      if (!known) {
        continue;
      }
      if (childObservationChanged(*known, obs, structural)) {
        changedNames.push_back(obs.name);
      }
    }
    if (changedNames.empty()) {
      return;
    }
    detectedChange = true;
    if (structural || changedNames.size() > kMaxIncrementalBatch) {
      begin(true);
    } else {
      beginPatch(std::move(changedNames), true);
    }
  }

  void forceRefreshFacts(const std::vector<std::size_t>& indices) {
    if (!scan || scan->enumerating || snapshot.status != DirectoryStatus::Ready || !snapshot.entries.isCatalogue()) {
      return;
    }
    for (const auto index : indices) {
      if (index >= snapshot.entries.size()) {
        continue;
      }
      const auto* known = snapshot.entries.known(index);
      if (!known) {
        continue;
      }
      factsForced.insert(index);
      factsRequested[index] |= known->queriedDetails;
    }
    if (!updatesDeferred) {
      scheduleFacts();
    }
  }

  void flushDeferredUpdates() {
    if (updatesDeferred) {
      return;
    }
    const bool hadDirty = dirty;
    const bool hadRefresh = std::exchange(deferredRefresh, false);
    const bool hadInvalidateFacts = std::exchange(deferredInvalidateFacts, false);
    if (hadDirty) {
      if (!scan || !scan->enumerating) {
        begin(snapshot.status == DirectoryStatus::Ready, true, true);
      }
      return;
    }
    if (hadRefresh) {
      if (scan && scan->enumerating) {
        dirty = true;
      } else if (snapshot.status == DirectoryStatus::Ready) {
        begin(true, hadInvalidateFacts);
      } else if (snapshot.status == DirectoryStatus::Error) {
        begin(false);
      }
      return;
    }
    if (!factsForced.empty()) {
      prepareFacts();
    }
    syncProbe();
  }

  void notify() const {
    // A callback may replace itself, navigate, cancel, or destroy its session.
    const auto callback = changed;
    if (callback) {
      callback();
    }
  }

  void requestFacts(std::size_t index, std::uint64_t id, std::uint8_t details) {
    if ((details & EntryDetails::Media) != 0) {
      // The media pipeline handles churn and rescans itself; only fact queries stay gated below. A media-only
      // request still falls through so catalogue rows queue the base facts the probe needs.
      if (index < snapshot.entries.size() && snapshot.entries.brief(index).id == id) {
        requestMedia(index, id);
      }
      details = static_cast<std::uint8_t>(details & ~EntryDetails::Media);
    }
    if (snapshot.status != DirectoryStatus::Ready
        || !snapshot.entries.isCatalogue()
        || index >= snapshot.entries.size()
        || snapshot.entries.brief(index).id != id
        || factsRequested.size() >= 1024) {
      return;
    }
    const auto* known = snapshot.entries.known(index);
    if (known && (known->metadataFailed || (known->queriedDetails & details) == details)) {
      return;
    }
    if (scan) {
      const auto inFlight = scan->factsInFlight.find(index);
      if (inFlight != scan->factsInFlight.end() && (inFlight->second & details) == details) {
        return;
      }
    }
    factsRequested[index] |= details;
    scheduleFacts();
  }

  void scheduleFacts() {
    if (factsRequested.empty() || factsIdle != 0 || !scan || dirty || scan->enumerating || scan->factsRunning) {
      return;
    }
    factsIdle = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
          if (const auto state = static_cast<std::weak_ptr<State>*>(data)->lock()) {
            state->factsIdle = 0;
            state->prepareFacts();
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
  }

  void prepareFacts() {
    if (!scan
        || dirty
        || scan->enumerating
        || scan->factsRunning
        || factsRequested.empty()
        || !snapshot.entries.isCatalogue()) {
      return;
    }
    struct Job {
      DirectoryEntries entries;
      std::shared_ptr<const Location> folder;
      bool network = false;
      std::vector<std::pair<std::size_t, std::uint8_t>> requests;
      std::unordered_map<std::size_t, std::uint8_t> forcedRequests;
      std::vector<std::pair<std::size_t, DirectoryEntry>> facts;
      CatalogueValidation validation;
    };
    auto job = std::make_unique<Job>();
    job->entries = snapshot.entries;
    job->folder = scan->folder;
    job->network = scan->network;
    for (auto it = factsRequested.begin(); it != factsRequested.end() && job->requests.size() < 128;) {
      if (updatesDeferred && factsForced.contains(it->first)) {
        ++it;
        continue;
      }
      auto [index, details] = *it;
      it = factsRequested.erase(it);
      const bool forced = factsForced.erase(index) != 0;
      if (index >= snapshot.entries.size()) {
        continue;
      }
      if (const auto* known = snapshot.entries.known(index)) {
        if (!forced && (known->metadataFailed || (known->queriedDetails & details) == details)) {
          continue;
        }
        details |= known->queriedDetails;
      }
      if (forced) {
        job->forcedRequests[index] = details;
      }
      job->requests.emplace_back(index, details);
      scan->factsInFlight[index] = details;
    }
    if (job->requests.empty()) {
      return;
    }
    scan->factsRunning = true;
    auto* task = g_task_new(
        nullptr, scan->cancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock(); state && state->scan == request->scan) {
            request->scan->factsRunning = false;
            if (state->dirty) {
              state->requeueFacts();
              return;
            }
            request->scan->factsInFlight.clear();
            if (state->snapshot.entries.sameCatalogue(job.entries)) {
              if (job.validation.parentChanged || !job.validation.changed.empty()) {
                if (state->updatesDeferred) {
                  if (job.validation.parentChanged) {
                    state->dirty = true;
                  } else {
                    state->deferredRefresh = true;
                  }
                  if (!job.forcedRequests.empty()) {
                    state->deferredInvalidateFacts = true;
                  }
                  return;
                }
                if (job.validation.parentChanged) {
                  state->identities.clear();
                } else {
                  for (const auto index : job.validation.changed) {
                    state->identities.set(job.entries.brief(index).name, std::nullopt);
                  }
                }
                state->begin();
                return;
              }
              if (state->updatesDeferred && !job.forcedRequests.empty()) {
                for (const auto& [index, details] : job.forcedRequests) {
                  state->factsForced.insert(index);
                  state->factsRequested[index] |= details;
                }
                std::erase_if(job.facts, [&](const auto& pair) { return job.forcedRequests.contains(pair.first); });
                if (job.facts.empty()) {
                  return;
                }
              }
              for (const auto& [index, entry] : job.facts) {
                std::erase(state->factsOrder, index);
                state->factsOrder.push_back(index);
              }
              while (state->factsOrder.size() > 1024) {
                state->factsOrder.pop_front();
              }
              std::unordered_map<std::size_t, DirectoryEntry> fresh;
              for (auto& [index, entry] : job.facts) {
                state->retainMedia(entry);
                const auto icon = state->iconOverrides.find(entry.name);
                if (icon != state->iconOverrides.end() && (entry.symlink || entry.type == FileType::Directory)) {
                  entry.icon = icon->second;
                }
                fresh.emplace(index, std::move(entry));
              }
              std::vector<std::pair<std::size_t, DirectoryEntry>> retained;
              retained.reserve(state->factsOrder.size());
              for (const auto index : state->factsOrder) {
                if (auto found = fresh.find(index); found != fresh.end()) {
                  retained.emplace_back(index, std::move(found->second));
                } else if (const auto* entry = state->snapshot.entries.known(index)) {
                  retained.emplace_back(index, *entry);
                }
              }
              state->snapshot.entries = state->snapshot.entries.withFacts(std::move(retained));
              state->identities.rebase(state->snapshot.entries);
              state->notify();
            }
            // The observer can navigate, replace the scan or destroy its session.
            if (state->scan == request->scan) {
              state->prepareFacts();
              state->prepareMedia();
            }
          }
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    g_task_set_task_data(task, job.release(), [](gpointer data) { delete static_cast<Job*>(data); });
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<Job*>(data);
      FileIconPool icons;
      const auto path = job.folder->nativePath();
      icons.setLocalFolder(path ? path->c_str() : nullptr);
      for (const auto& [index, details] : job.requests) {
        if (g_cancellable_is_cancelled(cancellable) != FALSE) {
          break;
        }
        const auto brief = job.entries.brief(index);
        const auto file = gioFile(job.folder->child(std::string(brief.name)));
        const auto attributes = browseAttributes(details, job.network);
        const GioPtr<GFileInfo> info(
            g_file_query_info(file.get(), attributes.c_str(), G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, nullptr)
        );
        DirectoryEntry entry;
        if (info) {
          entry = readEntry(info.get(), job.folder, icons, true, false);
        } else {
          entry.place = EntryPlace::inFolder(job.folder);
          entry.name = brief.name;
          entry.setDisplayName(std::string(brief.displayName));
          entry.type = brief.type;
          entry.symlink = brief.symlink;
          entry.hidden = brief.hidden;
        }
        entry.id = brief.id;
        entry.metadataPending = false;
        entry.metadataFailed = !info;
        entry.queriedDetails = info ? details : EntryDetails::All;
        job.facts.emplace_back(index, std::move(entry));
      }
      std::vector<std::size_t> rows;
      rows.reserve(job.requests.size());
      for (const auto& [index, details] : job.requests) {
        rows.push_back(index);
      }
      job.validation = validateCatalogueRows(*job.entries.catalogue(), rows, cancellable);
      if (job.validation.unavailable) {
        for (auto& [index, entry] : job.facts) {
          entry.metadataFailed = true;
          entry.queriedDetails = EntryDetails::All;
        }
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  void requestMedia(std::size_t index, std::uint64_t id) {
    if (!mediaFacts || mediaRequested.size() >= 1024) {
      return;
    }
    const auto* known = snapshot.entries.known(index);
    if (known && (known->metadataFailed || (known->queriedDetails & EntryDetails::Media) != 0)) {
      return;
    }
    mediaRequested[index] = id;
    queueMedia();
  }

  void queueMedia() {
    if (mediaRequested.empty() || mediaIdle != 0 || mediaRunning) {
      return;
    }
    mediaIdle = g_idle_add_full(
        G_PRIORITY_DEFAULT_IDLE,
        [](gpointer data) -> gboolean {
          if (const auto state = static_cast<std::weak_ptr<State>*>(data)->lock()) {
            state->mediaIdle = 0;
            state->prepareMedia();
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
  }

  void prepareMedia() {
    // Churn and rescans must not gate probing: the probe revalidates the file's stamps and publication
    // revalidates by name, so batches build and publish through both.
    if (mediaRunning || mediaRequested.empty() || snapshot.status != DirectoryStatus::Ready || !snapshot.location) {
      return;
    }
    const GString folderPath(g_file_get_path(gioFile(*snapshot.location).get()));
    const bool local = folderPath != nullptr;
    auto job =
        std::make_unique<MediaJob>(local ? folderPath.get() : "", std::vector<MediaRow>{}, mediaFacts, mediaCancel);
    std::unordered_map<std::size_t, std::uint64_t> waiting;
    while (!mediaRequested.empty() && job->rows.size() < kMediaBatch) {
      const auto found = mediaRequested.begin();
      const auto [index, id] = *found;
      mediaRequested.erase(found);
      if (index >= snapshot.entries.size() || snapshot.entries.brief(index).id != id) {
        continue;
      }
      const auto* known = snapshot.entries.known(index);
      if (!known) {
        // A catalogue row waits for its basic facts to name its content type.
        waiting.emplace(index, id);
        continue;
      }
      if ((known->queriedDetails & EntryDetails::Media) != 0) {
        continue;
      }
      MediaRow row;
      row.name = known->name;
      row.stamp = MediaFact::stampOf(*known);
      row.eligible = local && hasMedia(*known);
      if (const auto pending = mediaPending.find(row.name);
          pending != mediaPending.end() && pending->second.sameStamp(row.stamp)) {
        continue;
      }
      if (const auto cached = mediaByName.find(row.name);
          row.eligible && cached != mediaByName.end() && cached->second.sameStamp(row.stamp)) {
        row.stamp.facts = cached->second.facts;
      }
      job->rows.push_back(std::move(row));
    }
    for (const auto& [index, id] : waiting) {
      mediaRequested.emplace(index, id);
    }
    if (job->rows.empty()) {
      return;
    }
    const bool probes =
        std::ranges::any_of(job->rows, [](const MediaRow& row) { return row.eligible && !row.stamp.facts; });
    if (!probes) {
      mediaRead(*job);
      return;
    }
    mediaRunning = true;
    auto* task = g_task_new(
        nullptr, gioCancellable(mediaCancel),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          auto& job = *static_cast<MediaJob*>(g_task_get_task_data(G_TASK(result)));
          // stopMedia() replaces the token; rescans keep it and let in-flight probes publish.
          if (const auto state = request->state.lock();
              state && gioCancellable(state->mediaCancel) == g_task_get_cancellable(G_TASK(result))) {
            state->mediaRead(job);
          }
        },
        new Request{.state = weak_from_this(), .scan = {}}
    );
    g_task_set_task_data(task, job.release(), [](gpointer data) { delete static_cast<MediaJob*>(data); });
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<MediaJob*>(data);
      const std::string_view separator = job.folder.ends_with('/') ? "" : "/";
      // The icon pass's filesystem check: network folders answer completed unknowns without probing.
      const bool network = networkFilesystem(job.folder);
      for (auto& row : job.rows) {
        if (g_cancellable_is_cancelled(cancellable) != FALSE) {
          break;
        }
        if (!network && row.eligible && !row.stamp.facts) {
          auto facts =
              job.probe(std::string(job.folder).append(separator).append(row.name), *row.stamp.contentType, job.cancel);
          if (facts != EntryMedia{}) {
            row.stamp.facts = std::make_shared<const EntryMedia>(std::move(facts));
          }
        }
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  static bool hasMedia(const DirectoryEntry& entry) {
    const std::string_view type = entry.contentType.value_or("");
    return !entry.metadataFailed
        && !entry.symlink
        && entry.type == FileType::Regular
        && (type.starts_with("image/") || type.starts_with("video/") || type.starts_with("audio/"));
  }

  static void applyMedia(DirectoryEntry& entry, const std::shared_ptr<const EntryMedia>& facts) {
    entry.media = facts;
    entry.queriedDetails = static_cast<std::uint8_t>(entry.queriedDetails | EntryDetails::Media);
  }

  // Answers a freshly read entry that needs no probe, so unchanged files keep their facts across rescans and changed
  // ones are probed again. Pinned by testMediaFactsLifecycle.
  void retainMedia(DirectoryEntry& entry) const {
    if (!mediaFacts) {
      return;
    }
    // A forced catalogue query carries over the bits of the facts it replaces.
    entry.queriedDetails = static_cast<std::uint8_t>(entry.queriedDetails & ~EntryDetails::Media);
    if (!hasMedia(entry)) {
      applyMedia(entry, nullptr);
    } else if (
        const auto cached = mediaByName.find(entry.name);
        cached != mediaByName.end() && cached->second.sameStamp(MediaFact::stampOf(entry))
    ) {
      applyMedia(entry, cached->second.facts);
    }
  }

  // Abandons every request and probe; the replaced token marks their completions as stale.
  void stopMedia() {
    mediaCancel.cancel();
    mediaCancel = CancelToken();
    if (mediaIdle != 0) {
      g_source_remove(std::exchange(mediaIdle, 0));
    }
    if (mediaPublishTimer != 0) {
      g_source_remove(std::exchange(mediaPublishTimer, 0));
    }
    mediaRequested.clear();
    mediaPending.clear();
    mediaPublishInterval = kMediaPublishInterval;
    mediaPublished = false;
    mediaRunning = false;
  }

  void mediaRead(MediaJob& job) {
    mediaRunning = false;
    // Publication matches by name and stamp; rescans reorder the listing, so completed batches accumulate until a
    // coalesced publish runs.
    for (const auto& row : job.rows) {
      // Empty answers finish this listing but must retry after refresh (testMediaFactsLifecycle).
      if (row.stamp.facts) {
        mediaByName.insert_or_assign(row.name, row.stamp);
      }
      mediaPending.insert_or_assign(row.name, row.stamp);
    }
    const bool more = !mediaRequested.empty();
    queueMedia();
    if (!more || (!mediaPublished && !mediaPending.empty())) {
      publishMedia();
      if (!more) {
        mediaPublishInterval = kMediaPublishInterval;
        mediaPublished = false;
      }
    } else {
      scheduleMediaPublish();
    }
  }

  void publishMedia() {
    if (mediaPublishTimer != 0) {
      g_source_remove(std::exchange(mediaPublishTimer, 0));
    }
    if (mediaPending.empty()) {
      return;
    }
    mediaPublished = true;
    const bool catalogue = snapshot.entries.isCatalogue();
    const auto matchingRow = [&](const DirectoryEntry& entry) -> const MediaFact* {
      const auto found = mediaPending.find(entry.name);
      // Even a blank answer can mask a replacement file (testPendingMediaReplacement).
      return found != mediaPending.end() && found->second.sameStamp(MediaFact::stampOf(entry)) ? &found->second
                                                                                               : nullptr;
    };
    bool touched = false;
    if (catalogue) {
      std::vector<std::pair<std::size_t, DirectoryEntry>> facts;
      for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
        if (const auto* known = snapshot.entries.known(i)) {
          auto entry = *known;
          if (const auto* row = matchingRow(entry)) {
            applyMedia(entry, row->facts);
            touched = true;
          }
          facts.emplace_back(i, std::move(entry));
        }
      }
      if (touched) {
        snapshot.entries = snapshot.entries.withFacts(std::move(facts));
      }
    } else {
      std::vector<DirectoryEntry> entries(snapshot.entries.begin(), snapshot.entries.end());
      for (auto& entry : entries) {
        if (const auto* row = matchingRow(entry)) {
          applyMedia(entry, row->facts);
          touched = true;
        }
      }
      if (touched) {
        snapshot.entries = std::move(entries);
      }
    }
    mediaPending.clear();
    if (touched) {
      identities.rebase(snapshot.entries);
      notify();
    }
  }

  void scheduleMediaPublish() {
    if (mediaPublishTimer != 0 || mediaPending.empty()) {
      return;
    }
    mediaPublishTimer = g_timeout_add_full(
        G_PRIORITY_DEFAULT_IDLE, static_cast<guint>(mediaPublishInterval.count()),
        [](gpointer data) -> gboolean {
          if (const auto state = static_cast<std::weak_ptr<State>*>(data)->lock()) {
            state->mediaPublishTimer = 0;
            state->publishMedia();
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
    mediaPublishInterval = std::min(2 * mediaPublishInterval, kMaxMediaPublishInterval);
  }

  DirectorySnapshot withSearchMedia(DirectorySnapshot search) const {
    // Results arrive already answered; only probed facts are worth copying them for.
    if (!snapshot.location || mediaByName.empty()) {
      return search;
    }
    const auto folder = *snapshot.location;
    std::unordered_map<std::string_view, const DirectoryEntry*, NameHash, std::equal_to<>> listed;
    for (std::size_t index = 0; index < snapshot.entries.size(); ++index) {
      if (const auto* known = snapshot.entries.known(index)) {
        listed.emplace(known->name, known);
      }
    }
    auto entries = std::vector<DirectoryEntry>(search.entries.begin(), search.entries.end());
    for (auto& entry : entries) {
      entry.queriedDetails = static_cast<std::uint8_t>(entry.queriedDetails | EntryDetails::Media);
      const auto found = entry.location().parent() == folder ? listed.find(entry.name) : listed.end();
      const auto* known = found != listed.end() ? found->second : nullptr;
      if (known
          && known->media
          && known->type == entry.type
          && known->size == entry.size
          && known->modifiedSeconds == entry.modifiedSeconds) {
        entry.media = known->media;
      }
    }
    search.entries = std::move(entries);
    return search;
  }

  // Row indices still refer to the published catalogue until a different listing replaces it.
  void requeueFacts() {
    for (const auto& [index, details] : scan->factsInFlight) {
      factsRequested[index] |= details;
      factsForced.insert(index);
    }
    scan->factsInFlight.clear();
  }

  void stopScan(bool preserveFacts = false) {
    if (scan) {
      scan->preparation.cancel();
    }
    ++patchSerial;
    patchRunning = false;
    if (patchCancellable) {
      g_cancellable_cancel(patchCancellable.get());
      patchCancellable.reset();
    }
    if (factsIdle != 0) {
      g_source_remove(std::exchange(factsIdle, 0));
    }
    if (!preserveFacts) {
      factsRequested.clear();
      factsForced.clear();
      factsOrder.clear();
    } else if (scan) {
      requeueFacts();
    }
    // Media requests and probes intentionally survive: a rescan keeps the location, and pending cells must not
    // wait on a pipeline a churn cycle wiped. stop() ends them.
    if (timer != 0) {
      g_source_remove(std::exchange(timer, 0));
    }
    if (scan) {
      g_cancellable_cancel(scan->cancellable.get());
      scan.reset();
    }
    dirty = false;
    monitorChangedChildren.clear();
    monitorHasContentChange = false;
  }

  void stop() {
    if (network) {
      network->setChangedCallback({});
      network.reset();
    }
    stopProbe();
    stopScan();
    unannouncedIds.clear();
    haveListing = false;
    stopMedia();
    if (monitorToken) {
      monitorToken->cancel();
    }
    monitorPending = false;
    if (monitor) {
      g_file_monitor_cancel(monitor.get());
      monitor.reset();
    }
  }

  void invalidateMetadata(bool loading) {
    snapshot.metadata = {};
    snapshot.metadataLoading = loading;
    snapshot.accessError.reset();
    snapshot.filesystemError.reset();
    if (!entriesAccessInvalidated && !snapshot.entries.empty()) {
      if (snapshot.entries.isCatalogue()) {
        snapshot.entries = snapshot.entries.withoutFacts();
      } else {
        std::vector<DirectoryEntry> entries(snapshot.entries.begin(), snapshot.entries.end());
        for (auto& entry : entries) {
          entry.access = {};
        }
        snapshot.entries = std::move(entries);
      }
      identities.rebase(snapshot.entries);
      entriesAccessInvalidated = true;
    }
  }

  void publishMetadata() {
    snapshot.metadata = scan->metadata;
    snapshot.metadataLoading = scan->accessPending || scan->filesystemPending;
    snapshot.accessError = scan->accessError;
    snapshot.filesystemError = scan->filesystemError;
  }

  void metadataCompleted() {
    if (!dirty && !scan->enumerating && snapshot.status == DirectoryStatus::Ready) {
      if (scan->silent) {
        if (scan->accessPending || scan->filesystemPending) {
          return;
        }
        if (snapshot.metadata == scan->metadata
            && snapshot.accessError == scan->accessError
            && snapshot.filesystemError == scan->filesystemError
            && !snapshot.metadataLoading) {
          return;
        }
      }
      publishMetadata();
      notify();
    }
  }

  void queryMetadata() {
    const auto file = gioFile(*snapshot.location);
    g_file_query_info_async(
        file.get(), kFolderMetadataAttributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_DEFAULT,
        scan->cancellable.get(),
        [](GObject* source, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          GError* error = nullptr;
          const GioPtr<GFileInfo> info(g_file_query_info_finish(G_FILE(source), result, &error));
          if (const auto state = request->state.lock();
              state && state->scan == request->scan && request->scan->accessPending) {
            request->scan->accessPending = false;
            if (info) {
              request->scan->metadata.access = readFileAccess(info.get());
              // Native listings capture their baseline stamp via statx (same syscall as probes) so mixed-precision
              // FUSE drivers never produce a one-time GIO-vs-statx mismatch.
              if (!request->scan->local || !request->scan->stamp) {
                request->scan->stamp = readInfoStamp(info.get(), request->scan->local);
                if (!request->scan->enumerating) {
                  state->updateStamp(*request->scan->stamp);
                }
              }
            } else if (error != nullptr) {
              request->scan->accessError = fileError(*error);
            }
            // GVfs serializes administrator authorization, so the filesystem request waits for access facts.
            if (request->scan->folder->isAdmin()) {
              if (info) {
                state->queryFilesystem();
              } else {
                request->scan->filesystemPending = false;
                request->scan->filesystemError = request->scan->accessError;
              }
            }
            state->metadataCompleted();
          }
          g_clear_error(&error);
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    if (!scan->folder->isAdmin()) {
      queryFilesystem();
    }
  }

  void queryFilesystem() {
    const auto file = gioFile(*snapshot.location);
    g_file_query_filesystem_info_async(
        file.get(), kFilesystemAttributes, G_PRIORITY_DEFAULT, scan->cancellable.get(),
        [](GObject* source, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          GError* error = nullptr;
          const GioPtr<GFileInfo> info(g_file_query_filesystem_info_finish(G_FILE(source), result, &error));
          if (const auto state = request->state.lock();
              state && state->scan == request->scan && request->scan->filesystemPending) {
            request->scan->filesystemPending = false;
            if (info) {
              request->scan->metadata.filesystem = readFilesystemInfo(info.get());
            } else if (error != nullptr) {
              request->scan->filesystemError = fileError(*error);
            }
            state->metadataCompleted();
          }
          g_clear_error(&error);
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
  }

  void schedule() {
    if (updatesDeferred) {
      dirty = true;
      return;
    }
    if (timer != 0) {
      return;
    }
    // A folder that changes continuously is rescanned at most every other scan duration, so scanning cannot
    // consume the whole main thread. For active writes in large directories, coalesce into a single leading-edge
    // window before patching modified children in place, without restarting the timer on further writes.
    auto delay = std::clamp(2 * lastScanDuration, kMonitorDelay, kMaxMonitorDelay);
    if (monitorHasContentChange) {
      delay = std::max(delay, kMonitorWriteDelay);
    }
    timer = g_timeout_add_full(
        G_PRIORITY_DEFAULT, static_cast<guint>(delay.count()),
        [](gpointer data) -> gboolean {
          if (const auto state = static_cast<std::weak_ptr<State>*>(data)->lock()) {
            state->timer = 0;
            if (state->updatesDeferred) {
              state->dirty = true;
            } else if (!state->dirty && !state->monitorChangedChildren.empty()) {
              state->patchChangedChildren();
            } else {
              state->begin(state->snapshot.status == DirectoryStatus::Ready, true, true);
            }
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
  }

  void patchChangedChildren() {
    if (patchRunning) {
      return; // applyInPlacePatch() schedules the waiting names.
    }
    // Writes also change the free space, which a rescan would have refreshed.
    if (!scan->filesystemPending) {
      scan->filesystemPending = true;
      scan->filesystemError.reset();
      queryFilesystem();
    }
    std::vector<std::string> names(monitorChangedChildren.begin(), monitorChangedChildren.end());
    monitorChangedChildren.clear();
    monitorHasContentChange = false;
    beginPatch(std::move(names), true);
  }

  void monitorChanged(GFile* file, GFile* other, GFileMonitorEvent event) {
    // Identities are keyed by child name; events about the folder itself or other locations name no child.
    const auto folder = gioFile(*snapshot.location);
    const auto childName = [&](GFile* child) {
      return GString(g_file_has_parent(child, folder.get()) != FALSE ? g_file_get_basename(child) : nullptr);
    };
    const auto name = childName(file);
    // For large directories, non-structural single-child content changes (e.g. active recordings) patch
    // only the changed child(ren) in place after a bounded coalesce window instead of rescanning the
    // entire directory on every write chunk.
    const bool isNonStructuralChildEvent = name != nullptr
        && std::string_view(name.get()) != ".hidden"
        && (event == G_FILE_MONITOR_EVENT_CHANGED || event == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT);
    if (isNonStructuralChildEvent
        && snapshot.status == DirectoryStatus::Ready
        && snapshot.entries.size() > kLargeDirPatchThreshold
        && !dirty
        && !updatesDeferred
        // A running scan may have read the child already, and a discarded one still owes its full rescan.
        && scan
        && !scan->enumerating) {
      const auto idx = identities.findIndex(name.get());
      if (idx && *idx < snapshot.entries.size()) {
        const auto brief = snapshot.entries.brief(*idx);
        const bool canPatch = !brief.symlink
            && !snapshot.location->isRecent()
            && !snapshot.location->isAdmin()
            && !snapshot.location->isNetworkDiscovery()
            && (monitorChangedChildren.size() < kMaxIncrementalBatch || monitorChangedChildren.contains(name.get()));
        if (canPatch) {
          monitorChangedChildren.emplace(name.get());
          if (event == G_FILE_MONITOR_EVENT_CHANGED) {
            monitorHasContentChange = true;
          }
          schedule();
          return;
        }
      }
    }
    if (!monitorChangedChildren.empty()) {
      // The rescan covers the waiting writes and must not sit out their longer delay.
      monitorChangedChildren.clear();
      monitorHasContentChange = false;
      if (timer != 0) {
        g_source_remove(std::exchange(timer, 0));
      }
    }
    // Same-directory renames transfer the source identity. A first addition can
    // acknowledge an entry a refresh already discovered; replacements and
    // delete/create sequences still get a new identity at the same name.
    if (event == G_FILE_MONITOR_EVENT_RENAMED && other != nullptr) {
      const auto id = name ? identities.find(name.get()) : std::nullopt;
      if (name) {
        if (id) {
          unannouncedIds.erase(*id);
        }
        identities.set(name.get(), std::nullopt);
      }
      if (const auto otherName = childName(other)) {
        if (const auto previous = identities.find(otherName.get())) {
          unannouncedIds.erase(*previous);
        }
        identities.set(otherName.get(), id);
      }
    } else if (
        name
        && (event == G_FILE_MONITOR_EVENT_DELETED
            || event == G_FILE_MONITOR_EVENT_MOVED_OUT
            || event == G_FILE_MONITOR_EVENT_CREATED
            || event == G_FILE_MONITOR_EVENT_MOVED_IN)
    ) {
      const auto id = identities.find(name.get());
      const bool firstAddition = id
          && unannouncedIds.erase(*id) != 0
          && (event == G_FILE_MONITOR_EVENT_CREATED || event == G_FILE_MONITOR_EVENT_MOVED_IN);
      if (!firstAddition) {
        identities.set(name.get(), std::nullopt);
      }
    }
    dirty = true;
    if (updatesDeferred) {
      deferredRefresh = true;
      return;
    }
    if (!scan || !scan->enumerating) {
      schedule();
      if (!snapshot.metadataLoading && event == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED) {
        // A child's permissions can change without affecting the mount's lock badges.
        const auto readOnly = snapshot.metadata.filesystem.readOnly;
        invalidateMetadata(true);
        if (name) {
          snapshot.metadata.filesystem.readOnly = readOnly;
        }
        notify();
      }
    }
  }

  void connectMonitor() {
    g_signal_connect(
        monitor.get(), "changed",
        G_CALLBACK(+[](GFileMonitor*, GFile* file, GFile* other, GFileMonitorEvent event, gpointer data) {
          const auto state = static_cast<State*>(data)->shared_from_this();
          state->monitorChanged(file, other, event);
        }),
        this
    );
  }
  void watch() {
    if (monitorPending) {
      return;
    }
    const auto file = gioFile(*snapshot.location);
    // Non-native providers that support change monitors are attached asynchronously on a worker.
    if (supportsProviderMonitor(*snapshot.location)) {
      monitorPending = true;
      monitorToken = CancelToken{};
      runJob<GioPtr<GFileMonitor>>(
          *monitorToken,
          [file = gioFile(*snapshot.location), token = *monitorToken] {
            GError* error = nullptr;
            GioPtr<GFileMonitor> result(
                g_file_monitor_directory(file.get(), G_FILE_MONITOR_WATCH_MOVES, gioCancellable(token), &error)
            );
            if (const GErrorPtr owned(error); owned) {
              throw FileErrorException(fileError(*owned));
            }
            return result;
          },
          [weak = weak_from_this(), token = *monitorToken](JobResult<GioPtr<GFileMonitor>> result) {
            if (const auto owner = weak.lock(); owner && !token.cancelled()) {
              owner->monitorPending = false;
              if (result && *result) {
                owner->monitor = std::move(*result);
                owner->connectMonitor();
                // Cover changes between the initial enumeration and monitor attachment.
                owner->dirty = true;
                if (!owner->scan || !owner->scan->enumerating) {
                  owner->schedule();
                }
              } else {
                owner->snapshot.monitorError = !result && result.error().kind != FileErrorKind::Unsupported
                    ? result.error()
                    : owner->snapshot.location->isRecent()
                    ? FileError{FileErrorKind::Unsupported, i18n::tr("location.monitor.recent-unsupported")}
                    : owner->snapshot.location->isTrash()
                    ? FileError{FileErrorKind::Unsupported, i18n::tr("location.monitor.trash-refresh")}
                    : owner->snapshot.location->isNetworkDiscovery()
                    ? FileError{FileErrorKind::Unsupported, i18n::tr("location.monitor.network-unsupported")}
                    : FileError{FileErrorKind::Unsupported, i18n::tr("location.monitor.remote-unsupported")};
                owner->syncProbe();
              }
              owner->notify();
            } else if (result && *result) {
              g_file_monitor_cancel(result->get());
            }
          }
      );
      return;
    }
    if (!g_file_is_native(file.get())) {
      snapshot.monitorError = FileError{
          .kind = FileErrorKind::Unsupported,
          .message = snapshot.location->isTrash() ? i18n::tr("location.monitor.trash-refresh")
                                                  : i18n::tr("location.monitor.remote-unsupported")
      };
      return;
    }
    if (probePolicy.skipLocalMonitor) {
      return;
    }
    GError* error = nullptr;
    monitor.reset(g_file_monitor_directory(file.get(), G_FILE_MONITOR_WATCH_MOVES, nullptr, &error));
    if (error != nullptr) {
      snapshot.monitorError = fileError(*error);
      g_error_free(error);
      return;
    }
    connectMonitor();
  }

  void publishNetwork() {
    if (!network) {
      return;
    }
    const auto& fresh = network->snapshot();
    auto entries = fresh.entries;
    if (entryLimit && entries.size() > entryLimit) {
      entries.resize(entryLimit);
    }
    for (auto& entry : entries) {
      entry.id = resolveId ? resolveId(entry) : identities.find(entry.name).value_or(0);
      if (!entry.id) {
        entry.id = nextId++;
      }
    }
    snapshot.entries = std::move(entries);
    identities.index(snapshot.entries);
    snapshot.status = fresh.loading ? DirectoryStatus::Loading : DirectoryStatus::Ready;
    snapshot.monitorError = fresh.warning;
    snapshot.incrementalResults = true;
    notify();
  }
  void openNetwork() {
    ++snapshot.generation;
    snapshot.status = DirectoryStatus::Loading;
    snapshot.error.reset();
    snapshot.metadataLoading = false;
    snapshot.contentTypesPending = false;
    snapshot.accessError.reset();
    snapshot.filesystemError.reset();
    snapshot.metadata = {
        .access = {.read = true, .write = false, .execute = true, .rename = false, .trash = false, .remove = false},
        .filesystem = {.readOnly = true, .remote = true, .type = "network"}
    };
    network = std::make_unique<NetworkListing>();
    network->setChangedCallback([weak = weak_from_this()] {
      if (const auto state = weak.lock()) {
        state->publishNetwork();
      }
    });
    network->start();
  }

  void begin(bool silent = false, bool invalidateCatalogueFacts = false, bool fromMonitor = false) {
    if (snapshot.location == Location::network()) {
      openNetwork();
      return;
    }
    snapshot.incrementalResults = false;
    stopProbe();
    stopScan(silent);
    scanStarted = std::chrono::steady_clock::now();
    const bool matchByIdentity = !monitored();
    if (!silent) {
      ++snapshot.generation;
      snapshot.status = DirectoryStatus::Loading;
      snapshot.contentTypesPending = false;
      snapshot.error.reset();
      invalidateMetadata(true);
    }
    scan = std::make_shared<Scan>();
    scan->silent = silent;
    scan->background = silent || fromMonitor;
    scan->invalidateCatalogueFacts = invalidateCatalogueFacts;
    scan->matchByIdentity = matchByIdentity;
    scan->parent = gioFile(*snapshot.location);
    scan->folder = std::make_shared<const Location>(*snapshot.location);
    scan->local =
        g_file_is_native(scan->parent.get()) != FALSE && g_file_has_uri_scheme(scan->parent.get(), "file") != FALSE;
    scan->trash = snapshot.location->isTrash();
    const GString localPath(scan->local ? g_file_get_path(scan->parent.get()) : nullptr);
    scan->local = scan->local && localPath;
    icons.setLocalFolder(localPath.get());
    if (scan->local) {
      scan->path = localPath.get();
      runJob<OpenedSystemMount>(
          scan->preparation,
          [location = *snapshot.location, token = scan->preparation] {
            return openSystemMountWithConfig(location, token);
          },
          [weak = weak_from_this(), pending = scan](JobResult<OpenedSystemMount> result) {
            const auto state = weak.lock();
            if (!state || state->scan != pending || pending->preparation.cancelled()) {
              return;
            }
            if (!result) {
              state->complete(result.error());
              return;
            }
            pending->mount = std::move(result->root);
            state->automountConfig = std::move(result->configuration);
            state->automount = pending->mount.valid() || state->probePolicy.forceAutomount;
            if (state->automount) {
              state->networkFs = true;
              pending->matchByIdentity = true;
              if (state->monitor) {
                g_file_monitor_cancel(state->monitor.get());
                state->monitor.reset();
              }
              state->snapshot.monitorError =
                  FileError{FileErrorKind::Unsupported, i18n::tr("location.monitor.network-refresh")};
            } else if (!state->monitor) {
              state->watch();
            }
            state->queryMetadata();
            state->listNatively();
          }
      );
    } else {
      if (!monitor) {
        watch();
      }
      // Each administrator request can authorize separately, so listing must succeed before metadata starts.
      if (!scan->folder->isAdmin()) {
        queryMetadata();
      }
      enumerate();
    }
    if (!silent) {
      notify();
    }
  }

  // Shows the rows a slow first GIO listing has read so far, at growing intervals.
  void publishIncrementalBatch() {
    const auto now = std::chrono::steady_clock::now();
    if (scan->background
        || haveListing
        || scan->entries.size() - scan->incrementalPublishedCount < kIncrementalPublishMinEntries
        || now - scan->lastIncrementalPublish < scan->incrementalInterval) {
      return;
    }
    DirectoryEntries batch(
        std::vector<DirectoryEntry>(
            scan->entries.begin() + static_cast<std::ptrdiff_t>(scan->incrementalPublishedCount), scan->entries.end()
        )
    );
    scan->incrementalPublishedCount = scan->entries.size();
    scan->lastIncrementalPublish = now;
    scan->incrementalInterval = std::min(scan->incrementalInterval * 2, kIncrementalMaxInterval);
    snapshot.entries = snapshot.incrementalResults ? DirectoryEntries::concatenate({snapshot.entries, std::move(batch)})
                                                   : std::move(batch);
    snapshot.incrementalResults = true;
    notify();
  }

  // Local folders: readdir and statx on a worker, published in one step.
  void listNatively() {
    struct Job {
      std::string path;
      std::size_t limit = 0;
      NativeListing listing;
      bool catalogue = false;
    };
    auto* task = g_task_new(
        nullptr, scan->cancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock(); state && state->scan == request->scan) {
            state->listed(std::move(job.listing));
          }
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    g_task_set_task_data(
        task,
        new Job{.path = scan->path, .limit = entryLimit, .listing = {}, .catalogue = catalogueEnabled && !resolveId},
        [](gpointer data) { delete static_cast<Job*>(data); }
    );
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<Job*>(data);
      job.listing = listNativeFolder(job.path, job.limit, cancellable, job.catalogue);
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  void listed(NativeListing listing) {
    scan->network = listing.network || (probePolicy.networkCheck && probePolicy.networkCheck(scan->path));
    networkFs = scan->network || automount;
    if (networkFs) {
      scan->matchByIdentity = true;
    }
    if (scan->background && probePolicy.backgroundScanErrorOverride) {
      if (auto forced = probePolicy.backgroundScanErrorOverride()) {
        complete(std::move(forced));
        return;
      }
    }
    if (listing.folderStamp) {
      scan->stamp = listing.folderStamp;
    }
    if (listing.folderIdentity) {
      folderIdentity = listing.folderIdentity;
      if (probePolicy.probeDeviceOverride) {
        if (const auto overridden = probePolicy.probeDeviceOverride()) {
          folderIdentity->device = *overridden;
        }
      }
    }
    if (listing.unsupported) {
      enumerate();
      return;
    }
    if (listing.catalogue) {
      auto& catalogue = *listing.catalogue;
      for (std::size_t i = 0; i < catalogue.items.size(); ++i) {
        const auto brief = catalogue.brief(i);
        const auto previous = scan->matchByIdentity
            ? identities.findMatchingCatalogue(brief.name, catalogue.items[i].inodeHint, brief.type, brief.symlink)
            : identities.find(brief.name);
        catalogue.items[i].id = previous ? *previous : nextId++;
      }
      scan->catalogue = std::move(listing.catalogue);
    }
    // A folder lists each name once, so IDs come straight from the published table without a scan table.
    for (auto& entry : listing.entries) {
      if (resolveId) {
        entry.id = resolveId(entry);
      } else if (
          const auto previous = scan->matchByIdentity ? identities.findMatching(entry) : identities.find(entry.name)
      ) {
        entry.id = *previous;
      } else {
        entry.id = nextId++;
      }
    }
    if (!listing.uncertain.empty()) {
      keepSniffedTypes(listing);
    }
    scan->entries = std::move(listing.entries);
    collectLinks();
    const auto listedScan = scan;
    const bool accepted = listing.limited
        ? complete(FileError{FileErrorKind::Unsupported, i18n::tr("location.listing.tree-limit")})
        : complete(std::nullopt);
    if (!accepted || scan != listedScan || snapshot.error) {
      return;
    }
    // An unchanged listing may have interrupted an unfinished content or link pass.
    if (!scan->sniff->empty()) {
      sniffContents();
    }
    if (!scan->links->empty()) {
      resolveLinks();
    }
  }

  // The listing never follows links. Until resolveLinks() checks them, a link keeps its published target kind.
  void collectLinks() {
    auto links = std::make_shared<std::vector<std::pair<std::size_t, std::string>>>();
    const auto add = [&](std::size_t index, std::string_view name) {
      links->emplace_back(index, name);
      const bool known = directoryLinkNames.contains(name);
      if (known) {
        scan->directoryLinks.insert(index);
      }
      return known;
    };
    if (scan->catalogue) {
      for (std::size_t i = 0; i < scan->catalogue->items.size(); ++i) {
        if (scan->catalogue->items[i].symlink) {
          add(i, scan->catalogue->brief(i).name);
        }
      }
    } else {
      for (std::size_t i = 0; i < scan->entries.size(); ++i) {
        auto& entry = scan->entries[i];
        if (entry.symlink) {
          entry.setLinksToDirectory(add(i, entry.name));
        }
      }
    }
    scan->links = std::move(links);
  }

  // Follows the published links on a shared link worker; see kLinkWorkers.
  void resolveLinks() {
    LinkWorkers::shared().run([weak = weak_from_this(), listed = scan, pass = ++scan->linkPass] {
      const auto state = weak.lock();
      if (!state
          || state->scan != listed
          || listed->linkPass != pass
          || g_cancellable_is_cancelled(listed->cancellable.get()) != FALSE) {
        return false;
      }
      state->followLinks();
      return true;
    });
  }

  void followLinks() {
    struct Job {
      std::string folder;
      std::shared_ptr<const std::vector<std::pair<std::size_t, std::string>>> links;
      LinkTargetCheck linksToDirectory;
      std::unordered_set<std::size_t> directoryLinks;
      std::vector<std::pair<std::string, FileIconSource>> icons;
      std::uint64_t pass = 0;
      bool complete = false;
    };
    auto* task = g_task_new(
        nullptr, scan->cancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          LinkWorkers::shared().finished();
          auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock();
              state && state->scan == request->scan && job.pass == request->scan->linkPass && job.complete) {
            state->linksFollowed(std::move(job.directoryLinks), std::move(job.icons));
          }
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    g_task_set_task_data(
        task,
        new Job{
            .folder = scan->path,
            .links = scan->links,
            .linksToDirectory = linksToDirectory,
            .directoryLinks = {},
            .icons = {},
            .pass = scan->linkPass,
            .complete = false
        },
        [](gpointer data) { delete static_cast<Job*>(data); }
    );
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<Job*>(data);
      const std::string_view separator = job.folder.ends_with('/') ? "" : "/";
      // Over the network every target icon would cost requests; such links keep their listing's icons.
      const bool readIcons = !networkFilesystem(job.folder);
      const auto mounts = configuredSystemMounts();
      const auto mounted = mounts.empty() ? std::vector<MountedFilesystem>{} : readMountedFilesystems();
      job.complete = true;
      for (const auto& [index, name] : *job.links) {
        if (g_cancellable_is_cancelled(cancellable) != FALSE) {
          job.complete = false;
          break;
        }
        const auto path = std::string(job.folder).append(separator).append(name);
        // Following a link strictly inside an idle automount would activate it just by listing this folder.
        if (!mounts.empty() && symlinkEntersUnmountedAutomount(path, mounts, mounted)) {
          continue;
        }
        if (job.linksToDirectory(path)) {
          job.directoryLinks.insert(index);
        }
        // The target just answered, so following it again for its icon does not risk a second hung worker.
        if (readIcons) {
          if (auto icon = linkTargetIcon(path, mounts)) {
            job.icons.emplace_back(name, std::move(*icon));
          }
        }
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  void linksFollowed(
      std::unordered_set<std::size_t> directoryLinks, std::vector<std::pair<std::string, FileIconSource>> read
  ) {
    if (updatesDeferred) {
      bool changedWhileDeferred = directoryLinks != scan->directoryLinks;
      if (!changedWhileDeferred) {
        std::unordered_set<std::string_view> withIcon;
        for (const auto& [name, source] : read) {
          withIcon.insert(name);
          const auto existing = iconOverrides.find(name);
          if (existing == iconOverrides.end() || !existing->second || *existing->second != source) {
            changedWhileDeferred = true;
            break;
          }
        }
        if (!changedWhileDeferred) {
          for (const auto& [index, name] : *scan->links) {
            if (!withIcon.contains(name) && iconOverrides.contains(name)) {
              changedWhileDeferred = true;
              break;
            }
          }
        }
      }
      if (changedWhileDeferred) {
        deferredRefresh = true;
      }
      return;
    }
    directoryLinkNames.clear();
    for (const auto& [index, name] : *scan->links) {
      if (directoryLinks.contains(index)) {
        directoryLinkNames.emplace(name);
      }
    }
    if (directoryLinks != scan->directoryLinks) {
      scan->directoryLinks = std::move(directoryLinks);
      snapshot.entries = snapshot.entries.withDirectoryLinks(scan->directoryLinks);
      identities.rebase(snapshot.entries);
      notify();
    }
    std::unordered_set<std::string, NameHash, std::equal_to<>> changed;
    std::unordered_set<std::string, NameHash, std::equal_to<>> withIcon;
    for (auto& [name, source] : read) {
      withIcon.insert(name);
      setIconOverride(std::move(name), std::move(source), changed);
    }
    // This pass owns the links' icons: those it found none for, a dangling link's, go.
    for (const auto& [index, name] : *scan->links) {
      if (!withIcon.contains(name) && iconOverrides.erase(name) != 0) {
        changed.insert(name);
      }
    }
    if (!changed.empty()) {
      applyIcons(changed);
    }
  }

  // Folders get their icons from the icon pass; until it runs, folders and links keep the previous passes'.
  void collectIconCandidates() {
    auto candidates = std::make_shared<std::vector<std::string>>();
    if (scan->catalogue) {
      for (std::size_t i = 0; i < scan->catalogue->items.size(); ++i) {
        const auto brief = scan->catalogue->brief(i);
        if (!brief.symlink && brief.type == FileType::Directory) {
          candidates->emplace_back(brief.name);
        }
      }
    } else {
      for (auto& entry : scan->entries) {
        if (!entry.symlink && entry.type == FileType::Directory) {
          candidates->emplace_back(entry.name);
        }
        const auto icon = iconOverrides.find(entry.name);
        if (icon != iconOverrides.end() && (entry.symlink || entry.type == FileType::Directory)) {
          entry.icon = icon->second;
        }
      }
    }
    scan->iconCandidates = std::move(candidates);
  }

  // Reads custom folder icons on a shared link worker; see kLinkWorkers.
  void resolveIcons() {
    LinkWorkers::shared().run([weak = weak_from_this(), listed = scan] {
      const auto state = weak.lock();
      if (!state || state->scan != listed || g_cancellable_is_cancelled(listed->cancellable.get()) != FALSE) {
        return false;
      }
      state->readIcons();
      return true;
    });
  }

  void readIcons() {
    struct Job {
      std::string folder;
      std::shared_ptr<const std::vector<std::string>> candidates;
      std::size_t begin = 0;
      std::chrono::milliseconds interval{0};
      std::size_t end = 0;
      std::vector<std::pair<std::string, FileIconSource>> icons;
      bool complete = false;
    };
    auto* task = g_task_new(
        nullptr, scan->cancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          LinkWorkers::shared().finished();
          auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock(); state && state->scan == request->scan && job.complete) {
            state->iconsRead(job.end, std::move(job.icons));
          }
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    g_task_set_task_data(
        task,
        new Job{
            .folder = scan->path,
            .candidates = scan->iconCandidates,
            .begin = scan->iconsChecked,
            .interval = std::exchange(scan->iconInterval, std::min(2 * scan->iconInterval, kMaxIconSliceInterval)),
            .end = scan->iconsChecked,
            .icons = {},
            .complete = false
        },
        [](gpointer data) { delete static_cast<Job*>(data); }
    );
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<Job*>(data);
      job.complete = true;
      // Over the network every folder would cost requests; such folders keep their listing's icons.
      if (job.begin == 0 && networkFilesystem(job.folder)) {
        job.end = job.candidates->size();
        g_task_return_boolean(task, TRUE);
        return;
      }
      const auto mounts = configuredSystemMounts();
      const auto deadline = std::chrono::steady_clock::now() + job.interval;
      const std::string_view separator = job.folder.ends_with('/') ? "" : "/";
      for (job.end = job.begin; job.end < job.candidates->size(); ++job.end) {
        if (g_cancellable_is_cancelled(cancellable) != FALSE) {
          job.complete = false;
          break;
        }
        if (job.end > job.begin
            && (job.end - job.begin >= kIconSliceEntries || std::chrono::steady_clock::now() >= deadline)) {
          break;
        }
        const auto& name = (*job.candidates)[job.end];
        const auto path = std::string(job.folder).append(separator).append(name);
        // Opening .directory inside a configured automount would activate it while browsing its parent.
        if (automountFor(Location::fromPath(path), mounts)) {
          continue;
        }
        if (auto icon = customFolderIcon(path)) {
          job.icons.emplace_back(name, std::move(*icon));
        }
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  // Shares `source` between entries with equal icons, as the listing's own icons do, and records a changed name.
  void setIconOverride(
      std::string name, FileIconSource source, std::unordered_set<std::string, NameHash, std::equal_to<>>& changed
  ) {
    auto found = std::ranges::find_if(scan->iconShared, [&](const auto& icon) { return *icon == source; });
    if (found == scan->iconShared.end()) {
      scan->iconShared.push_back(std::make_shared<const FileIconSource>(std::move(source)));
      found = std::prev(scan->iconShared.end());
    }
    auto [previous, inserted] = iconOverrides.try_emplace(name, *found);
    if (inserted || !sameIcon(previous->second, *found)) {
      previous->second = *found;
      changed.insert(std::move(name));
    }
  }

  // Applies one slice of the icon pass: its icons at once, and once the pass is done, the removal of icons whose
  // folders no longer set one. Links' icons are linksFollowed()'s. A pass that isn't done queues its next slice.
  void iconsRead(std::size_t end, std::vector<std::pair<std::string, FileIconSource>> read) {
    std::unordered_set<std::string, NameHash, std::equal_to<>> changed;
    for (auto& [name, source] : read) {
      scan->iconNames.insert(name);
      setIconOverride(std::move(name), std::move(source), changed);
    }
    scan->iconsChecked = end;
    const bool done = end >= scan->iconCandidates->size();
    if (done) {
      std::unordered_set<std::string_view> links;
      for (const auto& [index, name] : *scan->links) {
        links.insert(name);
      }
      for (auto it = iconOverrides.begin(); it != iconOverrides.end();) {
        if (scan->iconNames.contains(it->first) || links.contains(it->first)) {
          ++it;
        } else {
          changed.insert(it->first);
          it = iconOverrides.erase(it);
        }
      }
    }
    const auto current = scan;
    if (!changed.empty()) {
      applyIcons(changed);
    }
    // The observer may have navigated away.
    if (!done && scan == current) {
      resolveIcons();
    }
  }

  // The icon `entry` shows: its override, or the one its listing derives from its type.
  SharedFileIcon iconFor(const DirectoryEntry& entry) {
    if (const auto icon = iconOverrides.find(entry.name); icon != iconOverrides.end()) {
      return icon->second;
    }
    if (entry.symlink && entry.linksToDirectory) {
      return localFolderIcon();
    }
    const auto type = entry.symlink         ? G_FILE_TYPE_SYMBOLIC_LINK
        : entry.type == FileType::Directory ? G_FILE_TYPE_DIRECTORY
                                            : G_FILE_TYPE_REGULAR;
    return icons.getLocal(
        entry.name.c_str(), type, entry.contentType ? entry.contentType->c_str() : nullptr, *scan->folder
    );
  }

  void applyIcons(const std::unordered_set<std::string, NameHash, std::equal_to<>>& names) {
    bool touched = false;
    if (snapshot.entries.isCatalogue()) {
      // Rows without facts yet take their icon when their facts arrive.
      std::vector<std::pair<std::size_t, DirectoryEntry>> facts;
      for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
        if (const auto* known = snapshot.entries.known(i)) {
          auto entry = *known;
          if (names.contains(entry.name)) {
            entry.icon = iconFor(entry);
            touched = true;
          }
          facts.emplace_back(i, std::move(entry));
        }
      }
      if (touched) {
        snapshot.entries = snapshot.entries.withFacts(std::move(facts));
      }
    } else {
      if (std::ranges::none_of(names, [this](const auto& name) { return identities.findIndex(name).has_value(); })) {
        return;
      }
      std::vector<DirectoryEntry> entries(snapshot.entries.begin(), snapshot.entries.end());
      for (auto& entry : entries) {
        if (names.contains(entry.name)) {
          entry.icon = iconFor(entry);
          touched = true;
        }
      }
      if (touched) {
        snapshot.entries = std::move(entries);
      }
    }
    if (touched) {
      identities.rebase(snapshot.entries);
      notify();
    }
  }

  // Uncertain entries reuse the published type of an unchanged file; the others wait for sniffContents().
  void keepSniffedTypes(NativeListing& listing) {
    std::unordered_map<std::string_view, const DirectoryEntry*> previous;
    previous.reserve(
        snapshot.entries.isCatalogue() ? std::min<std::size_t>(snapshot.entries.size(), 1024) : snapshot.entries.size()
    );
    for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
      if (const auto* entry = snapshot.entries.known(i)) {
        previous.emplace(entry->name, entry);
      }
    }
    auto names = std::make_shared<std::vector<std::string>>();
    for (const auto index : listing.uncertain) {
      auto& entry = listing.entries[index];
      const auto found = previous.find(entry.name);
      if (found != previous.end()
          && !unsniffed.contains(entry.name)
          && found->second->type == entry.type
          && found->second->size == entry.size
          && found->second->modifiedSeconds == entry.modifiedSeconds
          && found->second->contentRevision == entry.contentRevision) {
        entry.contentType = found->second->contentType;
        entry.icon = found->second->icon;
      } else {
        names->push_back(entry.name);
      }
    }
    scan->sniff = std::move(names);
  }

  // Reads the contents of uncertain entries on a worker, publishing GIO's sniffed types about every 100 ms.
  void sniffContents() {
    struct Job {
      std::string folder;
      std::shared_ptr<const std::vector<std::string>> names;
      std::size_t begin = 0;
      std::chrono::milliseconds interval{0};
      std::vector<std::optional<std::string>> types;
    };
    auto* task = g_task_new(
        nullptr, scan->cancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock(); state && state->scan == request->scan) {
            state->sniffed(job.begin, job.types);
          }
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
    g_task_set_task_data(
        task,
        new Job{
            .folder = scan->path,
            .names = scan->sniff,
            .begin = scan->sniffed,
            .interval = std::exchange(scan->sniffInterval, std::min(2 * scan->sniffInterval, kMaxSniffPublishInterval)),
            .types = {}
        },
        [](gpointer data) { delete static_cast<Job*>(data); }
    );
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<Job*>(data);
      const auto deadline = std::chrono::steady_clock::now() + job.interval;
      const std::string_view separator = job.folder.ends_with('/') ? "" : "/";
      for (auto i = job.begin; i < job.names->size() && g_cancellable_is_cancelled(cancellable) == FALSE; ++i) {
        job.types.push_back(sniffContentType(std::string(job.folder).append(separator).append((*job.names)[i])));
        if (std::chrono::steady_clock::now() >= deadline) {
          break;
        }
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  void sniffed(std::size_t begin, const std::vector<std::optional<std::string>>& types) {
    std::unordered_map<std::string_view, const std::string*> found;
    for (std::size_t i = 0; i < types.size(); ++i) {
      const auto& name = (*scan->sniff)[begin + i];
      unsniffed.erase(name);
      if (types[i]) {
        found.emplace(name, &*types[i]);
      }
    }
    std::vector<std::pair<std::size_t, const std::string*>> updates;
    if (!found.empty()) {
      updates.reserve(found.size());
      for (const auto& [name, newType] : found) {
        if (const auto idx = identities.findIndex(name); idx && *idx < snapshot.entries.size()) {
          const auto* existing = snapshot.entries.known(*idx);
          if (existing && (!existing->contentType || *existing->contentType != *newType)) {
            updates.emplace_back(*idx, newType);
          }
        }
      }
    }
    const bool changed = !updates.empty();
    const auto current = scan;
    current->sniffed = begin + types.size();
    const bool done = types.empty() || current->sniffed >= current->sniff->size();
    if (changed || done) {
      if (changed) {
        std::vector<DirectoryEntry> entries(snapshot.entries.begin(), snapshot.entries.end());
        for (const auto& [idx, newType] : updates) {
          auto& entry = entries[idx];
          entry.contentType = InternedText(*newType);
          // The guessed type decided whether to probe.
          entry.media = nullptr;
          entry.queriedDetails = static_cast<std::uint8_t>(entry.queriedDetails & ~EntryDetails::Media);
          entry.icon = icons.getLocal(entry.name.c_str(), G_FILE_TYPE_REGULAR, newType->c_str(), *scan->folder);
        }
        snapshot.entries = std::move(entries);
        identities.rebase(snapshot.entries);
      }
      snapshot.contentTypesPending = !done;
      notify();
    }
    // The observer may have navigated away.
    if (!done && scan == current) {
      sniffContents();
    }
  }

  // A name keeps its previous ID within this session; new names get new ones.
  std::uint64_t identify(const DirectoryEntry& entry) {
    if (resolveId) {
      return resolveId(entry);
    }
    const auto [identity, inserted] = scan->identities.try_emplace(entry.name, 0);
    if (inserted) {
      identity->second =
          (scan->matchByIdentity ? identities.findMatching(entry) : identities.find(identity->first)).value_or(0);
      if (identity->second == 0) {
        identity->second = nextId++;
      }
    }
    return identity->second;
  }

  void enumerate() {
    std::string attributes = kAttributes;
    if (!scan->network) {
      attributes.append(kProbeAttributes);
    }
    if (!scan->local) {
      attributes.append(",").append(kIconAttribute).append(",").append(G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
    }
    if (scan->trash) {
      attributes.append(",").append(kTrashAttributes);
    }
    if (scan->folder->isRecent()) {
      attributes.append(",").append(kRecentModified);
    }
    g_file_enumerate_children_async(
        scan->parent.get(), attributes.c_str(), G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_DEFAULT,
        scan->cancellable.get(),
        [](GObject* source, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          GError* error = nullptr;
          request->scan->enumerator.reset(g_file_enumerate_children_finish(G_FILE(source), result, &error));
          if (const auto state = request->state.lock(); state && state->scan == request->scan) {
            if (error != nullptr) {
              state->enumerationFailed(fileError(*error));
            } else {
              state->nextBatch();
            }
          }
          g_clear_error(&error);
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
  }

  void enumerationFailed(FileError error) {
    if (error.kind != FileErrorKind::Unsupported || scan->local || scan->trash) {
      complete(std::move(error));
      return;
    }
    runJob<FileError>(
        [location = *snapshot.location, error = std::move(error)] { return directoryOpenError(location, error); },
        [weak = weak_from_this(), requested = scan](JobResult<FileError> result) {
          if (const auto state = weak.lock(); state && state->scan == requested) {
            state->complete(result ? std::move(*result) : std::move(result.error()));
          }
        }
    );
  }

  void append(GFileInfo* info) {
    auto entry = readEntry(info, scan->folder, icons, scan->local, scan->trash);
    entry.id = identify(entry);
    retainMedia(entry);
    scan->entries.push_back(std::move(entry));
  }

  void nextBatch() {
    g_file_enumerator_next_files_async(
        scan->enumerator.get(), kBatchSize, G_PRIORITY_DEFAULT, scan->cancellable.get(),
        [](GObject* source, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          GError* error = nullptr;
          GList* infos = g_file_enumerator_next_files_finish(G_FILE_ENUMERATOR(source), result, &error);
          if (const auto state = request->state.lock(); state && state->scan == request->scan) {
            if (error != nullptr) {
              state->complete(fileError(*error));
            } else if (infos == nullptr) {
              state->complete(std::nullopt);
            } else {
              // Request the next batch before converting this one, so GIO's worker overlaps this thread's work.
              // A batch that can reach the entry limit decides first whether another request is needed.
              const bool prefetch =
                  state->entryLimit == 0 || state->scan->entries.size() + g_list_length(infos) < state->entryLimit;
              if (prefetch) {
                state->nextBatch();
              }
              bool limited = false;
              for (const GList* item = infos; item != nullptr; item = item->next) {
                if (state->entryLimit && state->scan->entries.size() >= state->entryLimit) {
                  limited = true;
                  break;
                }
                state->append(G_FILE_INFO(item->data));
              }
              if (limited) {
                state->complete(FileError{FileErrorKind::Unsupported, i18n::tr("location.listing.tree-limit")});
              } else {
                state->publishIncrementalBatch();
                if (!prefetch && state->scan == request->scan) {
                  state->nextBatch();
                }
              }
            }
          }
          g_list_free_full(infos, g_object_unref);
          g_clear_error(&error);
        },
        new Request{.state = weak_from_this(), .scan = scan}
    );
  }

  // Prefers the identities monitor events maintained during this scan, keeps the scan's IDs unique, and keeps the
  // live identities of names the scan missed for the follow-up rescan.
  void reconcileChurnedIdentities() {
    std::unordered_set<std::uint64_t> used;
    if (scan->catalogue) {
      auto& catalogue = *scan->catalogue;
      used.reserve(catalogue.items.size());
      for (std::size_t i = 0; i < catalogue.items.size(); ++i) {
        auto& item = catalogue.items[i];
        const auto name = catalogue.brief(i).name;
        if (const auto live = identities.find(name)) {
          item.id = *live;
        }
        if (!used.insert(item.id).second) {
          item.id = nextId++;
          used.insert(item.id);
        }
        scan->identities.insert_or_assign(std::string(name), item.id);
      }
    } else {
      used.reserve(scan->entries.size());
      for (auto& entry : scan->entries) {
        if (const auto live = identities.find(entry.name)) {
          entry.id = *live;
        }
        if (!used.insert(entry.id).second) {
          entry.id = nextId++;
          used.insert(entry.id);
        }
        scan->identities.insert_or_assign(entry.name, entry.id);
      }
    }
    identities.forEach([&](std::string_view name, std::uint64_t id) {
      if (!used.contains(id)) {
        scan->identities.try_emplace(std::string(name), id);
      }
    });
  }

  // Updates existing non-symlink rows in place (or refreshes cached catalogue facts) without touching lastStamp;
  // any structural change (create, delete, replacement, type/symlink change, or custom folder icon) falls back to
  // a silent full rescan.
  void beginPatch(std::vector<std::string> names, bool invalidateMetadata) {
    if (!scan
        || !snapshot.location
        || snapshot.status != DirectoryStatus::Ready
        || scan->enumerating
        || patchRunning
        || names.empty()) {
      return;
    }
    if (snapshot.entries.isCatalogue()) {
      if (invalidateMetadata) {
        std::vector<std::size_t> matched;
        bool allPresent = true;
        for (const auto& name : names) {
          if (const auto idx = identities.findIndex(name); idx && *idx < snapshot.entries.size()) {
            if (!scan->network && snapshot.entries.brief(*idx).type == FileType::Directory) {
              allPresent = false;
              break;
            }
            if (snapshot.entries.known(*idx) != nullptr) {
              matched.push_back(*idx);
            }
          } else {
            allPresent = false;
            break;
          }
        }
        if (allPresent) {
          if (!matched.empty()) {
            forceRefreshFacts(matched);
          }
          return;
        }
      }
      begin(true, invalidateMetadata);
      return;
    }

    for (const auto& name : names) {
      const auto idx = identities.findIndex(name);
      if (!idx || *idx >= snapshot.entries.size()) {
        begin(true, invalidateMetadata);
        return;
      }
      const auto& existing = snapshot.entries[*idx];
      if (existing.symlink || (invalidateMetadata && !scan->network && existing.type == FileType::Directory)) {
        begin(true, invalidateMetadata);
        return;
      }
    }

    patchRunning = true;
    const auto serial = ++patchSerial;
    patchCancellable.reset(g_cancellable_new());
    unregisterProbe();

    struct PatchRequest {
      std::weak_ptr<State> state;
      std::shared_ptr<Scan> scan;
      std::uint64_t serial = 0;
      bool invalidateMetadata = false;
    };
    struct PatchJob {
      std::shared_ptr<const Location> folder;
      std::string localPath;
      std::vector<std::string> names;
      bool local = false;
      bool network = false;
      bool trash = false;
      std::optional<MountConfiguration> automountConfig;
      std::function<bool()> automountMountedCheck;
      bool fallbackToFull = false;
      bool unmounted = false;
      std::vector<DirectoryEntry> entries;
    };
    auto* task = g_task_new(
        nullptr, patchCancellable.get(),
        [](GObject*, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<PatchRequest> request(static_cast<PatchRequest*>(data));
          auto& job = *static_cast<PatchJob*>(g_task_get_task_data(G_TASK(result)));
          if (const auto state = request->state.lock();
              state && state->scan == request->scan && state->patchSerial == request->serial) {
            state->patchRunning = false;
            state->patchCancellable.reset();
            if (job.unmounted) {
              state->sawUnmounted = true;
              state->syncProbe();
              return;
            }
            if (state->updatesDeferred && state->snapshot.status == DirectoryStatus::Ready) {
              state->deferredRefresh = true;
              state->deferredInvalidateFacts = state->deferredInvalidateFacts || request->invalidateMetadata;
              return;
            }
            if (job.fallbackToFull) {
              state->begin(true, request->invalidateMetadata);
            } else {
              state->applyInPlacePatch(std::move(job.entries), request->invalidateMetadata);
            }
          }
        },
        new PatchRequest{
            .state = weak_from_this(), .scan = scan, .serial = serial, .invalidateMetadata = invalidateMetadata
        }
    );
    g_task_set_task_data(
        task,
        new PatchJob{
            .folder = scan->folder,
            .localPath = scan->path,
            .names = std::move(names),
            .local = scan->local,
            .network = scan->network || networkFs,
            .trash = scan->trash,
            .automountConfig = automount ? automountConfig : std::nullopt,
            .automountMountedCheck = automount ? probePolicy.automountMountedCheck : std::function<bool()>{},
            .fallbackToFull = false,
            .unmounted = false,
            .entries = {}
        },
        [](gpointer data) { delete static_cast<PatchJob*>(data); }
    );
    g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
      auto& job = *static_cast<PatchJob*>(data);
      const bool unmounted = job.automountMountedCheck
          ? !job.automountMountedCheck()
          : (job.automountConfig
             && mountState(*job.automountConfig, readMountedFilesystems()) != SystemMountState::Mounted);
      if (unmounted) {
        job.unmounted = true;
        g_task_return_boolean(task, TRUE);
        return;
      }
      std::string attributes = kAttributes;
      if (!job.network) {
        attributes.append(kProbeAttributes);
      }
      if (!job.local) {
        attributes.append(",").append(kIconAttribute).append(",").append(G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
      }
      if (job.trash) {
        attributes.append(",").append(kTrashAttributes);
      }
      FileIconPool icons;
      if (job.local && !job.localPath.empty()) {
        icons.setLocalFolder(job.localPath.c_str());
      }
      job.entries.reserve(job.names.size());
      for (const auto& name : job.names) {
        if (g_cancellable_is_cancelled(cancellable) != FALSE) {
          g_task_return_boolean(task, TRUE);
          return;
        }
        const auto child = gioFile(job.folder->child(name));
        GError* error = nullptr;
        const GioPtr<GFileInfo> info(
            g_file_query_info(child.get(), attributes.c_str(), G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error)
        );
        if (!info) {
          const bool cancelled = error != nullptr && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
          g_clear_error(&error);
          if (!cancelled) {
            job.fallbackToFull = true;
          }
          g_task_return_boolean(task, TRUE);
          return;
        }
        job.entries.push_back(readEntry(info.get(), job.folder, icons, job.local, job.trash));
      }
      g_task_return_boolean(task, TRUE);
    });
    g_object_unref(task);
  }

  void applyInPlacePatch(std::vector<DirectoryEntry> patched, bool invalidateMetadata) {
    if (snapshot.entries.isCatalogue()) {
      begin(true, invalidateMetadata);
      return;
    }
    std::vector<DirectoryEntry> nextEntries(snapshot.entries.begin(), snapshot.entries.end());
    const bool matchByIdentity = !monitored();
    bool changed = false;

    for (auto& entry : patched) {
      const auto idx = identities.findIndex(entry.name);
      if (!idx || *idx >= nextEntries.size()) {
        begin(true, invalidateMetadata);
        return;
      }
      const auto& prev = nextEntries[*idx];
      if (entry.symlink
          || prev.symlink
          || entry.type != prev.type
          || entry.hidden != prev.hidden
          || entry.displayName() != prev.displayName()) {
        begin(true, invalidateMetadata);
        return;
      }
      if (resolveId) {
        entry.id = resolveId(entry);
      } else if (matchByIdentity) {
        const auto matched = identities.findMatching(entry);
        if (!matched || *matched != prev.id) {
          begin(true, invalidateMetadata);
          return;
        }
        entry.id = prev.id;
      } else {
        entry.id = prev.id;
      }
      if (entry.type == FileType::Directory) {
        if (const auto icon = iconOverrides.find(entry.name); icon != iconOverrides.end()) {
          entry.icon = icon->second;
        }
      }
      retainMedia(entry);
      if (!sameEntry(prev, entry) || prev.id != entry.id || !sameIcon(prev.icon, entry.icon)) {
        nextEntries[*idx] = std::move(entry);
        changed = true;
      }
    }

    if (!changed) {
      if (dirty || !monitorChangedChildren.empty()) {
        schedule();
      } else {
        syncProbe();
      }
      return;
    }

    const auto now = std::chrono::steady_clock::now();
    ++snapshot.generation;
    lastPublished = now;
    lastChecked = now;
    entriesAccessInvalidated = false;
    snapshot.entries = DirectoryEntries(std::move(nextEntries));
    identities.index(snapshot.entries);
    const auto currentScan = scan;
    notify();
    if (scan != currentScan) {
      return;
    }
    if (dirty || !monitorChangedChildren.empty()) {
      schedule();
    } else {
      syncProbe();
    }
  }

  bool complete(std::optional<FileError> error) {
    const auto now = std::chrono::steady_clock::now();
    lastScanDuration = std::chrono::duration_cast<std::chrono::milliseconds>(now - scanStarted);
    lastChecked = now;
    scan->enumerating = false;
    closeEnumerator(scan->enumerator.get());
    scan->enumerator.reset();
    scan->mount = {};
    if (updatesDeferred && scan->background && !error) {
      scan->accessPending = false;
      scan->filesystemPending = false;
      deferredRefresh = true;
      deferredInvalidateFacts = deferredInvalidateFacts || scan->invalidateCatalogueFacts;
      if (!scan->silent) {
        dirty = true;
      }
      return false;
    }
    const bool churned = dirty;
    if (churned && now - lastPublished < kChurnPublishInterval) {
      stopScan(scan->silent);
      schedule();
      return false;
    }
    // Without active polling, retry once before surfacing the error (testUnpolledReadRecovery). Deferred updates
    // retry when they resume (testAutomountPatchAndRetry).
    const bool retryOnProbe = canProbe();
    if (scan->silent
        && error
        && snapshot.status == DirectoryStatus::Ready
        && (needsProbe() || monitored())
        && (retryOnProbe || updatesDeferred || silentScanErrors == 0)
        && (error->kind == FileErrorKind::Unavailable
            || error->kind == FileErrorKind::NotMounted
            || error->kind == FileErrorKind::Other)) {
      // Keep the last good listing and its metadata together, even if a late GIO reply arrives.
      scan->accessPending = false;
      scan->filesystemPending = false;
      recordProbeError(silentScanErrors);
      if (churned || !retryOnProbe) {
        schedule();
      } else {
        syncProbe();
      }
      return false;
    }
    // A folder that keeps changing still publishes its latest complete scan at that interval, then rescans.
    if (churned && !resolveId) {
      reconcileChurnedIdentities();
    }
    // Local GIO enumeration needs the same custom icons as the native listing.
    if (scan->local && !scan->network) {
      collectIconCandidates();
    }
    for (auto& entry : scan->entries) {
      retainMedia(entry);
    }
    auto nextEntries =
        scan->catalogue ? DirectoryEntries(std::move(*scan->catalogue)) : DirectoryEntries(std::move(scan->entries));
    // Native entries already carry the known link kinds; a catalogue keeps them in an overlay.
    if (nextEntries.isCatalogue() && !scan->directoryLinks.empty()) {
      nextEntries = nextEntries.withDirectoryLinks(scan->directoryLinks);
    }
    if (!error) {
      sawUnmounted = false;
      silentScanErrors = 0;
    }
    if (scan->silent
        && !error
        && !churned
        && snapshot.status == DirectoryStatus::Ready
        && sameListing(snapshot.entries, nextEntries)) {
      // The listing settles every earlier event, so names that came and went need no record.
      identities.index(snapshot.entries);
      entriesAccessInvalidated = false;
      const auto currentScan = scan;
      lastPublished = now;
      if (scan->invalidateCatalogueFacts && snapshot.entries.isCatalogue() && !factsOrder.empty()) {
        std::vector<std::size_t> cached(factsOrder.begin(), factsOrder.end());
        forceRefreshFacts(cached);
      } else {
        scheduleFacts();
      }
      if (scan->invalidateCatalogueFacts && scan->local && !scan->network) {
        if (scan->iconCandidates->empty()) {
          iconsRead(0, {});
        } else {
          resolveIcons();
        }
      }
      if (scan == currentScan) {
        metadataCompleted();
      }
      if (scan == currentScan) {
        if (scan->stamp) {
          updateStamp(*scan->stamp);
        } else {
          syncProbe();
        }
      }
      return true;
    }
    if (scan->silent) {
      ++snapshot.generation;
    }
    lastPublished = now;
    const auto replaced = snapshot.entries.size();
    snapshot.entries = std::move(nextEntries);
    namesFingerprintValid = false;
    const bool acknowledgeAdditions = haveListing && monitor && !error;
    if (!unannouncedIds.empty() || acknowledgeAdditions) {
      auto pending = std::move(unannouncedIds);
      unannouncedIds.clear();
      for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
        const auto entry = snapshot.entries.brief(i);
        if (pending.contains(entry.id)
            || (acknowledgeAdditions && !identities.find(entry.name) && !identities.changed(entry.name))) {
          unannouncedIds.insert(entry.id);
        }
      }
    }
    haveListing = !error;
    factsRequested.clear();
    factsForced.clear();
    factsOrder.clear();
    // Media facts for names the listing no longer contains are stale; the probe cache keeps only listed names.
    if (!mediaByName.empty()) {
      std::unordered_set<std::string_view, NameHash, std::equal_to<>> listed;
      listed.reserve(snapshot.entries.size());
      for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
        listed.insert(snapshot.entries.brief(i).name);
      }
      for (auto media = mediaByName.begin(); media != mediaByName.end();) {
        if (!listed.contains(std::string_view(media->first))) {
          media = mediaByName.erase(media);
        } else {
          ++media;
        }
      }
    }
    unsniffed = {scan->sniff->begin(), scan->sniff->end()};
    snapshot.contentTypesPending = !error && !scan->sniff->empty();
    const bool trim = std::max(replaced, snapshot.entries.size()) >= kHeapTrimEntries;
    entriesAccessInvalidated = false;
    identities.index(snapshot.entries);
    if (!resolveId) {
      // The published entries carry the scan's names and IDs; only other names stay in the change table.
      for (const auto& [name, id] : scan->identities) {
        if (identities.find(name) != id) {
          identities.set(name, id);
        }
      }
      scan->identities = {};
    }
    snapshot.error = std::move(error);
    if (snapshot.location->isTrash() && snapshot.error && snapshot.error->kind == FileErrorKind::Unsupported) {
      snapshot.error->message = i18n::tr("location.listing.trash-unavailable");
    }
    snapshot.incrementalResults = false;
    snapshot.status = snapshot.error ? DirectoryStatus::Error : DirectoryStatus::Ready;
    if (snapshot.error) {
      g_cancellable_cancel(scan->cancellable.get());
      invalidateMetadata(false);
    } else {
      if (!scan->silent || (!scan->accessPending && !scan->filesystemPending)) {
        publishMetadata();
      }
      if (scan->folder->isAdmin()) {
        queryMetadata();
      }
    }
    notifyProbeActivity();
    const auto published = scan;
    // Requests for rows streamed while loading waited for this listing.
    queueMedia();
    notify();
    if (trim) {
      scheduleHeapTrim();
    }
    // The observer may have navigated; only this scan's changes still need a rescan.
    if (scan == published) {
      if (churned) {
        schedule();
      } else if (!snapshot.error) {
        if (scan->stamp) {
          updateStamp(*scan->stamp);
        } else {
          syncProbe();
        }
      }
    }
    if (scan == published && !snapshot.error && scan->local) {
      if (scan->iconCandidates->empty()) {
        iconsRead(0, {}); // Nothing to read: drop the previous listing's icons.
      } else {
        resolveIcons();
      }
    }
    return true;
  }
};

// Process-wide main-thread coordinator deduplicating periodic probes by location URI across
// split panes, tabs, and windows, and rotating bounded visible-child in-place edit probes.
struct luciole::DirectorySession::State::ProbeCoordinator {
  using State = luciole::DirectorySession::State;

  struct ProbeJob {
    explicit ProbeJob(luciole::Location loc) : location(std::move(loc)) {}
    luciole::Location location;
    std::optional<std::string> nativePath;
    bool hasAutomount = false;
    std::optional<luciole::MountConfiguration> mountConfig;
    std::function<bool()> automountMountedCheck;
    std::function<std::optional<std::uint64_t>()> deviceOverride;
    std::vector<std::uint64_t> expectedDevices;
    std::optional<std::uint64_t> observedDevice;
    std::vector<luciole::DirectoryStamp> knownStamps;
    bool anyUnstamped = false;
    bool allKnownUnstamped = false;
    bool forceUnstamped = false;
    bool forceStaticStamp = false;
    bool enumerateFallback = false;
    std::vector<std::string> childNames;
    std::unordered_set<std::string, NameHash, std::equal_to<>> wantedChildren;
    std::size_t nextCursor = 0;
    bool cancelled = false;
    bool probedChildren = false;
    bool enumerated = false;
    bool enumerationComplete = false;
    ProbeStatus status = ProbeStatus::Failed;
    std::optional<luciole::DirectoryStamp> stamp;
    NameFingerprint nameFingerprint;
    std::vector<ChildObservation> observations;
  };

  static bool shouldProbeChildren(const ProbeJob& job) {
    if (job.childNames.empty()) {
      return false;
    }
    if (job.anyUnstamped || !job.stamp || !job.stamp->usable()) {
      return true;
    }
    return std::ranges::any_of(job.knownStamps, [&](const auto& known) { return known == *job.stamp; });
  }

  static void enumerateNativeNames(int dirfd, ProbeJob& job, GCancellable* cancellable) {
    const int dupFd = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
      return;
    }
    DIR* dir = ::fdopendir(dupFd);
    if (dir == nullptr) {
      ::close(dupFd);
      return;
    }
    job.enumerated = true;
    job.enumerationComplete = true;
    for (;;) {
      if (g_cancellable_is_cancelled(cancellable) != FALSE) {
        job.cancelled = true;
        job.enumerationComplete = false;
        break;
      }
      errno = 0;
      const dirent* entry = ::readdir(dir);
      if (entry == nullptr) {
        if (errno != 0) {
          job.enumerationComplete = false;
        }
        break;
      }
      const std::string_view name(entry->d_name);
      if (name.empty() || name == "." || name == "..") {
        continue;
      }
      if (job.nameFingerprint.count >= kMaxFallbackEnumEntries) {
        job.enumerationComplete = false;
        break;
      }
      job.nameFingerprint.add(name);
    }
    ::closedir(dir);
  }

  static void probeNative(ProbeJob& job, GCancellable* cancellable) {
    const auto isMounted = [&] {
      if (job.automountMountedCheck) {
        return job.automountMountedCheck();
      }
      return !job.mountConfig
          || luciole::mountState(*job.mountConfig, luciole::readMountedFilesystems())
          == luciole::SystemMountState::Mounted;
    };
    if (job.hasAutomount && !isMounted()) {
      job.status = ProbeStatus::Unmounted;
      return;
    }
    struct statx info{};
    if (::statx(
            AT_FDCWD, job.nativePath->c_str(), AT_STATX_FORCE_SYNC | AT_NO_AUTOMOUNT,
            STATX_INO | STATX_NLINK | STATX_MTIME | STATX_CTIME, &info
        )
        != 0) {
      job.status = ProbeStatus::Failed;
      return;
    }
    const auto realDev = static_cast<std::uint64_t>(makedev(info.stx_dev_major, info.stx_dev_minor));
    const auto dev = job.deviceOverride ? job.deviceOverride().value_or(realDev) : realDev;
    job.observedDevice = dev;
    const bool deviceChanged =
        job.hasAutomount && !job.expectedDevices.empty() && !std::ranges::contains(job.expectedDevices, dev);
    if (job.hasAutomount) {
#ifdef STATX_ATTR_AUTOMOUNT
      if ((info.stx_attributes_mask & STATX_ATTR_AUTOMOUNT) != 0 && (info.stx_attributes & STATX_ATTR_AUTOMOUNT) != 0) {
        job.status = ProbeStatus::Unmounted;
        return;
      }
#endif
      // Distinguish a concurrent unmount race from a remount that acquired a different anonymous st_dev.
      if (deviceChanged && !isMounted()) {
        job.status = ProbeStatus::Unmounted;
        return;
      }
    }
    job.status = ProbeStatus::Ok;
    if (job.forceStaticStamp) {
      job.stamp = staticDirectoryStamp();
    } else if (job.forceUnstamped) {
      job.stamp = luciole::DirectoryStamp{};
    } else {
      job.stamp = luciole::readStatxStamp(info);
    }
    if (deviceChanged) {
      return;
    }
    const bool needFallbackEnum = job.enumerateFallback && (!job.stamp || !job.stamp->usable());
    const bool needChildren = shouldProbeChildren(job);
    if ((!needFallbackEnum && !needChildren) || g_cancellable_is_cancelled(cancellable) != FALSE) {
      return;
    }
    const int dirfd = ::open(job.nativePath->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
      return;
    }
    struct stat dirStat{};
    if (::fstat(dirfd, &dirStat) == 0
        && static_cast<std::uint64_t>(dirStat.st_dev) == realDev
        && dirStat.st_ino == info.stx_ino) {
      if (needFallbackEnum) {
        enumerateNativeNames(dirfd, job, cancellable);
      }
      if (!job.cancelled && needChildren) {
        job.probedChildren = true;
        job.observations.reserve(job.childNames.size());
        for (const auto& name : job.childNames) {
          if (g_cancellable_is_cancelled(cancellable) != FALSE) {
            job.cancelled = true;
            break;
          }
          struct statx childSt{};
          if (::statx(
                  dirfd, name.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_FORCE_SYNC,
                  STATX_INO | STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_MTIME | STATX_CTIME, &childSt
              )
              == 0) {
            job.observations.push_back(observeStatxChild(name, childSt));
          } else if (errno == ENOENT) {
            ChildObservation missing;
            missing.name = name;
            missing.fromStatx = true;
            job.observations.push_back(std::move(missing));
          }
        }
      }
    }
    ::close(dirfd);
  }

  static void probeGvfsFallbackEnum(GFile* folder, ProbeJob& job, GCancellable* cancellable) {
    GError* error = nullptr;
    const luciole::GioPtr<GFileEnumerator> enumerator(g_file_enumerate_children(
        folder, kProviderEnumStampAttributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error
    ));
    if (!enumerator) {
      job.cancelled = error != nullptr && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error(&error);
      job.status = ProbeStatus::Failed;
      return;
    }
    job.status = ProbeStatus::Ok;
    job.enumerated = true;
    job.enumerationComplete = true;
    for (;;) {
      GError* iterError = nullptr;
      const luciole::GioPtr<GFileInfo> childInfo(
          g_file_enumerator_next_file(enumerator.get(), cancellable, &iterError)
      );
      if (!childInfo) {
        if (iterError != nullptr) {
          job.cancelled = g_error_matches(iterError, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE;
          g_clear_error(&iterError);
          job.enumerationComplete = false;
          job.enumerated = false;
          job.status = ProbeStatus::Failed;
        }
        break;
      }
      const char* rawName = g_file_info_get_name(childInfo.get());
      if (rawName == nullptr || *rawName == '\0') {
        continue;
      }
      const std::string_view name(rawName);
      if (name == "." || name == "..") {
        continue;
      }
      if (job.nameFingerprint.count >= kMaxFallbackEnumEntries) {
        job.enumerationComplete = false;
        break;
      }
      job.nameFingerprint.add(name);
      if (job.wantedChildren.contains(name)) {
        job.observations.push_back(observeInfoChild(std::string(name), childInfo.get()));
      }
    }
    g_file_enumerator_close(enumerator.get(), nullptr, nullptr);
    if (job.status == ProbeStatus::Ok && !job.cancelled && !job.stamp.has_value()) {
      job.stamp = luciole::DirectoryStamp{};
    }
  }

  static void probeGvfs(ProbeJob& job, GCancellable* cancellable) {
    const auto folder = luciole::gioFile(job.location);
    if (job.enumerateFallback && job.allKnownUnstamped) {
      probeGvfsFallbackEnum(folder.get(), job, cancellable);
      return;
    }
    if (job.allKnownUnstamped) {
      job.status = ProbeStatus::Ok;
      job.stamp = luciole::DirectoryStamp{};
    } else {
      GError* error = nullptr;
      const luciole::GioPtr<GFileInfo> info(g_file_query_info(
          folder.get(), kProviderStampAttributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error
      ));
      if (!info) {
        job.cancelled = error != nullptr && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&error);
        job.status = ProbeStatus::Failed;
        return;
      }
      job.status = ProbeStatus::Ok;
      if (job.forceStaticStamp) {
        job.stamp = staticDirectoryStamp();
      } else if (job.forceUnstamped) {
        job.stamp = luciole::DirectoryStamp{};
      } else {
        job.stamp = readInfoStamp(info.get(), false);
      }
      const bool stampChangedForAll = job.stamp
          && job.stamp->usable()
          && !job.anyUnstamped
          && std::ranges::none_of(job.knownStamps, [&](const auto& known) { return known == *job.stamp; });
      if (job.enumerateFallback && !stampChangedForAll) {
        probeGvfsFallbackEnum(folder.get(), job, cancellable);
        return;
      }
    }
    if (!shouldProbeChildren(job) || g_cancellable_is_cancelled(cancellable) != FALSE) {
      return;
    }
    job.probedChildren = true;
    job.observations.reserve(job.childNames.size());
    for (const auto& name : job.childNames) {
      if (g_cancellable_is_cancelled(cancellable) != FALSE) {
        job.cancelled = true;
        break;
      }
      const auto child = luciole::gioFile(job.location.child(name));
      GError* childError = nullptr;
      const luciole::GioPtr<GFileInfo> childInfo(g_file_query_info(
          child.get(), kProviderChildStampAttributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &childError
      ));
      if (childInfo) {
        job.observations.push_back(observeInfoChild(name, childInfo.get()));
      } else {
        const bool cancelled = childError != nullptr && g_error_matches(childError, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        const bool missing = childError != nullptr && g_error_matches(childError, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
        g_clear_error(&childError);
        if (cancelled) {
          job.cancelled = true;
          break;
        }
        if (missing) {
          ChildObservation missingObs;
          missingObs.name = name;
          job.observations.push_back(std::move(missingObs));
        }
      }
    }
  }

  struct Entry : std::enable_shared_from_this<Entry> {
    std::string uri;
    luciole::Location location;
    std::optional<std::string> nativePath;
    std::unordered_map<State*, std::weak_ptr<State>> subscribers;
    guint timer = 0;
    std::chrono::milliseconds scheduledDelay{0};
    bool running = false;
    std::uint64_t serial = 0;
    luciole::GioPtr<GCancellable> cancellable;
    std::chrono::steady_clock::time_point probeStarted;
    std::chrono::milliseconds probeInterval{std::chrono::seconds(1)};
    std::chrono::milliseconds lastProbeDuration{0};
    std::chrono::steady_clock::time_point nextFallbackAt;
    std::chrono::milliseconds fallbackInterval{std::chrono::seconds(10)};
    std::chrono::milliseconds lastFallbackDuration{0};
    std::uint8_t probeErrors = 0;
    std::size_t childCursor = 0;

    explicit Entry(luciole::Location value) : uri(value.uri()), location(std::move(value)) {
      if (uri.starts_with("file:")) {
        nativePath = location.nativePath();
      }
    }

    ~Entry() { cancel(); }

    void cancel() {
      ++serial;
      if (timer != 0) {
        g_source_remove(std::exchange(timer, 0));
      }
      if (cancellable) {
        g_cancellable_cancel(cancellable.get());
        cancellable.reset();
      }
      running = false;
    }

    std::vector<std::shared_ptr<State>> liveSubscribers() {
      std::vector<std::shared_ptr<State>> active;
      for (auto it = subscribers.begin(); it != subscribers.end();) {
        if (auto owner = it->second.lock(); owner && owner->canProbe()) {
          active.push_back(std::move(owner));
          ++it;
        } else {
          it = subscribers.erase(it);
        }
      }
      std::ranges::sort(active, [](const auto& a, const auto& b) { return a.get() < b.get(); });
      return active;
    }

    struct Cadence {
      std::chrono::milliseconds minInterval{std::chrono::seconds(1)};
      std::chrono::milliseconds maxInterval{std::chrono::seconds(5)};
      std::chrono::milliseconds fallbackMinInterval{std::chrono::seconds(10)};
      std::chrono::milliseconds fallbackMaxInterval{std::chrono::seconds(30)};
      std::chrono::milliseconds reconcileMinInterval{std::chrono::seconds(30)};
      std::chrono::milliseconds reconcileMaxInterval{std::chrono::seconds(60)};
      bool anyUnstamped = false;
      bool allUnstamped = true;
      bool anyNeedsFastTick = false;
      bool useProviderProbe = false;
      bool fastFallbackMode = false;
      bool wantsFallbackEnum = false;
    };

    Cadence computeCadence(const std::vector<std::shared_ptr<State>>& active) const {
      Cadence cadence;
      bool first = true;
      bool anyForceProvider = false;
      bool anyNonAuthoritative = false;
      for (const auto& owner : active) {
        const auto minVal = owner->probePolicy.minInterval;
        const auto maxVal = owner->probePolicy.maxInterval;
        const auto fbMin = owner->probePolicy.fallbackMinInterval;
        const auto fbMax = owner->probePolicy.fallbackMaxInterval;
        const auto recMin = owner->probePolicy.reconcileMinInterval;
        const auto recMax = owner->probePolicy.reconcileMaxInterval;
        if (first) {
          cadence.minInterval = minVal;
          cadence.maxInterval = maxVal;
          cadence.fallbackMinInterval = fbMin;
          cadence.fallbackMaxInterval = fbMax;
          cadence.reconcileMinInterval = recMin;
          cadence.reconcileMaxInterval = recMax;
          first = false;
        } else {
          cadence.minInterval = std::min(cadence.minInterval, minVal);
          cadence.maxInterval = std::min(cadence.maxInterval, maxVal);
          cadence.fallbackMinInterval = std::min(cadence.fallbackMinInterval, fbMin);
          cadence.fallbackMaxInterval = std::min(cadence.fallbackMaxInterval, fbMax);
          cadence.reconcileMinInterval = std::min(cadence.reconcileMinInterval, recMin);
          cadence.reconcileMaxInterval = std::min(cadence.reconcileMaxInterval, recMax);
        }
        if (!owner->stampSupported) {
          cadence.anyUnstamped = true;
        } else {
          cadence.allUnstamped = false;
        }
        if (owner->stampSupported || owner->hasProbeChildren()) {
          cadence.anyNeedsFastTick = true;
        }
        if (owner->probePolicy.forceProviderProbe) {
          anyForceProvider = true;
        }
        if (owner->stampNonAuthoritative) {
          anyNonAuthoritative = true;
        }
      }
      cadence.useProviderProbe = !nativePath || anyForceProvider;
      cadence.fastFallbackMode = cadence.anyUnstamped || anyNonAuthoritative;
      cadence.wantsFallbackEnum = cadence.fastFallbackMode || cadence.useProviderProbe;
      return cadence;
    }

    std::chrono::milliseconds effectiveFallbackDelay(const Cadence& cadence) const {
      const auto minVal = cadence.fastFallbackMode ? cadence.fallbackMinInterval : cadence.reconcileMinInterval;
      const auto maxVal = cadence.fastFallbackMode ? cadence.fallbackMaxInterval : cadence.reconcileMaxInterval;
      const auto slowCap = cadence.fastFallbackMode ? kMaxSlowFallbackInterval : kMaxSlowReconcileInterval;
      return std::clamp(std::max(fallbackInterval, 10 * lastFallbackDuration), minVal, std::max(maxVal, slowCap));
    }

    void schedule() {
      const auto active = liveSubscribers();
      if (active.empty() || running) {
        return;
      }
      const auto cadence = computeCadence(active);
      const auto now = std::chrono::steady_clock::now();
      std::chrono::milliseconds delay{0};
      if (probeErrors > 0) {
        delay =
            kProbeErrorBackoffFactors[probeErrors - 1] * std::min(std::chrono::milliseconds{5000}, cadence.maxInterval);
      } else {
        const auto fastDelay = std::clamp(
            std::max(probeInterval, 10 * lastProbeDuration), cadence.minInterval,
            std::max(cadence.maxInterval, kMaxSlowProbeInterval)
        );
        if (cadence.wantsFallbackEnum) {
          const auto fbDelay = effectiveFallbackDelay(cadence);
          if (nextFallbackAt == std::chrono::steady_clock::time_point{}) {
            nextFallbackAt = now + fbDelay;
          }
          const auto untilFallback = nextFallbackAt > now
              ? std::chrono::duration_cast<std::chrono::milliseconds>(nextFallbackAt - now)
              : std::chrono::milliseconds{0};
          if (!cadence.anyNeedsFastTick) {
            delay = std::max(untilFallback, std::chrono::milliseconds{10});
          } else {
            delay = std::min(fastDelay, std::max(untilFallback, cadence.minInterval));
          }
        } else {
          delay = fastDelay;
        }
      }
      if (timer != 0) {
        if (delay >= scheduledDelay) {
          return;
        }
        g_source_remove(std::exchange(timer, 0));
      }
      scheduledDelay = delay;
      const auto fire = [](gpointer data) -> gboolean {
        if (const auto self = static_cast<std::weak_ptr<Entry>*>(data)->lock()) {
          self->timer = 0;
          self->start();
        }
        return G_SOURCE_REMOVE;
      };
      auto* payload = new std::weak_ptr<Entry>(weak_from_this());
      auto destroy = [](gpointer data) { delete static_cast<std::weak_ptr<Entry>*>(data); };
      if (delay >= std::chrono::seconds(1) && delay.count() % 1000 == 0) {
        timer = g_timeout_add_seconds_full(
            G_PRIORITY_LOW, static_cast<guint>(delay.count() / 1000), fire, payload, destroy
        );
      } else {
        timer = g_timeout_add_full(G_PRIORITY_LOW, static_cast<guint>(delay.count()), fire, payload, destroy);
      }
    }

    static std::vector<std::string> collectChildCandidates(const std::vector<std::shared_ptr<State>>& active) {
      std::vector<std::vector<std::string>> perSubscriber;
      perSubscriber.reserve(active.size());
      for (const auto& owner : active) {
        auto names = owner->collectProbeChildNames();
        if (!names.empty()) {
          perSubscriber.push_back(std::move(names));
        }
      }
      std::vector<std::string> candidates;
      std::unordered_set<std::string> seen;
      for (std::size_t pos = 0; candidates.size() < kMaxCombinedProbeEntries; ++pos) {
        bool anyAtPos = false;
        for (const auto& list : perSubscriber) {
          if (pos < list.size()) {
            anyAtPos = true;
            if (seen.insert(list[pos]).second) {
              candidates.push_back(list[pos]);
              if (candidates.size() >= kMaxCombinedProbeEntries) {
                break;
              }
            }
          }
        }
        if (!anyAtPos) {
          break;
        }
      }
      return candidates;
    }

    std::pair<std::vector<std::string>, std::size_t>
    selectChildBatch(const std::vector<std::string>& candidates) const {
      if (candidates.empty()) {
        return {{}, childCursor};
      }
      const std::size_t count = candidates.size();
      const std::size_t limit = std::min(count, kMaxChildrenPerProbe);
      std::size_t idx = childCursor % count;
      std::vector<std::string> batch;
      batch.reserve(limit);
      for (std::size_t i = 0; i < limit; ++i) {
        batch.push_back(candidates[idx]);
        idx = (idx + 1) % count;
      }
      return {std::move(batch), idx};
    }

    void start() {
      const auto active = liveSubscribers();
      if (active.empty() || running) {
        return;
      }
      const auto cadence = computeCadence(active);
      const auto now = std::chrono::steady_clock::now();
      if (timer != 0) {
        g_source_remove(std::exchange(timer, 0));
      }
      running = true;
      probeStarted = now;
      const auto runSerial = ++serial;
      cancellable.reset(g_cancellable_new());

      auto job = std::make_shared<ProbeJob>(location);
      job->nativePath = cadence.useProviderProbe ? std::nullopt : nativePath;
      job->allKnownUnstamped = cadence.allUnstamped;
      const auto fbMin = cadence.fastFallbackMode ? cadence.fallbackMinInterval : cadence.reconcileMinInterval;
      const auto slack = std::min({std::chrono::milliseconds{500}, cadence.minInterval / 2, fbMin / 2});
      job->enumerateFallback = cadence.wantsFallbackEnum
          && (!cadence.anyNeedsFastTick
              || (nextFallbackAt != std::chrono::steady_clock::time_point{} && now + slack >= nextFallbackAt));
      for (const auto& owner : active) {
        if (owner->probePolicy.forceUnstamped) {
          job->forceUnstamped = true;
        }
        if (owner->probePolicy.forceStaticStamp) {
          job->forceStaticStamp = true;
        }
        if (owner->automount) {
          job->hasAutomount = true;
          if (owner->automountConfig && !job->mountConfig) {
            job->mountConfig = owner->automountConfig;
          }
          if (owner->probePolicy.automountMountedCheck && !job->automountMountedCheck) {
            job->automountMountedCheck = owner->probePolicy.automountMountedCheck;
          }
        }
        if (owner->probePolicy.probeDeviceOverride && !job->deviceOverride) {
          job->deviceOverride = owner->probePolicy.probeDeviceOverride;
        }
        if (owner->folderIdentity && !std::ranges::contains(job->expectedDevices, owner->folderIdentity->device)) {
          job->expectedDevices.push_back(owner->folderIdentity->device);
        }
        if (owner->lastStamp) {
          if (std::ranges::find(job->knownStamps, *owner->lastStamp) == job->knownStamps.end()) {
            job->knownStamps.push_back(*owner->lastStamp);
          }
        } else {
          job->anyUnstamped = true;
        }
      }
      const auto candidates = collectChildCandidates(active);
      auto [batch, nextCursor] = selectChildBatch(candidates);
      job->childNames = std::move(batch);
      job->nextCursor = nextCursor;
      if (job->enumerateFallback && !job->nativePath && !candidates.empty()) {
        job->wantedChildren.reserve(candidates.size());
        for (const auto& name : candidates) {
          job->wantedChildren.insert(name);
        }
      }

      struct ProbeReply {
        std::weak_ptr<Entry> entry;
        std::uint64_t serial = 0;
        std::shared_ptr<ProbeJob> job;
      };
      LinkWorkers::probes().run(
          [weak = weak_from_this(), runSerial, job = std::move(job)] mutable {
            const auto self = weak.lock();
            if (!self || self->serial != runSerial || !self->cancellable) {
              return false;
            }
            auto* task = g_task_new(
                nullptr, self->cancellable.get(),
                [](GObject*, GAsyncResult*, gpointer data) {
                  const std::unique_ptr<ProbeReply> reply(static_cast<ProbeReply*>(data));
                  LinkWorkers::probes().finished();
                  if (const auto owner = reply->entry.lock()) {
                    owner->finished(reply->serial, *reply->job);
                  }
                },
                new ProbeReply{.entry = weak, .serial = runSerial, .job = job}
            );
            g_task_set_task_data(task, new std::shared_ptr<ProbeJob>(std::move(job)), [](gpointer data) {
              delete static_cast<std::shared_ptr<ProbeJob>*>(data);
            });
            g_task_run_in_thread(task, [](GTask* task, gpointer, gpointer data, GCancellable* cancellable) {
              auto& probe = **static_cast<std::shared_ptr<ProbeJob>*>(data);
              if (g_cancellable_is_cancelled(cancellable) != FALSE) {
                probe.cancelled = true;
              } else if (probe.nativePath) {
                probeNative(probe, cancellable);
              } else {
                probeGvfs(probe, cancellable);
              }
              g_task_return_boolean(task, TRUE);
            });
            g_object_unref(task);
            return true;
          },
          [weak = weak_from_this(), runSerial] {
            if (const auto self = weak.lock(); self && self->serial == runSerial) {
              self->running = false;
              self->cancellable.reset();
              recordProbeError(self->probeErrors);
              self->schedule();
            }
          }
      );
    }

    void finished(std::uint64_t runSerial, const ProbeJob& job) {
      if (runSerial != serial || job.cancelled) {
        return;
      }
      running = false;
      cancellable.reset();
      const auto now = std::chrono::steady_clock::now();
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - probeStarted);
      if (job.enumerated) {
        lastFallbackDuration = elapsed;
      } else {
        lastProbeDuration = elapsed;
      }
      if (job.probedChildren) {
        childCursor = job.nextCursor;
      }
      const auto active = liveSubscribers();
      if (active.empty()) {
        return;
      }
      for (const auto& owner : active) {
        if (owner->probePolicy.onProbe) {
          owner->probePolicy.onProbe();
        }
      }
      if (job.status == ProbeStatus::Unmounted) {
        bool anyRemounted = false;
        for (const auto& owner : active) {
          if (std::exchange(owner->remountOnUnmounted, false)) {
            anyRemounted = true;
            owner->begin(true);
          } else {
            owner->sawUnmounted = true;
          }
        }
        const auto remaining = liveSubscribers();
        if (remaining.empty()) {
          return;
        }
        const auto cadence = computeCadence(remaining);
        if (anyRemounted) {
          probeErrors = 0;
          probeInterval = cadence.minInterval;
        } else {
          probeInterval = std::min(probeInterval * 2, cadence.maxInterval);
        }
        schedule();
        return;
      }
      if (job.status == ProbeStatus::Failed) {
        recordProbeError(probeErrors);
        schedule();
        return;
      }
      probeErrors = 0;
      bool anyChanged = false;
      bool anyStampChanged = false;
      bool anyNonAuthoritative = false;
      for (const auto& owner : active) {
        owner->handleProbeResult(
            job.status, job.stamp, job.observedDevice, job.observations, job.enumerated, job.enumerationComplete,
            job.nameFingerprint, anyChanged, anyStampChanged, anyNonAuthoritative
        );
      }
      if (anyStampChanged) {
        for (const auto& owner : active) {
          owner->stampNonAuthoritative = false;
        }
      } else if (anyNonAuthoritative) {
        for (const auto& owner : active) {
          if (owner->stampSupported) {
            owner->stampNonAuthoritative = true;
          }
        }
      }
      const auto remaining = liveSubscribers();
      const auto cadence = computeCadence(remaining.empty() ? active : remaining);
      probeInterval = anyChanged ? cadence.minInterval : std::min(probeInterval * 2, cadence.maxInterval);
      const auto fbMin = cadence.fastFallbackMode ? cadence.fallbackMinInterval : cadence.reconcileMinInterval;
      const auto fbMax = cadence.fastFallbackMode ? cadence.fallbackMaxInterval : cadence.reconcileMaxInterval;
      if (job.enumerated) {
        fallbackInterval = (anyChanged || anyNonAuthoritative) ? fbMin : std::clamp(fallbackInterval * 2, fbMin, fbMax);
        nextFallbackAt = now + effectiveFallbackDelay(cadence);
      } else if (
          cadence.wantsFallbackEnum && (anyStampChanged || nextFallbackAt == std::chrono::steady_clock::time_point{})
      ) {
        fallbackInterval = fbMin;
        nextFallbackAt = now + effectiveFallbackDelay(cadence);
      }
      if (remaining.empty()) {
        return;
      }
      schedule();
    }
  };

  static ProbeCoordinator& shared() {
    static auto* coordinator = new ProbeCoordinator;
    return *coordinator;
  }

  void sync(const std::shared_ptr<State>& state, bool kickImmediate) {
    if (!state->canProbe()) {
      unsubscribe(state.get(), state->probeUri);
      state->probeUri.clear();
      return;
    }
    const auto& uri = state->snapshot.location->uri();
    if (!state->probeUri.empty() && state->probeUri != uri) {
      unsubscribe(state.get(), state->probeUri);
    }
    state->probeUri = uri;
    auto& entry = m_entries[uri];
    if (!entry) {
      entry = std::make_shared<Entry>(*state->snapshot.location);
      entry->probeInterval = state->probePolicy.minInterval;
      entry->fallbackInterval = (state->stampSupported && !state->stampNonAuthoritative)
          ? state->probePolicy.reconcileMinInterval
          : state->probePolicy.fallbackMinInterval;
    }
    entry->subscribers[state.get()] = state;
    if (kickImmediate) {
      const auto now = std::chrono::steady_clock::now();
      entry->probeErrors = 0;
      entry->probeInterval = state->probePolicy.minInterval;
      if (!state->stampSupported) {
        entry->fallbackInterval = state->probePolicy.fallbackMinInterval;
        entry->nextFallbackAt = now;
      } else if (state->stampNonAuthoritative) {
        const auto focusCooldown = std::min(kUnstampedFocusCooldown, state->probePolicy.fallbackMinInterval);
        entry->fallbackInterval = state->probePolicy.fallbackMinInterval;
        if (now - state->lastChecked >= focusCooldown) {
          entry->nextFallbackAt = now;
        } else if (entry->nextFallbackAt == std::chrono::steady_clock::time_point{}) {
          entry->nextFallbackAt = now + state->probePolicy.fallbackMinInterval;
        }
      } else if (!entry->nativePath || state->probePolicy.forceProviderProbe) {
        if (now - state->lastChecked >= state->probePolicy.reconcileMinInterval) {
          entry->fallbackInterval = state->probePolicy.reconcileMinInterval;
          entry->nextFallbackAt = now;
        } else if (entry->nextFallbackAt == std::chrono::steady_clock::time_point{}) {
          entry->nextFallbackAt = now + state->probePolicy.reconcileMinInterval;
        }
      }
      if (!entry->running) {
        entry->start();
        return;
      }
    } else if (state->silentScanErrors > 0) {
      entry->probeErrors = std::max(entry->probeErrors, state->silentScanErrors);
    }
    entry->schedule();
  }

  void unsubscribe(State* raw, const std::string& uri) {
    if (uri.empty()) {
      return;
    }
    const auto found = m_entries.find(uri);
    if (found == m_entries.end()) {
      return;
    }
    auto& entry = found->second;
    entry->subscribers.erase(raw);
    if (entry->liveSubscribers().empty()) {
      entry->cancel();
      m_entries.erase(found);
    }
  }

  void onActivity(const std::string& uri) {
    const auto found = m_entries.find(uri);
    if (found == m_entries.end()) {
      return;
    }
    auto& entry = found->second;
    const auto active = entry->liveSubscribers();
    if (active.empty()) {
      entry->cancel();
      m_entries.erase(found);
      return;
    }
    const auto cadence = entry->computeCadence(active);
    entry->probeErrors = 0;
    entry->probeInterval = cadence.minInterval;
    entry->fallbackInterval = cadence.fastFallbackMode ? cadence.fallbackMinInterval : cadence.reconcileMinInterval;
    if (cadence.wantsFallbackEnum) {
      entry->nextFallbackAt = std::chrono::steady_clock::now() + entry->effectiveFallbackDelay(cadence);
    }
  }

private:
  std::unordered_map<std::string, std::shared_ptr<Entry>> m_entries;
};

void luciole::DirectorySession::State::syncProbe(bool kickImmediate) {
  ProbeCoordinator::shared().sync(shared_from_this(), kickImmediate);
}

void luciole::DirectorySession::State::unregisterProbe() {
  if (!probeUri.empty()) {
    const auto uri = std::exchange(probeUri, {});
    ProbeCoordinator::shared().unsubscribe(this, uri);
  }
}

void luciole::DirectorySession::State::notifyProbeActivity() {
  if (snapshot.location) {
    ProbeCoordinator::shared().onActivity(snapshot.location->uri());
  }
}

luciole::DirectorySession::DirectorySession(
    std::size_t entryLimit, IdResolver resolveId, LinkTargetCheck linksToDirectory, MediaFactsCheck mediaFacts
)
    : m_state(std::make_shared<State>()) {
  m_state->entryLimit = entryLimit;
  m_state->resolveId = std::move(resolveId);
  m_state->linksToDirectory = linksToDirectory ? std::move(linksToDirectory) : [](const std::string& path) {
    return luciole::linksToDirectory(path);
  };
  m_state->mediaFacts = std::move(mediaFacts);
}

luciole::DirectorySession::~DirectorySession() {
  m_state->changed = {};
  m_state->stop();
}

void luciole::DirectorySession::open(const Location& location) {
  const auto state = m_state;
  state->stop();
  state->identities.clear();
  state->directoryLinkNames.clear();
  state->iconOverrides.clear();
  state->networkFs = false;
  state->automount = false;
  state->sawUnmounted = false;
  state->remountOnUnmounted = false;
  state->silentScanErrors = 0;
  state->automountConfig.reset();
  state->folderIdentity.reset();
  state->visibleEntries.clear();
  state->deferredRefresh = false;
  state->deferredInvalidateFacts = false;
  state->lastStamp.reset();
  state->stampSupported = true;
  state->stampNonAuthoritative = false;
  state->namesFingerprint = {};
  state->namesFingerprintValid = false;
  state->mediaByName.clear();
  state->snapshot.location = location;
  state->snapshot.entries = {};
  state->entriesAccessInvalidated = false;
  state->snapshot.monitorError.reset();
  state->begin();
}

void luciole::DirectorySession::refresh() {
  const auto state = m_state;
  if (state->network) {
    ++state->snapshot.generation;
    state->network->refresh();
    return;
  }
  if (state->snapshot.location) {
    if (!state->monitor) {
      state->snapshot.monitorError.reset();
    }
    state->deferredRefresh = false;
    state->deferredInvalidateFacts = false;
    state->silentScanErrors = 0;
    state->notifyProbeActivity();
    state->begin();
  }
}

void luciole::DirectorySession::revalidate(bool invalidateCatalogueFacts) {
  const auto state = m_state;
  if (state->network) {
    state->network->refresh();
    return;
  }
  if (!state->snapshot.location) {
    return;
  }
  state->notifyProbeActivity();
  if (state->updatesDeferred) {
    state->deferredRefresh = true;
    state->deferredInvalidateFacts = state->deferredInvalidateFacts || invalidateCatalogueFacts;
    return;
  }
  if (state->scan && state->scan->enumerating) {
    state->dirty = true;
    return;
  }
  if (state->snapshot.status == DirectoryStatus::Ready) {
    state->begin(true, invalidateCatalogueFacts);
  } else if (state->snapshot.status == DirectoryStatus::Error) {
    state->begin(false);
  }
}

void luciole::DirectorySession::recheckLinks() {
  const auto state = m_state;
  if (state->network || !state->snapshot.location || state->snapshot.status != DirectoryStatus::Ready) {
    return;
  }
  if (!state->scan || state->scan->enumerating || state->scan->links->empty()) {
    return;
  }
  if (state->updatesDeferred) {
    state->deferredRefresh = true;
    return;
  }
  state->resolveLinks();
}

void luciole::DirectorySession::revalidateChildren(std::vector<std::string> names, bool invalidateMetadata) {
  const auto state = m_state;
  if (state->network || !state->snapshot.location) {
    revalidate(invalidateMetadata);
    return;
  }
  std::vector<std::string> unique;
  std::unordered_set<std::string> seen;
  for (auto& name : names) {
    if (name.empty() || name == "." || name == ".." || name == ".hidden" || name.contains('/')) {
      revalidate(invalidateMetadata);
      return;
    }
    if (seen.insert(name).second) {
      unique.push_back(std::move(name));
    }
  }
  if (unique.empty()) {
    return;
  }
  state->notifyProbeActivity();
  if (state->updatesDeferred) {
    state->deferredRefresh = true;
    state->deferredInvalidateFacts = state->deferredInvalidateFacts || invalidateMetadata;
    return;
  }
  if (unique.size() > kMaxIncrementalBatch
      || state->snapshot.status != DirectoryStatus::Ready
      || state->dirty
      || (state->scan && state->scan->enumerating)
      || state->patchRunning
      || (state->entryLimit > 0 && state->snapshot.entries.size() >= state->entryLimit)
      || state->snapshot.location->isRecent()
      || state->snapshot.location->isAdmin()
      || state->snapshot.location->isNetworkDiscovery()) {
    revalidate(invalidateMetadata);
    return;
  }
  state->beginPatch(std::move(unique), invalidateMetadata);
}

bool luciole::DirectorySession::monitored() const { return m_state->monitored(); }

bool luciole::DirectorySession::automount() const { return m_state->automount; }

std::optional<luciole::FolderIdentity> luciole::DirectorySession::folderIdentity() const {
  return m_state->folderIdentity;
}

void luciole::DirectorySession::setPollingActive(bool active) {
  const auto state = m_state;
  if (state->pollingActive == active) {
    return;
  }
  state->pollingActive = active;
  if (!active) {
    state->remountOnUnmounted = false;
    state->stopProbe();
    return;
  }
  state->remountOnUnmounted = state->automount;
  if (!state->canProbe()) {
    return;
  }
  const auto cooldown = state->stampSupported
      ? std::min(std::chrono::milliseconds{1000}, state->probePolicy.minInterval / 2)
      : std::min(kUnstampedFocusCooldown, state->probePolicy.fallbackMinInterval);
  state->syncProbe(std::chrono::steady_clock::now() - state->lastChecked >= cooldown);
}

void luciole::DirectorySession::setUpdatesDeferred(bool deferred) {
  const auto state = m_state;
  if (state->updatesDeferred == deferred) {
    return;
  }
  state->updatesDeferred = deferred;
  if (deferred) {
    state->stopProbe();
    if (state->timer != 0) {
      g_source_remove(std::exchange(state->timer, 0));
      state->dirty = true;
    }
    return;
  }
  state->flushDeferredUpdates();
}

void luciole::DirectorySession::setVisibleEntries(std::vector<std::uint64_t> ids) {
  if (ids.size() > kMaxVisibleProbeEntries) {
    ids.resize(kMaxVisibleProbeEntries);
  }
  m_state->visibleEntries = std::move(ids);
  if (m_state->canProbe()) {
    m_state->syncProbe();
  }
}

void luciole::DirectorySession::setProbePolicy(ProbePolicy policy) {
  const auto state = m_state;
  if (policy.minInterval < std::chrono::milliseconds{10}) {
    policy.minInterval = std::chrono::milliseconds{10};
  }
  if (policy.maxInterval < policy.minInterval) {
    policy.maxInterval = policy.minInterval;
  }
  if (policy.fallbackMinInterval < std::chrono::milliseconds{10}) {
    policy.fallbackMinInterval = std::chrono::milliseconds{10};
  }
  if (policy.fallbackMaxInterval < policy.fallbackMinInterval) {
    policy.fallbackMaxInterval = policy.fallbackMinInterval;
  }
  if (policy.reconcileMinInterval < std::chrono::milliseconds{10}) {
    policy.reconcileMinInterval = std::chrono::milliseconds{10};
  }
  if (policy.reconcileMaxInterval < policy.reconcileMinInterval) {
    policy.reconcileMaxInterval = policy.reconcileMinInterval;
  }
  state->probePolicy = std::move(policy);
  if (state->probePolicy.forceStaticStamp) {
    state->stampSupported = true;
    state->lastStamp = staticDirectoryStamp();
  } else if (state->probePolicy.forceUnstamped) {
    state->stampSupported = false;
    state->stampNonAuthoritative = false;
    state->lastStamp.reset();
  }
  if (state->canProbe()) {
    state->syncProbe();
  }
}

void luciole::DirectorySession::cancel() {
  const auto state = m_state;
  state->stop();
  state->identities.clear();
  ++state->snapshot.generation;
  state->snapshot.status = DirectoryStatus::Cancelled;
  state->snapshot.contentTypesPending = false;
  state->snapshot.error.reset();
  state->invalidateMetadata(false);
  state->notify();
}

void luciole::DirectorySession::setChangedCallback(std::function<void()> callback) {
  m_state->changed = std::move(callback);
}

const luciole::DirectorySnapshot& luciole::DirectorySession::snapshot() const { return m_state->snapshot; }

void luciole::DirectorySession::setCatalogueEnabled(bool enabled) {
  const auto state = m_state;
  if (state->catalogueEnabled == enabled) {
    return;
  }
  state->catalogueEnabled = enabled;
  if (state->network) {
    return;
  }
  if (state->snapshot.status == DirectoryStatus::Ready
      && !state->snapshot.entries.isCatalogue()
      && state->snapshot.entries.size() <= 512) {
    return;
  }
  if (state->snapshot.location) {
    state->begin();
  }
}

void luciole::DirectorySession::requestMetadata(std::size_t index, std::uint64_t id, std::uint8_t details) {
  m_state->requestFacts(index, id, details);
}

luciole::DirectorySnapshot luciole::DirectorySession::withSearchMedia(DirectorySnapshot search) const {
  return m_state->withSearchMedia(std::move(search));
}
