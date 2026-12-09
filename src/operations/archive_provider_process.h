#pragma once

#include "operations/archive_input.h"

#include <array>
#include <optional>
#include <string_view>

namespace luciole::archive_work {
  inline constexpr std::array<std::string_view, 2> kArchiveProviderPasswordPrompts{
      "Enter password:", "Enter password (will not be echoed):" // check-i18n:ignore-line
  };

  // Source fd 3, password stdin and the legacy password terminal are private to the bounded child.
  // argv is NUL-terminated and contains no password.
  // Child stdout is copied to output up to outputLimit; fileLimit bounds each file the child writes.
  // With no password, leave the input channels open and stop at a recognized initial password prompt.
  // A missing result means that prompt was observed and the waiting child was stopped, not that it failed.
  std::optional<int> runArchiveProvider(
      Input& input, Work& work, std::optional<std::string_view> password, std::span<const char* const> argv, int output,
      std::uint64_t outputLimit, std::uint64_t fileLimit
  );
} // namespace luciole::archive_work
