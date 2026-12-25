#include "core/text_clipboard.h"
#include "render/scene/input_dispatcher.h"
#include "test_check.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/input.h"
#include "ui/text_edit_menu.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

  // The Wayland clipboard needs a connection; this one answers from memory.
  class MemoryClipboard : public TextClipboard {
  public:
    std::optional<std::string> clipboardText() override { return text; }
    void setClipboardText(std::string value) override { text = std::move(value); }

    std::optional<std::string> text;
  };

  // Keeps the paste request so the test can answer it later, as a slow clipboard owner would.
  class LateClipboard final : public MemoryClipboard {
  public:
    void requestClipboardText(std::function<void(std::optional<std::string>)> callback) override {
      request = std::move(callback);
    }

    std::function<void(std::optional<std::string>)> request;
  };

  // Only a field on a dispatcher can take the focus that Paste requires.
  class FocusedField {
  public:
    FocusedField() {
      m_field = static_cast<Input*>(m_root.addChild(std::make_unique<Input>()));
      m_dispatcher.setSceneRoot(&m_root);
      m_dispatcher.setFocus(m_field->inputArea());
    }

    Input& field() const noexcept { return *m_field; }
    void blur() { m_dispatcher.setFocus(nullptr); }

  private:
    Node m_root;
    Input* m_field = nullptr;
    InputDispatcher m_dispatcher;
  };

  bool fieldAlive() { return true; }

  const ContextMenuControlEntry&
  entryFor(const std::vector<ContextMenuControlEntry>& entries, luciole::TextEdit action) {
    const auto found = std::ranges::find_if(entries, [id = static_cast<std::int32_t>(action)](const auto& entry) {
      return !entry.separator && entry.id == id;
    });
    TEST_CHECK(found != entries.end());
    return *found;
  }

  TextInputState selection(std::int32_t cursor, std::int32_t anchor) {
    TextInputState state;
    state.cursor = cursor;
    state.anchor = anchor;
    return state;
  }

  void selectionRangeChecks() {
    TEST_CHECK(!luciole::textSelection(selection(4, 4)).has_value());
    for (const auto& state : {selection(9, 2), selection(2, 9)}) {
      const auto range = luciole::textSelection(state);
      TEST_CHECK(range.has_value());
      TEST_CHECK((range->start == 2 && range->end == 9));
    }
  }

  void pressSelectionChecks() {
    Input field;
    field.setValue("hello world");
    field.selectRange(5, 0);
    const auto before = field.textInputState();

    field.selectRange(2, 2);
    luciole::keepTextSelection(field, before);
    TEST_CHECK(field.textInputState().cursor == 0 && field.textInputState().anchor == 5);

    for (const auto edge : {0, 5}) {
      field.selectRange(edge, edge);
      luciole::keepTextSelection(field, before);
      TEST_CHECK(field.textInputState().cursor == 0 && field.textInputState().anchor == 5);
    }

    field.selectRange(7, 7);
    luciole::keepTextSelection(field, before);
    TEST_CHECK(field.textInputState().cursor == 7 && field.textInputState().anchor == 7);

    field.selectRange(3, 3);
    const auto unselected = field.textInputState();
    field.selectRange(1, 1);
    luciole::keepTextSelection(field, unselected);
    TEST_CHECK(field.textInputState().cursor == 1 && field.textInputState().anchor == 1);
  }

  void entryChecks() {
    Input field;
    field.setValue("report.pdf");
    const auto unselected = luciole::textEditEntries(field);
    TEST_CHECK(!entryFor(unselected, luciole::TextEdit::Cut).enabled);
    TEST_CHECK(!entryFor(unselected, luciole::TextEdit::Copy).enabled);
    TEST_CHECK(entryFor(unselected, luciole::TextEdit::Paste).enabled);
    TEST_CHECK(entryFor(unselected, luciole::TextEdit::SelectAll).enabled);

    field.selectRange(0, 6);
    const auto selected = luciole::textEditEntries(field);
    TEST_CHECK(entryFor(selected, luciole::TextEdit::Cut).enabled);
    TEST_CHECK(entryFor(selected, luciole::TextEdit::Copy).enabled);
    TEST_CHECK(entryFor(selected, luciole::TextEdit::Cut).label == "Cut");
    TEST_CHECK(entryFor(selected, luciole::TextEdit::Copy).label == "Copy");
    TEST_CHECK(entryFor(selected, luciole::TextEdit::Paste).label == "Paste");
    TEST_CHECK(entryFor(selected, luciole::TextEdit::SelectAll).label == "Select All");

    field.setPasswordMode(true);
    const auto password = luciole::textEditEntries(field);
    TEST_CHECK(!entryFor(password, luciole::TextEdit::Cut).enabled);
    TEST_CHECK(!entryFor(password, luciole::TextEdit::Copy).enabled);

    Input empty;
    TEST_CHECK(!entryFor(luciole::textEditEntries(empty), luciole::TextEdit::SelectAll).enabled);
  }

  void copyChecks() {
    Input field;
    field.setValue("hello world");
    MemoryClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Copy, clipboard, fieldAlive);
    TEST_CHECK(!clipboard.text.has_value());

    field.selectRange(6, 11);
    luciole::runTextEdit(field, luciole::TextEdit::Copy, clipboard, fieldAlive);
    TEST_CHECK(clipboard.text == "world");
    TEST_CHECK(field.value() == "hello world");

    // Offsets are bytes: "é" takes two.
    field.setValue("héllo");
    field.selectRange(0, 3);
    luciole::runTextEdit(field, luciole::TextEdit::Copy, clipboard, fieldAlive);
    TEST_CHECK(clipboard.text == "hé");
  }

  void cutChecks() {
    Input field;
    field.setValue("hello world");
    std::vector<std::string> changes;
    field.setOnChange([&changes](const std::string& value) { changes.push_back(value); });
    MemoryClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Cut, clipboard, fieldAlive);
    TEST_CHECK(!clipboard.text.has_value());
    TEST_CHECK(field.value() == "hello world");

    field.selectRange(0, 6);
    luciole::runTextEdit(field, luciole::TextEdit::Cut, clipboard, fieldAlive);
    TEST_CHECK(clipboard.text == "hello ");
    TEST_CHECK(field.value() == "world");
    TEST_CHECK((changes == std::vector<std::string>{"world"}));
    TEST_CHECK(field.textInputState().cursor == 0 && field.textInputState().anchor == 0);

    field.selectAll();
    field.setEnabled(false);
    luciole::runTextEdit(field, luciole::TextEdit::Cut, clipboard, fieldAlive);
    TEST_CHECK(field.value() == "world");
  }

  void passwordChecks() {
    Input field;
    field.setPasswordMode(true);
    field.setValue("hunter2");
    field.selectAll();
    MemoryClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Copy, clipboard, fieldAlive);
    TEST_CHECK(!clipboard.text.has_value());
    luciole::runTextEdit(field, luciole::TextEdit::Cut, clipboard, fieldAlive);
    TEST_CHECK(!clipboard.text.has_value());
    TEST_CHECK(field.value() == "hunter2");
  }

  void pasteChecks() {
    FocusedField focused;
    auto& field = focused.field();
    field.setValue("hello world");
    std::vector<std::string> changes;
    field.setOnChange([&changes](const std::string& value) { changes.push_back(value); });
    MemoryClipboard clipboard;
    clipboard.text = "there";
    field.selectRange(6, 11);
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
    TEST_CHECK(field.value() == "hello there");
    TEST_CHECK((changes == std::vector<std::string>{"hello there"}));

    field.selectRange(0, 5);
    for (const auto& nothing : {std::optional<std::string>{}, std::optional<std::string>{""}}) {
      clipboard.text = nothing;
      luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
      TEST_CHECK(field.value() == "hello there");
    }
  }

  // The clipboard can answer after the field's dialog has closed.
  void latePasteChecks() {
    FocusedField focused;
    auto& field = focused.field();
    field.setValue("old");
    LateClipboard clipboard;
    bool alive = true;
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, [&alive] { return alive; });
    TEST_CHECK(static_cast<bool>(clipboard.request));
    clipboard.request("new");
    // Nothing is selected, so the text lands at the caret.
    TEST_CHECK(field.value() == "oldnew");

    field.setValue("old");
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, [&alive] { return alive; });
    alive = false;
    clipboard.request("new");
    TEST_CHECK(field.value() == "old");
  }

  void unfocusedPasteChecks() {
    FocusedField focused;
    auto& field = focused.field();
    field.setValue("old");
    LateClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
    focused.blur();
    clipboard.request("new");
    TEST_CHECK(field.value() == "old");
  }

  void disabledPasteChecks() {
    FocusedField focused;
    auto& field = focused.field();
    field.setValue("old");
    LateClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
    field.setEnabled(false);
    clipboard.request("new");
    TEST_CHECK(field.value() == "old");
  }

  void editedPasteChecks() {
    FocusedField focused;
    auto& field = focused.field();
    field.setValue("old");
    LateClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
    TextInputEdit typing;
    typing.commitText = "x";
    typing.hasCommitText = true;
    field.textInputApplyEdit(typing);
    clipboard.request("new");
    TEST_CHECK(field.value() == "oldx");

    // A caret move is no edit: the text lands where the caret is now.
    field.setValue("old");
    luciole::runTextEdit(field, luciole::TextEdit::Paste, clipboard, fieldAlive);
    field.selectRange(1, 1);
    clipboard.request("new");
    TEST_CHECK(field.value() == "onewld");
  }

  void selectAllChecks() {
    Input field;
    field.setValue(" report.pdf ");
    field.selectRange(2, 2);
    MemoryClipboard clipboard;
    luciole::runTextEdit(field, luciole::TextEdit::SelectAll, clipboard, fieldAlive);
    TEST_CHECK(field.textInputState().cursor == 12 && field.textInputState().anchor == 0);
  }
} // namespace

int main() {
  try {
    selectionRangeChecks();
    pressSelectionChecks();
    entryChecks();
    copyChecks();
    cutChecks();
    passwordChecks();
    pasteChecks();
    latePasteChecks();
    unfocusedPasteChecks();
    disabledPasteChecks();
    editedPasteChecks();
    selectAllChecks();
    std::println("text edit menu checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "text edit menu test: {}", error.what());
    return 1;
  }
}
