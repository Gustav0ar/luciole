#include "ui/text_edit_menu.h"

#include "core/text_clipboard.h"
#include "i18n/i18n.h"
#include "render/scene/input_area.h"
#include "ui/controls/input.h"

#include <algorithm>
#include <string>
#include <utility>

namespace {

  // shortcut: Input has no public cut or paste, so both are done as an input-method commit, which replaces the
  // selection.
  TextInputEdit commit(std::string text) {
    TextInputEdit edit;
    edit.commitText = std::move(text);
    edit.hasCommitText = true;
    return edit;
  }

  std::optional<luciole::TextRange> exportableSelection(const TextInputState& state) {
    if (state.purpose == TextInputPurpose::Password) {
      return std::nullopt;
    }
    return luciole::textSelection(state);
  }

} // namespace

std::optional<luciole::TextRange> luciole::textSelection(const TextInputState& state) {
  const auto start = static_cast<std::size_t>(std::max(0, std::min(state.cursor, state.anchor)));
  const auto end = static_cast<std::size_t>(std::max({0, state.cursor, state.anchor}));
  if (start == end) {
    return std::nullopt;
  }
  return TextRange{.start = start, .end = end};
}

void luciole::keepTextSelection(Input& field, const TextInputState& before) {
  const auto selection = textSelection(before);
  const auto caret = static_cast<std::size_t>(std::max(0, field.textInputState().cursor));
  if (selection && selection->start <= caret && caret <= selection->end) {
    field.selectRange(static_cast<std::size_t>(before.anchor), static_cast<std::size_t>(before.cursor));
  }
}

std::vector<ContextMenuControlEntry> luciole::textEditEntries(const Input& field) {
  const bool exportable = exportableSelection(field.textInputState()).has_value();
  const auto id = [](TextEdit action) { return static_cast<std::int32_t>(action); };
  return {
      {.id = id(TextEdit::Cut), .label = i18n::tr("common.cut"), .enabled = exportable},
      {.id = id(TextEdit::Copy), .label = i18n::tr("common.copy"), .enabled = exportable},
      {.id = id(TextEdit::Paste), .label = i18n::tr("common.paste")},
      {.label = "", .separator = true},
      {.id = id(TextEdit::SelectAll), .label = i18n::tr("common.select-all"), .enabled = !field.value().empty()},
  };
}

void luciole::runTextEdit(Input& field, TextEdit action, TextClipboard& clipboard, const std::function<bool()>& alive) {
  switch (action) {
  case TextEdit::SelectAll:
    field.selectAll();
    break;
  case TextEdit::Paste:
    clipboard.requestClipboardText([&field, alive, value = field.value()](std::optional<std::string> text) {
      // The answer can arrive after the field lost focus, was disabled or was edited. An empty one would delete the
      // selection.
      if (alive()
          && text
          && !text->empty()
          && field.enabled()
          && field.inputArea()->focused()
          && field.value() == value) {
        field.textInputApplyEdit(commit(std::move(*text)));
      }
    });
    break;
  case TextEdit::Cut:
  case TextEdit::Copy: {
    const auto selection = exportableSelection(field.textInputState());
    if (!selection) {
      break;
    }
    clipboard.setClipboardText(field.value().substr(selection->start, selection->end - selection->start));
    if (action == TextEdit::Cut && field.enabled()) {
      field.textInputApplyEdit(commit(""));
    }
    break;
  }
  }
}
