#include "fs/gio_ptr.h"
#include "i18n/i18n.h"
#include "thumbnails/metadata_probe.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>

namespace {
  using Json = nlohmann::json;
  using luciole::MetadataFields;
  std::string literal(std::string_view value) {
    const luciole::GString valid(
        g_utf8_make_valid(value.data(), static_cast<gssize>(std::min<std::size_t>(value.size(), 2048)))
    );
    std::string result;
    unsigned count = 0;
    for (const char* p = valid.get(); p && *p && count < 256; p = g_utf8_next_char(p), ++count) {
      const auto c = g_utf8_get_char(p);
      if (g_unichar_iscntrl(c)) {
        result += ' ';
      } else {
        result.append(p, static_cast<std::size_t>(g_utf8_next_char(p) - p));
      }
    }
    while (!result.empty() && result.back() == ' ') {
      result.pop_back();
    }
    return result;
  }
  std::string text(const Json& object, const char* key) {
    if (!object.is_object()) {
      return {};
    }
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? literal(found->get_ref<const std::string&>()) : std::string{};
  }
  const Json* member(const Json& object, const char* key) {
    const auto found = object.find(key);
    return found == object.end() ? nullptr : &*found;
  }
  std::optional<std::uint64_t> unsignedText(std::string_view raw, std::uint64_t maximum) {
    if (raw.size() > 20) {
      return {};
    }
    std::uint64_t parsed = 0;
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
    if (error != std::errc{} || end != raw.data() + raw.size() || parsed > maximum) {
      return {};
    }
    return parsed;
  }
  std::optional<std::uint64_t> probeNumber(const Json& value, std::uint64_t maximum) {
    if (value.is_number_unsigned()) {
      const auto parsed = value.get<std::uint64_t>();
      return parsed <= maximum ? std::optional(parsed) : std::nullopt;
    }
    return value.is_string() ? unsignedText(value.get_ref<const std::string&>(), maximum) : std::nullopt;
  }
  std::optional<double> probeSeconds(const Json& value) {
    if (value.is_number()) {
      const double seconds = value.get<double>();
      return seconds > 0 && seconds < 10'000'000.0 ? std::optional(seconds) : std::nullopt;
    }
    if (!value.is_string()) {
      return {};
    }
    const auto& raw = value.get_ref<const std::string&>();
    if (raw.empty() || raw.size() > 24) {
      return {};
    }
    double seconds = 0;
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), seconds);
    if (error != std::errc{}
        || end != raw.data() + raw.size()
        || !std::isfinite(seconds)
        || seconds <= 0
        || seconds >= 10'000'000.0) {
      return {};
    }
    return seconds;
  }
  // "25/1" for rates and "16:9" for ratios; scaled by one thousand, rounded, capped at one million per second.
  std::optional<std::uint64_t> probeRatioMilli(const nlohmann::json& value) {
    if (!value.is_string()) {
      return {};
    }
    const auto& text = value.get_ref<const std::string&>();
    if (text.empty() || text.size() > 24) {
      return {};
    }
    const auto separator = text.find_first_of("/:");
    std::uint64_t numerator = 0, denominator = 1;
    const auto* limit = text.data() + std::min(separator, text.size());
    const auto [numberEnd, numberError] = std::from_chars(text.data(), limit, numerator);
    if (numberError != std::errc{} || numberEnd != limit || numerator == 0) {
      return {};
    }
    if (separator != std::string_view::npos) {
      const auto [denominatorEnd, denominatorError] =
          std::from_chars(text.data() + separator + 1, text.data() + text.size(), denominator);
      if (denominatorError != std::errc{} || denominatorEnd != text.data() + text.size() || denominator == 0) {
        return {};
      }
    }
    if (numerator > (std::numeric_limits<std::uint64_t>::max() - denominator / 2U) / 1000U) {
      return {};
    }
    const auto milli = (numerator * 1000U + denominator / 2U) / denominator;
    if (milli > 1'000'000'000U) {
      return {};
    }
    return milli;
  }
  std::optional<std::string> tagText(const Json& value) {
    auto tag = literal(value.get_ref<const std::string&>());
    if (tag.empty()) {
      return std::nullopt;
    }
    return tag;
  }
  luciole::InternedText internedText(const std::string& value) {
    return value.empty() ? luciole::InternedText() : luciole::InternedText(value);
  }
  void add(MetadataFields& fields, std::string label, std::string_view value, bool preview = true) {
    if (!value.empty() && value != "N/A" && fields.size() < 24) {
      fields.push_back({std::move(label), literal(value), preview});
    }
  }
  std::string duration(double seconds) {
    const auto ms = static_cast<std::uint64_t>(std::round(seconds * 1000));
    auto value = std::format("{}:{:02}:{:02}", ms / 3600000, (ms / 60000) % 60, (ms / 1000) % 60);
    if (ms % 1000) {
      value += std::format(".{:03}", ms % 1000);
    }
    return value;
  }
  std::string bitrate(double bits) {
    if (bits >= 1'000'000) {
      return i18n::tr("properties.media.mbit-value", "value", std::format("{:.1f}", bits / 1'000'000));
    }
    return i18n::tr("properties.media.kbit-value", "value", std::format("{:.1f}", bits / 1000));
  }
} // namespace

// One bounded ffprobe walk feeding both consumers: the columns' structured EntryMedia and the preview panel's rows.
// Stream selection, value bounds and normalization live here so the two adapters cannot drift.
luciole::MediaProbe luciole::parseMediaProbe(std::string_view data) {
  MediaProbe probe;
  if (data.empty() || data.size() > 65536) {
    return {};
  }
  const auto root = Json::parse(data, nullptr, false);
  if (!root.is_object() || root.size() > 8) {
    return {};
  }
  const auto format = root.find("format");
  if (format != root.end() && format->is_object() && format->size() <= 16) {
    probe.container = text(*format, "format_long_name");
    if (const auto* node = member(*format, "duration")) {
      if (const auto seconds = probeSeconds(*node)) {
        probe.facts.durationMicros = static_cast<std::uint64_t>(*seconds * 1'000'000.0);
      }
    }
    if (const auto* node = member(*format, "bit_rate")) {
      probe.facts.bitsPerSecond = probeNumber(*node, 10'000'000'000U);
    }
    if (const auto* tags = member(*format, "tags"); tags && tags->is_object() && tags->size() <= 16) {
      for (const auto& [name, value] : tags->items()) {
        const luciole::GString lower(g_ascii_strdown(name.c_str(), -1));
        const std::string_view key(lower.get());
        if (key == "title" && value.is_string()) {
          probe.title = literal(value.get_ref<const std::string&>());
        } else if (key == "artist" && value.is_string()) {
          probe.facts.artist = tagText(value);
        } else if (key == "album" && value.is_string()) {
          probe.facts.album = tagText(value);
        } else if (key == "genre" && value.is_string()) {
          probe.facts.genre = tagText(value);
        } else if (key == "track") {
          if (value.is_string()) {
            const std::string_view raw = value.get_ref<const std::string&>();
            probe.trackText = literal(raw);
            // Track tags may include the total, as in "3/12".
            const auto slash = raw.find('/');
            if (slash == std::string_view::npos || unsignedText(raw.substr(slash + 1), 100'000U)) {
              probe.facts.track = unsignedText(raw.substr(0, slash), 100'000U);
            }
          } else {
            probe.facts.track = probeNumber(value, 100'000U);
          }
        } else if (key == "date" && value.is_string()) {
          const auto& raw = value.get_ref<const std::string&>();
          probe.date = literal(raw);
          if (raw.size() >= 4) {
            std::uint64_t year = 0;
            const auto [end, error] = std::from_chars(raw.data(), raw.data() + 4, year);
            if (error == std::errc{} && year >= 1000 && year <= 3000) {
              probe.facts.releaseYear = year;
            }
          }
        }
      }
    }
  }

  const auto streams = root.find("streams");
  if (streams == root.end() || !streams->is_array() || streams->size() > 32) {
    return probe;
  }
  bool seenVideo = false, seenAudio = false;
  for (const auto& stream : *streams) {
    if (!stream.is_object() || stream.size() > 24) {
      continue;
    }
    bool cover = false;
    if (const auto* disposition = member(stream, "disposition"); disposition && disposition->is_object()) {
      if (const auto* pic = member(*disposition, "attached_pic")) {
        cover = probeNumber(*pic, 1'000'000U).value_or(0) != 0;
      }
    }
    const auto kind = text(stream, "codec_type");
    const bool isVideo = kind == "video" && !cover;
    const bool isAudio = kind == "audio";
    const bool selectedVideo = isVideo && !std::exchange(seenVideo, true);
    const bool selectedAudio = isAudio && !std::exchange(seenAudio, true);
    if (selectedVideo) {
      if (const auto codec = text(stream, "codec_name"); !codec.empty()) {
        probe.facts.videoCodec = internedText(codec);
      }
      const auto* width = member(stream, "width");
      const auto* height = member(stream, "height");
      const auto parseWidth = width ? probeNumber(*width, 1'000'000U) : std::nullopt;
      const auto parsedHeight = height ? probeNumber(*height, 1'000'000U) : std::nullopt;
      if (parseWidth && *parseWidth > 0 && parsedHeight && *parsedHeight > 0) {
        probe.facts.width = static_cast<std::uint32_t>(*parseWidth);
        probe.facts.height = static_cast<std::uint32_t>(*parsedHeight);
      }
      if (const auto* rate = member(stream, "avg_frame_rate")) {
        probe.facts.frameRateMilli = probeRatioMilli(*rate);
      }
      if (const auto* ratio = member(stream, "display_aspect_ratio")) {
        probe.facts.aspectRatioPerMille = probeRatioMilli(*ratio);
        if (probe.facts.aspectRatioPerMille) {
          probe.facts.aspectRatio = ratio->get_ref<const std::string&>();
        }
      }
      if (const auto pixel = text(stream, "pix_fmt"); !pixel.empty()) {
        probe.facts.pixelFormat = internedText(pixel);
      }
      if (const auto space = text(stream, "color_space");
          !space.empty() && space != "unknown" && space != "unspecified") {
        probe.facts.colorSpace = internedText(space);
      }
      if (const auto* frames = member(stream, "nb_frames")) {
        probe.frames = probeNumber(*frames, 1'000'000'000U);
      }
      if (const auto* side = member(stream, "side_data_list"); side && side->is_array()) {
        for (const auto& item : *side) {
          if (const auto* angle = member(item, "rotation"); angle && angle->is_number()) {
            const auto degrees = angle->get<double>();
            if (std::isfinite(degrees) && std::abs(degrees) <= 3600 && degrees != 0) {
              probe.rotationDegrees = degrees;
              break;
            }
          }
        }
      }
    }
    if (selectedAudio) {
      if (const auto codec = text(stream, "codec_name"); !codec.empty()) {
        probe.facts.audioCodec = internedText(codec);
      }
      if (const auto* rate = member(stream, "sample_rate")) {
        probe.audioSampleRate = probeNumber(*rate, 10'000'000U);
      }
      probe.audioChannelLayout = text(stream, "channel_layout");
      if (const auto* count = member(stream, "channels")) {
        probe.audioChannelCount = probeNumber(*count, 1'000U);
      }
      if (const auto* bits = member(stream, "bits_per_sample")) {
        probe.audioBitsPerSample = probeNumber(*bits, 1'000U);
      }
      if (const auto* bits = member(stream, "bit_rate")) {
        probe.audioBitsPerSecond = probeNumber(*bits, 10'000'000'000U);
      }
    }
    if (!probe.facts.durationMicros && (isVideo || isAudio)) {
      if (const auto* node = member(stream, "duration")) {
        if (const auto seconds = probeSeconds(*node)) {
          probe.facts.durationMicros = static_cast<std::uint64_t>(*seconds * 1'000'000.0);
        }
      }
    }
  }
  return probe;
}

// Formats the preview panel's rows from one extraction; freshly parsed and cached probes share it.
luciole::MetadataFields luciole::mediaProbeFields(const MediaProbe& probe) {
  MetadataFields fields;
  if (!probe.container.empty()) {
    add(fields, i18n::tr("properties.media.container"), probe.container);
  }
  if (probe.facts.durationMicros) {
    add(fields, i18n::tr("properties.media.duration"), duration(*probe.facts.durationMicros / 1'000'000.0));
  }
  if (probe.facts.bitsPerSecond && *probe.facts.bitsPerSecond > 0) {
    add(fields, i18n::tr("properties.media.bitrate"), bitrate(static_cast<double>(*probe.facts.bitsPerSecond)), false);
  }
  if (probe.facts.videoCodec) {
    add(fields, i18n::tr("properties.media.video-codec"), *probe.facts.videoCodec);
  }
  if (probe.facts.width && probe.facts.height) {
    add(fields, i18n::tr("properties.media.frame-size"),
        std::format("{} × {} px", *probe.facts.width, *probe.facts.height));
  }
  if (probe.facts.frameRateMilli) {
    add(fields, i18n::tr("properties.media.frame-rate"),
        i18n::tr("properties.media.fps-value", "value", std::format("{:.3f}", *probe.facts.frameRateMilli / 1000.0)));
  }
  if (probe.facts.pixelFormat) {
    add(fields, i18n::tr("properties.media.pixel-format"), *probe.facts.pixelFormat, false);
  }
  if (probe.facts.colorSpace) {
    add(fields, i18n::tr("properties.media.color-space"), *probe.facts.colorSpace, false);
  }
  if (probe.frames && *probe.frames > 0) {
    add(fields, i18n::tr("properties.media.frames"), std::format("{:.0f}", static_cast<double>(*probe.frames)), false);
  }
  if (probe.rotationDegrees) {
    add(fields, i18n::tr("properties.media.rotation"), std::format("{:.0f}°", *probe.rotationDegrees));
  }
  if (probe.facts.audioCodec) {
    add(fields, i18n::tr("properties.media.audio-codec"), *probe.facts.audioCodec);
  }
  if (probe.audioSampleRate && *probe.audioSampleRate > 0) {
    add(fields, i18n::tr("properties.media.sample-rate"),
        std::format("{:.0f} Hz", static_cast<double>(*probe.audioSampleRate)));
  }
  if (!probe.audioChannelLayout.empty()) {
    add(fields, i18n::tr("properties.media.channels"), probe.audioChannelLayout);
  } else if (probe.audioChannelCount && *probe.audioChannelCount > 0) {
    add(fields, i18n::tr("properties.media.channels"),
        std::format("{:.0f}", static_cast<double>(*probe.audioChannelCount)));
  }
  if (probe.audioBitsPerSample && *probe.audioBitsPerSample > 0) {
    add(fields, i18n::tr("properties.media.audio-depth"),
        i18n::tr("properties.media.bit-depth-value", "value", std::to_string(*probe.audioBitsPerSample)), false);
  }
  if (probe.audioBitsPerSecond && *probe.audioBitsPerSecond > 0) {
    add(fields, i18n::tr("properties.media.audio-bitrate"), bitrate(static_cast<double>(*probe.audioBitsPerSecond)),
        false);
  }
  if (probe.facts.album) {
    add(fields, i18n::tr("properties.media.album"), *probe.facts.album, false);
  }
  if (probe.facts.artist) {
    add(fields, i18n::tr("properties.media.artist"), *probe.facts.artist, false);
  }
  if (!probe.date.empty()) {
    add(fields, i18n::tr("properties.media.date"), probe.date, false);
  }
  if (!probe.title.empty()) {
    add(fields, i18n::tr("properties.media.title"), probe.title, false);
  }
  if (!probe.trackText.empty()) {
    add(fields, i18n::tr("properties.media.track"), probe.trackText, false);
  }
  return fields;
}

luciole::MetadataFields luciole::parseMediaMetadata(std::string_view data) {
  return mediaProbeFields(parseMediaProbe(data));
}

luciole::MetadataFields luciole::parsePdfMetadata(std::string_view data) {
  if (data.size() > 65536) {
    return {};
  }
  std::map<std::string, std::string> values;
  while (!data.empty()) {
    const auto end = data.find('\n');
    const auto line = data.substr(0, end);
    const auto colon = line.find(':');
    if (colon != std::string_view::npos) {
      auto value = line.substr(colon + 1);
      while (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
      }
      values[std::string(line.substr(0, colon))] = literal(value);
    }
    if (end == std::string_view::npos) {
      break;
    }
    data.remove_prefix(end + 1);
  }
  MetadataFields fields;
  // pdfinfo field names, then the label key shown for them.
  constexpr std::array<std::pair<std::string_view, const char*>, 6> pdfFields{{
      {"Pages", "properties.document.pages"},             // check-i18n:ignore-line
      {"Page size", "properties.document.page-size"},     // check-i18n:ignore-line
      {"PDF version", "properties.document.pdf-version"}, // check-i18n:ignore-line
      {"Encrypted", "properties.document.encrypted"},     // check-i18n:ignore-line
      {"Title", "properties.media.title"},                // check-i18n:ignore-line
      {"Author", "properties.document.author"},           // check-i18n:ignore-line
  }};
  for (const auto& [key, labelKey] : pdfFields) {
    const auto found = values.find(std::string(key));
    if (found != values.end()) {
      add(fields, i18n::tr(labelKey), found->second, key == "Pages" || key == "Page size"); // check-i18n:ignore-line
    }
  }
  return fields;
}
