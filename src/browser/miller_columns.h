#pragma once

#include "browser/browser_controller.h"

namespace luciole {
  // Column controllers remain alive until the view has detached their adapters.
  class MillerColumns {
  public:
    struct Column {
      std::uint64_t id;
      std::unique_ptr<BrowserController> browser;
      Location location;
      std::optional<FileIdentity> identity;
      float width = 260;
      bool seedPath = false;
      bool explicitPath = false;
      std::uint64_t seedRevision = 0;
      std::optional<EntryId> pathEntry = std::nullopt;
      bool fixedWidth = false;
    };
    static constexpr std::size_t maxColumns = 16;
    static constexpr std::size_t maxHistory = 128;
    float defaultWidth = 260;
    // Starts from `source`'s folder and its history.
    void start(BrowserController& source, bool showParents = true);
    void clear();
    void collectRetired();
    void synchronize();
    bool focus(std::size_t index);
    void load(std::size_t index);
    void interact(std::size_t index);
    bool enter();
    // Window-style history of the deepest open folder; clicks into columns add to it.
    bool back();
    bool forward();
    [[nodiscard]] bool canBack() const { return m_historyIndex > 0; }
    [[nodiscard]] bool canForward() const { return m_historyIndex + 1 < m_history.size(); }
    // Adds the first column's parent in front of it and focuses that.
    bool up();
    // Drops the columns above the nearest root folder, for roots that became known after the chain was built.
    void reroot();
    [[nodiscard]] bool enabled() const { return !m_columns.empty(); }
    [[nodiscard]] std::size_t focused() const { return m_focused; }
    [[nodiscard]] BrowserController& active() const { return *m_columns[m_focused]->browser; }
    [[nodiscard]] const std::vector<std::unique_ptr<Column>>& columns() const { return m_columns; }
    void setChangedCallback(std::function<void()> callback) { m_changed = std::move(callback); }
    void setFileActivatedCallback(std::function<void(const Location&)> callback) { m_activate = std::move(callback); }
    // Folders that new parent chains stop at, like Places in the sidebar.
    void setRootCallback(std::function<bool(const Location&)> callback) { m_isRoot = std::move(callback); }
    void setMediaFactsCheck(DirectorySession::MediaFactsCheck check) { m_mediaFacts = std::move(check); }

  private:
    std::unique_ptr<Column> makeColumn(BrowserController& source, const Location& location, bool inheritHistory = true);
    void buildChain(std::unique_ptr<Column> current);
    void show(const Location& target);
    void record();
    void trim(std::size_t count);
    void retire(std::unique_ptr<Column> column);
    void dropFirst();
    void notify() const;
    std::vector<std::unique_ptr<Column>> m_columns, m_retired;
    std::size_t m_focused = 0;
    std::uint64_t m_nextId = 0;
    bool m_showParents = true;
    std::vector<Location> m_history;
    std::size_t m_historyIndex = 0;
    std::function<void()> m_changed;
    std::function<void(const Location&)> m_activate;
    std::function<bool(const Location&)> m_isRoot;
    DirectorySession::MediaFactsCheck m_mediaFacts;
  };
} // namespace luciole
