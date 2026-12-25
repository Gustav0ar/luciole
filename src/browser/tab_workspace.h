#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace luciole {
  struct SavedWindow;
  using TabId = std::uint64_t;
  using WindowId = std::uint64_t;

  struct TabPane {
    std::vector<TabId> tabs;
    TabId selected = 0;
  };

  struct TabLayout {
    TabId primary = 0, secondary = 0, active = 0;
    float fraction = 0.5F;

    std::vector<TabId> pages() const {
      return secondary ? std::vector<TabId>{primary, secondary} : std::vector<TabId>{primary};
    }
  };

  struct TabWindow {
    // The second list is only used for independent pane tabs. Active is always a browser page.
    std::array<TabPane, 2> panes;
    TabId active = 0;
    float fraction = 0.5F;

    bool hasPaneTabs() const { return panes[1].selected != 0; }
    std::size_t tabCount() const { return panes[0].tabs.size() + panes[1].tabs.size(); }
    std::size_t activeIndex() const { return hasPaneTabs() && active == panes[1].selected ? 1 : 0; }
    const TabPane& activePane() const { return panes[activeIndex()]; }
    std::optional<std::size_t> paneFor(TabId tab) const;
  };

  class TabWorkspace {
  public:
    static constexpr std::size_t tabLimit = 32;
    void setTabsPerPane(bool enabled);
    TabId tabFor(TabId page) const;
    TabLayout layout(TabId page) const;
    TabLayout visible(const TabWindow& window) const;
    std::size_t openTabCount() const;
    // Reports changes to restorable layout, including the destination of a tab move.
    void setSessionChangedCallback(std::function<void(WindowId)> callback) { m_sessionChanged = std::move(callback); }
    WindowId addWindow();
    // Allocate the whole session before opening folders. Results follow the saved tab order.
    std::vector<TabLayout> restore(WindowId id, const SavedWindow& saved, std::size_t availablePages);
    // An explicit source lets a background open target the pane under the pointer without changing focus.
    TabId addTab(WindowId id, bool activate = true, TabId source = 0);
    bool removeWindow(WindowId id);
    bool select(WindowId id, TabId page);
    bool focus(WindowId id, TabId page);
    bool close(TabId page);
    bool reopen(WindowId id, TabId source = 0);
    bool move(TabId page, WindowId destination, std::size_t index, TabId target = 0);
    TabId addPane(WindowId id);
    bool unsplit(WindowId id);
    bool closePane(WindowId id, TabId page);
    bool swapPanes(TabId page);
    bool resize(WindowId id, float value);
    std::optional<WindowId> owner(TabId page) const;
    const std::map<WindowId, TabWindow>& windows() const { return m_windows; }
    const std::vector<TabId>& closed() const { return m_closed; }
    std::optional<TabId> other(WindowId id) const;

  private:
    void sessionChanged(WindowId id) const;
    void removeTab(TabWindow& window, std::size_t index, TabId tab) const;
    void combine(TabWindow& window);
    void separate(TabWindow& window);
    bool append(WindowId id, TabId tab, bool activate, TabId source);
    void rememberClosed(TabId tab);
    std::function<void(WindowId)> m_sessionChanged;
    std::map<WindowId, TabWindow> m_windows;
    // Only split tabs need extra state. The original tab ID survives swaps, moves and reopening.
    std::map<TabId, TabLayout> m_splits;
    bool m_tabsPerPane = true;
    std::vector<TabId> m_closed;
    TabId m_nextTab = 0;
    WindowId m_nextWindow = 0;
  };
} // namespace luciole
