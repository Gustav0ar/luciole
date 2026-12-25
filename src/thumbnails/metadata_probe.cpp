#include "thumbnails/metadata_probe.h"

#include "fs/entry_access.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"
#include "imaging/image_limits.h"
#include "thumbnails/provider_process.h"
#include "thumbnails/thumbnail_store.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <unistd.h>

namespace {
  std::string stamp(const struct stat& info) {
    return std::format(
        "{}:{}:{}:{}:{}:{}:{}", info.st_dev, info.st_ino, info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec,
        info.st_ctim.tv_sec, info.st_ctim.tv_nsec
    );
  }
  bool matches(const luciole::DirectoryEntry& source, GFileInfo* info) {
    if (source.size
        && (g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_STANDARD_SIZE) != G_FILE_ATTRIBUTE_TYPE_UINT64
            || g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_STANDARD_SIZE) != *source.size)) {
      return false;
    }
    if (source.modifiedSeconds
        && (g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_TIME_MODIFIED) != G_FILE_ATTRIBUTE_TYPE_UINT64
            || g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED) != *source.modifiedSeconds)) {
      return false;
    }
    if (const auto identity = source.identity(); identity && luciole::readFileIdentity(info) != identity) {
      return false;
    }
    if (const auto etag = source.etag(); etag && (!g_file_info_get_etag(info) || *etag != g_file_info_get_etag(info))) {
      return false;
    }
    if (source.contentRevision && luciole::readChangeRevision(info) != source.contentRevision) {
      return false;
    }
    return true;
  }
  bool sameDescriptor(const struct stat& descriptor, GFileInfo* info) {
    if (g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_UNIX_DEVICE) != G_FILE_ATTRIBUTE_TYPE_UINT32
        || g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_UNIX_INODE) != G_FILE_ATTRIBUTE_TYPE_UINT64) {
      return false;
    }
    const auto nanos = g_file_info_has_attribute(info, "time::changed-nsec")
        ? g_file_info_get_attribute_uint32(info, "time::changed-nsec")
        : g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_TIME_CHANGED_USEC) * 1000U;
    return descriptor.st_dev == g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_DEVICE)
        && descriptor.st_ino == g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_UNIX_INODE)
        && descriptor.st_ctim.tv_sec >= 0
        && static_cast<std::uint64_t>(descriptor.st_ctim.tv_sec)
        == g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_CHANGED)
        && descriptor.st_ctim.tv_nsec >= 0
        && static_cast<std::uint64_t>(descriptor.st_ctim.tv_nsec) == nanos;
  }
  luciole::MetadataFields symbolicLinkFields(const std::string& path, GFileInfo* info, GCancellable* cancel) {
    luciole::MetadataFields fields;
    if (g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET)
        == G_FILE_ATTRIBUTE_TYPE_BYTE_STRING) {
      const luciole::GString target(g_filename_display_name(g_file_info_get_symlink_target(info)));
      fields.push_back({i18n::tr("properties.link.target"), target.get()});
    }
    std::error_code error;
    // Resolve the actual pathname before presenting it, preserving symlink/.. semantics.
    const auto resolved = std::filesystem::canonical(path, error);
    if (error) {
      fields.push_back({i18n::tr("properties.link.target-status"), luciole::errnoError(error.value()).message});
    } else {
      const luciole::GString target(g_filename_display_name(resolved.c_str()));
      fields.push_back({i18n::tr("properties.link.resolved-target"), target.get()});
    }
    struct stat named{};
    // Publish only if the link's own inode and change time still match the no-follow query.
    if (g_cancellable_is_cancelled(cancel) || ::lstat(path.c_str(), &named) < 0 || !sameDescriptor(named, info)) {
      return {};
    }
    return fields;
  }
  std::string formatTimestamp(GDateTime* date, luciole::TimeFormat timeFormat) {
    const int hour24 = g_date_time_get_hour(date);
    const int minute = g_date_time_get_minute(date);
    std::string clock;
    if (timeFormat == luciole::TimeFormat::Hour12) {
      const int hour12 = hour24 % 12 == 0 ? 12 : hour24 % 12;
      clock =
          i18n::tr(hour24 >= 12 ? "view.time.pm" : "view.time.am", "time", std::format("{}:{:02d}", hour12, minute));
    } else {
      clock = std::format("{:02d}:{:02d}", hour24, minute);
    }
    return std::format(
        "{:04d}-{:02d}-{:02d} {}", g_date_time_get_year(date), g_date_time_get_month(date),
        g_date_time_get_day_of_month(date), clock
    );
  }
  luciole::MetadataFields commonFields(GFileInfo* info, luciole::TimeFormat timeFormat) {
    luciole::MetadataFields fields;
    struct Account {
      const char* attribute;
      const char* labelKey;
      luciole::MetadataRole role;
    };
    for (const auto& [attribute, label, role] :
         {Account{G_FILE_ATTRIBUTE_OWNER_USER, "common.owner", luciole::MetadataRole::Owner},
          Account{G_FILE_ATTRIBUTE_OWNER_GROUP, "common.group", luciole::MetadataRole::Group}}) {
      if (g_file_info_get_attribute_type(info, attribute) == G_FILE_ATTRIBUTE_TYPE_STRING) {
        const char* text = g_file_info_get_attribute_string(info, attribute);
        if (text && *text) {
          const luciole::GString valid(g_utf8_make_valid(text, -1));
          fields.push_back({i18n::tr(label), valid.get(), false, false, role});
        }
      }
    }
    if (g_file_info_get_attribute_type(info, G_FILE_ATTRIBUTE_UNIX_MODE) == G_FILE_ATTRIBUTE_TYPE_UINT32) {
      fields.push_back(
          {i18n::tr("common.permissions"),
           std::format("{:04o}", g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777U), false,
           false, luciole::MetadataRole::Permissions}
      );
    }
    for (const auto& [attribute, label] :
         {std::pair{G_FILE_ATTRIBUTE_TIME_CREATED, "common.created"},
          std::pair{G_FILE_ATTRIBUTE_TIME_ACCESS, "common.accessed"}}) {
      if (g_file_info_get_attribute_type(info, attribute) != G_FILE_ATTRIBUTE_TYPE_UINT64) {
        continue;
      }
      const auto seconds = g_file_info_get_attribute_uint64(info, attribute);
      const std::unique_ptr<GDateTime, decltype(&g_date_time_unref)> date(
          seconds <= G_MAXINT64 ? g_date_time_new_from_unix_local(static_cast<gint64>(seconds)) : nullptr,
          &g_date_time_unref
      );
      if (date) {
        fields.push_back({i18n::tr(label), formatTimestamp(date.get(), timeFormat), false});
      }
    }
    return fields;
  }
  luciole::MetadataFields launcherFields(int fd, GCancellable* cancel) {
    constexpr std::size_t limit = 256U * 1024U;
    std::array<char, 4096> buffer{};
    std::string bytes;
    while (bytes.size() <= limit && !g_cancellable_is_cancelled(cancel)) {
      const auto count = ::read(fd, buffer.data(), std::min(buffer.size(), limit + 1 - bytes.size()));
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count < 0) {
        return {};
      }
      if (count == 0) {
        break;
      }
      bytes.append(buffer.data(), static_cast<std::size_t>(count));
    }
    if (bytes.size() > limit || bytes.contains('\0') || g_cancellable_is_cancelled(cancel)) {
      return {};
    }
    const std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> file(g_key_file_new(), &g_key_file_unref);
    if (!g_key_file_load_from_data(file.get(), bytes.data(), bytes.size(), G_KEY_FILE_NONE, nullptr)) {
      return {};
    }
    const luciole::GString type(g_key_file_get_string(file.get(), "Desktop Entry", "Type", nullptr));
    if (!type || (std::string_view(type.get()) != "Application" && std::string_view(type.get()) != "Link")) {
      return {};
    }
    luciole::MetadataFields fields;
    for (const auto& [key, label] :
         {std::pair{
              "Name",
              std::string_view(type.get()) == "Application" ? "properties.desktop-entry.application"
                                                            : "properties.desktop-entry.link-name"
          },
          std::pair{"Comment", "properties.desktop-entry.description"}}) {
      const luciole::GString value(g_key_file_get_locale_string(file.get(), "Desktop Entry", key, nullptr, nullptr));
      if (value
          && *value
          && std::string_view(value.get()).size() <= 2048
          && g_utf8_validate(value.get(), -1, nullptr)) {
        fields.push_back({i18n::tr(label), value.get()});
      }
    }
    return fields;
  }
  luciole::MetadataFields imageFields(std::string_view data) {
    const auto root = nlohmann::json::parse(data, nullptr, false);
    const auto rows = root.find("fields");
    if (rows == root.end() || !rows->is_array() || rows->size() > 24) {
      return {};
    }
    luciole::MetadataFields fields;
    for (const auto& row : *rows) {
      if (!row.is_object()
          || !row.contains("label")
          || !row.contains("value")
          || !row["label"].is_string()
          || !row["value"].is_string()
          || (row.contains("preview") && !row["preview"].is_boolean())) {
        return {};
      }
      const auto label = row["label"].get<std::string>(), value = row["value"].get<std::string>();
      if (label.size() > 64
          || value.size() > 2048
          || !g_utf8_validate(label.c_str(), -1, nullptr)
          || !g_utf8_validate(value.c_str(), -1, nullptr)) {
        return {};
      }
      // The worker has no catalog; it sends label keys, and keys or bare numbers for these values.
      std::string text = value;
      if (label == "properties.image.orientation" || label == "properties.image.color") {
        text = i18n::tr(value);
      } else if (label == "properties.image.bit-depth") {
        text = i18n::tr("properties.image.bit-depth-value", "value", value);
      }
      fields.push_back({i18n::tr(label), std::move(text), row.value("preview", true)});
    }
    return fields;
  }

  // The columns' view of the same worker output.
  luciole::EntryMedia imageFacts(std::string_view data) {
    const auto root = nlohmann::json::parse(data, nullptr, false);
    const auto number = [&](const char* key) -> std::optional<std::uint64_t> {
      const auto found = root.find(key);
      return found != root.end() && found->is_number_unsigned() ? std::optional(found->get<std::uint64_t>())
                                                                : std::nullopt;
    };
    luciole::EntryMedia facts;
    facts.width = number("width");
    facts.height = number("height");
    facts.orientation = number("orientation");
    facts.photoDateSeconds = number("photo-date");
    return facts;
  }

  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  };

  // Runs one bounded provider on the source descriptor and returns what it printed.
  std::optional<std::string>
  captureProvider(std::vector<std::string> args, int input, GCancellable* cancel, std::uint64_t fileLimit = 65536) {
    const luciole::GString temporary(g_dir_make_tmp("luciole-metadata-XXXXXX", nullptr));
    if (!temporary) {
      return std::nullopt;
    }
    const Cleanup cleanup{temporary.get()};
    const auto output = cleanup.path / "result";
    const luciole::Fd capture(::open(output.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!capture.valid() || !luciole::runProviderProcess(std::move(args), input, cancel, fileLimit, 2, capture.get())) {
      return std::nullopt;
    }
    const auto bytes = luciole::readThumbnailFile(output, 65536);
    return bytes ? std::optional<std::string>(std::in_place, bytes->begin(), bytes->end()) : std::nullopt;
  }

  // Untrusted images are only decoded in the resource-limited worker, never in this process.
  std::optional<std::string>
  captureImageWorker(const std::string& mime, std::size_t maximum, int input, GCancellable* cancel) {
    return captureProvider(
        {"/proc/self/exe", "--preview-metadata-worker", mime, std::to_string(maximum)}, input, cancel,
        std::max<std::uint64_t>(maximum, luciole::kProviderMemoryBytes)
    );
  }

  // The bounded ffprobe invocation; preview metadata and list view's media columns ask for the same fields.
  constexpr std::array<std::string_view, 20> kMediaProbeArguments{
      "ffprobe",
      "-v",
      "error",
      "-max_alloc",
      "67108864",
      "-probesize",
      "8388608",
      "-analyzeduration",
      "2000000",
      "-max_streams",
      "32",
      "-threads",
      "1",
      "-protocol_whitelist",
      "file,pipe",
      "-of",
      "json",
      "-show_entries",
      "format=format_long_name,duration,bit_rate:format_tags=title,artist,album,track,date,genre:stream=codec_type,"
      "codec_name,width,height,avg_frame_rate,pix_fmt,color_space,nb_frames,duration,sample_rate,channels,channel_"
      "layout,bits_per_sample,bit_rate,display_aspect_ratio:stream_disposition=attached_pic:stream_side_data=rotation",
      "/proc/self/fd/3"
  };

  // Stamp-keyed media extractions shared by the preview and column probes: one ffprobe per unchanged file state.
  constexpr std::size_t kMediaProbeCacheEntries = 64;
  struct MediaProbeCache {
    std::mutex mutex;
    std::list<std::pair<std::string, luciole::MediaProbe>> entries;
  };
  MediaProbeCache& mediaProbeCache() {
    static MediaProbeCache cache;
    return cache;
  }
  std::optional<luciole::MediaProbe> cachedMediaProbe(const std::string& stamp) {
    auto& cache = mediaProbeCache();
    const std::scoped_lock lock(cache.mutex);
    for (auto entry = cache.entries.begin(); entry != cache.entries.end(); ++entry) {
      if (entry->first == stamp) {
        cache.entries.splice(cache.entries.begin(), cache.entries, entry);
        return entry->second;
      }
    }
    return std::nullopt;
  }
  void rememberMediaProbe(const std::string& stamp, const luciole::MediaProbe& probe) {
    if (probe.facts == luciole::EntryMedia{}) {
      // A probe that learned nothing stays uncached, so a transient failure retries on the next request.
      return;
    }
    auto& cache = mediaProbeCache();
    const std::scoped_lock lock(cache.mutex);
    cache.entries.emplace_front(stamp, probe);
    if (cache.entries.size() > kMediaProbeCacheEntries) {
      cache.entries.pop_back();
    }
  }
} // namespace

// The list columns' structured view of one bounded ffprobe walk; the preview panel formats the same extraction.
luciole::EntryMedia luciole::parseMediaFacts(std::string_view data) { return parseMediaProbe(data).facts; }

luciole::MetadataFields luciole::probePreviewMetadata(
    const DirectoryEntry& entry, ThumbnailOptions options, GCancellable* cancel, TimeFormat timeFormat
) {
  const auto location = entry.location();
  const auto path = location.nativePath();
  const std::string mime(entry.contentType.value_or(""));
  const bool image = mime.starts_with("image/"), media = mime.starts_with("video/") || mime.starts_with("audio/");
  const bool launcher = g_content_type_is_a(mime.c_str(), "application/x-desktop");
  if (!path || g_cancellable_is_cancelled(cancel)) {
    return {};
  }
  const GioPtr<GFileInfo> current(g_file_query_info(
      gioFile(location).get(),
      G_FILE_ATTRIBUTE_ETAG_VALUE
      "," G_FILE_ATTRIBUTE_ID_FILE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM "," G_FILE_ATTRIBUTE_TIME_CHANGED
      ",time::changed-nsec," G_FILE_ATTRIBUTE_TIME_CHANGED_USEC "," G_FILE_ATTRIBUTE_STANDARD_SIZE
      "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_OWNER_USER "," G_FILE_ATTRIBUTE_OWNER_GROUP
      "," G_FILE_ATTRIBUTE_UNIX_MODE "," G_FILE_ATTRIBUTE_TIME_CREATED "," G_FILE_ATTRIBUTE_TIME_ACCESS
      "," G_FILE_ATTRIBUTE_UNIX_DEVICE "," G_FILE_ATTRIBUTE_UNIX_INODE "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK
      "," G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET,
      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, nullptr
  ));
  if (!current || !matches(entry, current.get())) {
    return {};
  }
  auto fields = commonFields(current.get(), timeFormat);
  if (readIsSymlink(current.get())) {
    auto links = symbolicLinkFields(*path, current.get(), cancel);
    if (links.empty()) {
      return {};
    }
    links.insert(links.end(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
    return links;
  }
  if (entry.type != FileType::Regular
      || entry.symlink
      || entryAccess(entry).read == false
      || (!image && !media && !launcher && mime != "application/pdf")) {
    return fields;
  }
  const GioPtr<GFileInfo> filesystem(
      g_file_query_filesystem_info(gioFile(location).get(), G_FILE_ATTRIBUTE_FILESYSTEM_REMOTE, cancel, nullptr)
  );
  if (!filesystem
      || !g_file_info_has_attribute(filesystem.get(), G_FILE_ATTRIBUTE_FILESYSTEM_REMOTE)
      || g_file_info_get_attribute_boolean(filesystem.get(), G_FILE_ATTRIBUTE_FILESYSTEM_REMOTE)) {
    return fields;
  }
  const Fd input(::open(path->c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat before{};
  if (!input.valid()
      || ::fstat(input.get(), &before) < 0
      || !S_ISREG(before.st_mode)
      || before.st_size <= 0
      || (entry.size && *entry.size != static_cast<std::uint64_t>(before.st_size))
      || (entry.modifiedSeconds && *entry.modifiedSeconds != static_cast<std::uint64_t>(before.st_mtim.tv_sec))) {
    return fields;
  }
  if (!sameDescriptor(before, current.get())) {
    return {};
  }
  // One stamp and descriptor re-verification serves the launcher, cache-hit and post-provider paths.
  const std::string probeStamp = stamp(before);
  const auto stampValid = [&] {
    struct stat after{}, named{};
    return !g_cancellable_is_cancelled(cancel)
        && ::fstat(input.get(), &after) == 0
        && ::lstat(path->c_str(), &named) == 0
        && probeStamp == stamp(after)
        && probeStamp == stamp(named);
  };
  if (launcher) {
    auto extra = launcherFields(input.get(), cancel);
    if (!stampValid()) {
      return {};
    }
    extra.insert(extra.end(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
    return extra;
  }
  // The media extraction is shared with the list columns through the stamp-keyed cache: one ffprobe per file state.
  if (media) {
    if (const auto cached = cachedMediaProbe(probeStamp)) {
      if (!stampValid()) {
        return {};
      }
      auto extra = mediaProbeFields(*cached);
      extra.insert(extra.end(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
      return extra;
    }
  }
  std::optional<std::string> data;
  if (image) {
    const auto maximum =
        std::min(kMaxEncodedImageBytes, static_cast<std::size_t>(std::max(1, options.maxFileMiB)) * 1024U * 1024U);
    if (static_cast<std::uint64_t>(before.st_size) > maximum) {
      return fields;
    }
    data = captureImageWorker(mime, maximum, input.get(), cancel);
  } else if (media) {
    data = captureProvider({kMediaProbeArguments.begin(), kMediaProbeArguments.end()}, input.get(), cancel);
  } else {
    data = captureProvider({"pdfinfo", "-enc", "UTF-8", "/proc/self/fd/3"}, input.get(), cancel);
  }
  if (!stampValid()) {
    return {};
  }
  if (!data) {
    return fields;
  }
  MetadataFields extra;
  if (image) {
    extra = imageFields(*data);
  } else if (media) {
    const auto probe = parseMediaProbe(*data);
    rememberMediaProbe(probeStamp, probe);
    extra = mediaProbeFields(probe);
  } else {
    extra = parsePdfMetadata(*data);
  }
  extra.insert(extra.end(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
  return extra;
}

luciole::EntryMedia
luciole::probeEntryMediaFacts(const std::string& path, const std::string& contentType, const CancelToken& token) {
  auto* cancel = gioCancellable(token);
  const bool image = contentType.starts_with("image/"),
             media = contentType.starts_with("video/") || contentType.starts_with("audio/");
  if ((!image && !media) || g_cancellable_is_cancelled(cancel)) {
    return {};
  }
  const Fd input(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat before;
  if (!input.valid() || ::fstat(input.get(), &before) < 0 || !S_ISREG(before.st_mode) || before.st_size <= 0) {
    return {};
  }
  // The facts only describe the file that was read; a changed file answers nothing.
  const auto unchanged = [&] {
    struct stat after{}, named{};
    return !g_cancellable_is_cancelled(cancel)
        && ::fstat(input.get(), &after) == 0
        && ::lstat(path.c_str(), &named) == 0
        && stamp(before) == stamp(after)
        && stamp(before) == stamp(named);
  };
  if (image) {
    if (static_cast<std::uint64_t>(before.st_size) > kMaxEncodedImageBytes) {
      return {};
    }
    const auto data = captureImageWorker(contentType, kMaxEncodedImageBytes, input.get(), cancel);
    return data && unchanged() ? imageFacts(*data) : EntryMedia{};
  }
  // The preview's media branch shares this extraction through the stamp-keyed cache; a changed stamp re-probes.
  const auto stampText = stamp(before);
  if (const auto cached = cachedMediaProbe(stampText)) {
    return unchanged() ? cached->facts : EntryMedia{};
  }
  const auto data = captureProvider({kMediaProbeArguments.begin(), kMediaProbeArguments.end()}, input.get(), cancel);
  if (!data || !unchanged()) {
    return {};
  }
  const auto probe = parseMediaProbe(*data);
  rememberMediaProbe(stampText, probe);
  return probe.facts;
}
