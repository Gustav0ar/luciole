#pragma once

#include "fs/cancel_token.h"
#include "model/directory_options.h"
#include "thumbnails/preview_metadata.h"

#include <cstdint>
#include <gio/gio.h>
#include <optional>
#include <span>
#include <string>

namespace luciole {
  // Worker-only source validation and bounded format providers. Missing information is omitted.
  MetadataFields probePreviewMetadata(
      const DirectoryEntry& entry, ThumbnailOptions options, GCancellable* cancel,
      TimeFormat timeFormat = TimeFormat::Hour24
  );
  MetadataFields parseMediaMetadata(std::string_view data);
  MetadataFields parsePdfMetadata(std::string_view data);

  // One bounded ffprobe walk: the columns' EntryMedia plus the presentation-only fields the preview panel formats.
  // Both adapters consume this extraction, so their stream selection and value bounds cannot drift.
  struct MediaProbe {
    EntryMedia facts;
    std::string container;
    std::string title;
    std::string date;
    std::string trackText;
    std::optional<double> rotationDegrees;
    std::optional<std::uint64_t> frames;
    std::optional<std::uint64_t> audioSampleRate;
    std::optional<std::uint64_t> audioChannelCount;
    std::string audioChannelLayout;
    std::optional<std::uint64_t> audioBitsPerSample;
    std::optional<std::uint64_t> audioBitsPerSecond;
  };

  // Walks one bounded ffprobe JSON; malformed or oversized input answers an empty probe.
  MediaProbe parseMediaProbe(std::string_view data);

  // Formats the preview panel's rows from an extraction; freshly parsed and cached probes share it.
  MetadataFields mediaProbeFields(const MediaProbe& probe);

  // A JPEG's original photograph date, from at most its first 128 KiB. EXIF carries no time zone, so the date is local
  // time like the file's other dates.
  std::optional<std::uint64_t> readPhotoDate(std::span<const std::uint8_t> image);

  EntryMedia parseMediaFacts(std::string_view data);

  // Worker-only list-view column probe; missing information is omitted.
  EntryMedia probeEntryMediaFacts(const std::string& path, const std::string& contentType, const CancelToken& token);
} // namespace luciole
