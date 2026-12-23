#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace luciole {
  using TabId = std::uint64_t;
  using WindowId = std::uint64_t;

  struct TabPane {
    std::vector<TabId> tabs;
    TabId selected = 0;
  };

  struct TabWindow {
    // A single pane always occupies the first slot. Each tab owns exactly one browser page.
    std::array<TabPane, 2> panes;
    TabId active = 0;
    float fraction = 0.5F;

    bool split() const { return panes[1].selected != 0; }
    std::size_t tabCount() const { return panes[0].tabs.size() + panes[1].tabs.size(); }
    std::size_t activeIndex() const { return split() && active == panes[1].selected ? 1 : 0; }
    const TabPane& activePane() const { return panes[activeIndex()]; }
    std::optional<std::size_t> paneFor(TabId tab) const;
  };

  class TabWorkspace {
  public:
    static constexpr std::size_t tabLimit = 32;
    std::size_t openTabCount() const;
    WindowId addWindow();
    // Reserve all tabs in an empty window at once. A single pane uses firstSecondary == count.
    std::vector<TabId> restore(WindowId id, std::size_t count, std::size_t firstSecondary);
    // An explicit source lets a background open target the pane under the pointer without changing focus.
    TabId addTab(WindowId id, bool activate = true, TabId source = 0);
    bool removeWindow(WindowId id);
    bool select(WindowId id, TabId tab);
    bool focus(WindowId id, TabId page);
    bool close(TabId tab);
    bool reopen(WindowId id, TabId source = 0);
    bool move(TabId tab, WindowId destination, std::size_t index, TabId target = 0);
    TabId addPane(WindowId id);
    bool unsplit(WindowId id);
    bool closePane(WindowId id, TabId page);
    bool swap(WindowId id);
    bool resize(WindowId id, float value);
    std::optional<WindowId> owner(TabId tab) const;
    const std::map<WindowId, TabWindow>& windows() const { return m_windows; }
    const std::vector<TabId>& closed() const { return m_closed; }
    std::optional<TabId> other(WindowId id) const;

  private:
    bool append(WindowId id, TabId tab, bool activate, TabId source);
    void rememberClosed(TabId tab);
    std::map<WindowId, TabWindow> m_windows;
    std::vector<TabId> m_closed;
    TabId m_nextTab = 0;
    WindowId m_nextWindow = 0;
  };
} // namespace luciole
