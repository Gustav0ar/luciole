#include "browser/entry_details.h"

#include "browser/location_presentation.h"
#include "browser/time_format.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"

#include <array>
#include <chrono>
#include <format>

namespace {
  std::string mediaDuration(std::uint64_t micros) {
    const std::chrono::hh_mm_ss split{std::chrono::microseconds(micros)};
    return split.hours().count()
        ? std::format("{}:{:02d}:{:02d}", split.hours().count(), split.minutes().count(), split.seconds().count())
        : std::format("{}:{:02d}", split.minutes().count(), split.seconds().count());
  }

  std::string_view orientationKey(std::uint8_t orientation) {
    constexpr std::array<std::string_view, 9> keys{
        "",
        "",
        "properties.orientation.mirrored-h",
        "properties.orientation.rotated-180",
        "properties.orientation.mirrored-v",
        "properties.orientation.transposed",
        "properties.orientation.rotated-cw",
        "properties.orientation.transverse",
        "properties.orientation.rotated-ccw"
    };
    return orientation < keys.size() ? keys[orientation] : std::string_view{};
  }
} // namespace

std::uint8_t luciole::entryColumnDetails(DetailsColumn column) {
  switch (column) {
  case DetailsColumn::Accessed:
    return EntryDetails::Accessed;
  case DetailsColumn::Created:
    return EntryDetails::Created;
  case DetailsColumn::Owner:
    return EntryDetails::Owner;
  case DetailsColumn::Group:
    return EntryDetails::Group;
  case DetailsColumn::Permissions:
    return EntryDetails::Permissions;
  case DetailsColumn::Dimensions:
  case DetailsColumn::Duration:
  case DetailsColumn::BitRate:
  case DetailsColumn::AudioCodec:
  case DetailsColumn::VideoCodec:
  case DetailsColumn::DatePhotographed:
  case DetailsColumn::Width:
  case DetailsColumn::Height:
  case DetailsColumn::Orientation:
  case DetailsColumn::Album:
  case DetailsColumn::Artist:
  case DetailsColumn::Genre:
  case DetailsColumn::ReleaseYear:
  case DetailsColumn::Track:
  case DetailsColumn::AspectRatio:
  case DetailsColumn::ColorSpace:
  case DetailsColumn::FrameRate:
  case DetailsColumn::PixelFormat:
    return EntryDetails::Media;
  default:
    return 0;
  }
}

std::string luciole::entryColumnText(
    const DirectoryEntry& entry, DetailsColumn column, std::string_view typeLabel, DateFormat dateFormat,
    TimeFormat timeFormat
) {
  const auto details = entryColumnDetails(column);
  if (column != DetailsColumn::Location
      && column != DetailsColumn::Items
      && (entry.metadataPending || (entry.queriedDetails & details) != details)) {
    return i18n::tr("properties.value.reading");
  }
  switch (column) {
  case DetailsColumn::Type:
    return std::string(typeLabel);
  case DetailsColumn::Size: {
    if (entry.type == FileType::Directory) {
      return {};
    }
    const GString size(entry.size ? g_format_size_full(*entry.size, G_FORMAT_SIZE_IEC_UNITS) : nullptr);
    return size ? size.get() : i18n::tr("common.unknown");
  }
  case DetailsColumn::Modified:
    return formatFileTimestamp(entry.modifiedSeconds, dateFormat, timeFormat);
  case DetailsColumn::Accessed:
    return formatFileTimestamp(entry.details.accessedSeconds, dateFormat, timeFormat);
  case DetailsColumn::Created:
    return formatFileTimestamp(entry.details.createdSeconds, dateFormat, timeFormat);
  case DetailsColumn::Owner:
    return std::string(entry.details.owner.value_or(i18n::tr("common.unknown")));
  case DetailsColumn::Group:
    return std::string(entry.details.group.value_or(i18n::tr("common.unknown")));
  case DetailsColumn::Permissions:
    return entry.details.mode ? std::format("{:04o}", *entry.details.mode) : i18n::tr("common.unknown");
  case DetailsColumn::Location: {
    const auto parent = entry.location().parent();
    return parent ? locationEditText(*parent) : i18n::tr("common.unknown");
  }
  case DetailsColumn::Items:
    // Only folders hold items; their counts come from BrowserController.
    return {};
  case DetailsColumn::Dimensions:
    return entry.media && entry.media->width && entry.media->height
        ? std::format("{} × {}", *entry.media->width, *entry.media->height)
        : std::string{};
  case DetailsColumn::Width:
    return entry.media && entry.media->width ? std::format("{}", *entry.media->width) : std::string{};
  case DetailsColumn::Height:
    return entry.media && entry.media->height ? std::format("{}", *entry.media->height) : std::string{};
  case DetailsColumn::Duration:
    return entry.media && entry.media->durationMicros ? mediaDuration(*entry.media->durationMicros) : std::string{};
  case DetailsColumn::BitRate:
    return entry.media && entry.media->bitsPerSecond
        ? std::format("{} kb/s", (*entry.media->bitsPerSecond + 999U) / 1000U)
        : std::string{};
  case DetailsColumn::AudioCodec:
    return entry.media ? std::string(entry.media->audioCodec.value_or(std::string_view{})) : std::string{};
  case DetailsColumn::VideoCodec:
    return entry.media ? std::string(entry.media->videoCodec.value_or(std::string_view{})) : std::string{};
  case DetailsColumn::DatePhotographed:
    return entry.media && entry.media->photoDateSeconds
        ? formatFileTimestamp(entry.media->photoDateSeconds, dateFormat, timeFormat)
        : std::string{};
  case DetailsColumn::Orientation: {
    if (!entry.media || !entry.media->orientation) {
      return {};
    }
    const auto key = orientationKey(*entry.media->orientation);
    return key.empty() ? std::string{} : std::string(i18n::tr(key));
  }
  case DetailsColumn::Album:
    return entry.media ? entry.media->album.value_or("") : std::string{};
  case DetailsColumn::Artist:
    return entry.media ? entry.media->artist.value_or("") : std::string{};
  case DetailsColumn::Genre:
    return entry.media ? entry.media->genre.value_or("") : std::string{};
  case DetailsColumn::ReleaseYear:
    return entry.media && entry.media->releaseYear ? std::format("{}", *entry.media->releaseYear) : std::string{};
  case DetailsColumn::Track:
    return entry.media && entry.media->track ? std::format("{}", *entry.media->track) : std::string{};
  case DetailsColumn::AspectRatio:
    return entry.media ? entry.media->aspectRatio.value_or("") : std::string{};
  case DetailsColumn::ColorSpace:
    return entry.media ? std::string(entry.media->colorSpace.value_or(std::string_view{})) : std::string{};
  case DetailsColumn::PixelFormat:
    return entry.media ? std::string(entry.media->pixelFormat.value_or(std::string_view{})) : std::string{};
  case DetailsColumn::FrameRate:
    return entry.media && entry.media->frameRateMilli
        ? (*entry.media->frameRateMilli % 1000U == 0U
               ? std::format("{} fps", *entry.media->frameRateMilli / 1000U)
               : std::format("{:.3f} fps", *entry.media->frameRateMilli / 1000.0))
        : std::string{};
  }
  return i18n::tr("common.unknown");
}

std::string luciole::entryFolderSizeText(const FolderTotalsSnapshot& totals) {
  if (totals.phase != FolderTotalsPhase::Complete) {
    return {};
  }
  const GString size(g_format_size_full(totals.bytes, G_FORMAT_SIZE_IEC_UNITS));
  if (!size) {
    return {};
  }
  if (totals.partial()) {
    return std::format("≥ {}", size.get());
  }
  return size.get();
}

std::string luciole::entryFolderItemsText(const FolderItemCount& count) {
  return count.changed ? std::format("≥ {}", count.items) : std::format("{}", count.items);
}

std::optional<std::uint64_t> luciole::entrySortNumber(const DirectoryEntry& entry, SortField field) {
  switch (field) {
  case SortField::Size:
    return entry.size;
  case SortField::Modified:
    return entry.modifiedSeconds;
  case SortField::Accessed:
    return entry.details.accessedSeconds;
  case SortField::Created:
    return entry.details.createdSeconds;
  case SortField::Permissions:
    return entry.details.mode;
  case SortField::Dimensions: {
    if (!entry.media || !entry.media->width || !entry.media->height) {
      return {};
    }
    return static_cast<std::uint64_t>(*entry.media->width) * *entry.media->height;
  }
  case SortField::Width: {
    if (!entry.media) {
      return {};
    }
    return entry.media->width;
  }
  case SortField::Height: {
    if (!entry.media) {
      return {};
    }
    return entry.media->height;
  }
  case SortField::Duration: {
    if (!entry.media) {
      return {};
    }
    return entry.media->durationMicros;
  }
  case SortField::BitRate: {
    if (!entry.media) {
      return {};
    }
    return entry.media->bitsPerSecond;
  }
  case SortField::FrameRate: {
    if (!entry.media) {
      return {};
    }
    return entry.media->frameRateMilli;
  }
  case SortField::AspectRatio: {
    if (!entry.media) {
      return {};
    }
    return entry.media->aspectRatioPerMille;
  }
  case SortField::DatePhotographed: {
    if (!entry.media) {
      return {};
    }
    return entry.media->photoDateSeconds;
  }
  case SortField::Orientation: {
    if (!entry.media) {
      return {};
    }
    return entry.media->orientation;
  }
  case SortField::ReleaseYear: {
    if (!entry.media) {
      return {};
    }
    return entry.media->releaseYear;
  }
  case SortField::Track: {
    if (!entry.media) {
      return {};
    }
    return entry.media->track;
  }
  default:
    return {};
  }
}
