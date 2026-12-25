#include "browser/tab_workspace.h"

#include "config/state_store.h"

#include <algorithm>
#include <cmath>
#include <utility>

void luciole::TabWorkspace::removeTab(TabWindow& window, std::size_t index, TabId tab) const {
  const bool active = window.activePane().selected == tab;
  auto& pane = window.panes[index];
  const auto next = pane.tabs.erase(std::ranges::find(pane.tabs, tab));
  if (pane.selected == tab) {
    pane.selected = pane.tabs.empty() ? 0 : next == pane.tabs.end() ? pane.tabs.back() : *next;
  }
  if (active) {
    window.active = layout(pane.selected ? pane.selected : window.panes[1 - index].selected).active;
  }
  if (window.panes[0].tabs.empty()) {
    window.panes[0] = std::exchange(window.panes[1], {});
  }
}

std::optional<std::size_t> luciole::TabWindow::paneFor(TabId tab) const {
  for (std::size_t i = 0; i < panes.size(); ++i) {
    if (std::ranges::contains(panes[i].tabs, tab)) {
      return i;
    }
  }
  return std::nullopt;
}

luciole::TabId luciole::TabWorkspace::tabFor(TabId page) const {
  for (const auto& [tab, pair] : m_splits) {
    if (page == pair.primary || page == pair.secondary) {
      return tab;
    }
  }
  return page;
}

luciole::TabLayout luciole::TabWorkspace::layout(TabId page) const {
  if (const auto found = m_splits.find(tabFor(page)); found != m_splits.end()) {
    return found->second;
  }
  return {.primary = page, .active = page};
}

luciole::TabLayout luciole::TabWorkspace::visible(const TabWindow& window) const {
  if (window.hasPaneTabs()) {
    return {window.panes[0].selected, window.panes[1].selected, window.active, window.fraction};
  }
  return layout(window.active);
}

void luciole::TabWorkspace::combine(TabWindow& window) {
  if (!window.hasPaneTabs()) {
    return;
  }
  auto& [left, right] = window.panes;
  m_splits.emplace(left.selected, visible(window));
  for (auto tab : right.tabs) {
    if (tab != right.selected) {
      left.tabs.push_back(tab);
    }
  }
  right = {};
}

void luciole::TabWorkspace::separate(TabWindow& window) {
  auto& [left, right] = window.panes;
  for (auto& tab : left.tabs) {
    const auto found = m_splits.find(tab);
    if (found == m_splits.end()) {
      continue;
    }
    const auto& pair = found->second;
    if (tab == left.selected) {
      left.selected = pair.primary;
      right.selected = pair.secondary;
      window.fraction = pair.fraction;
    }
    tab = pair.primary;
    right.tabs.push_back(pair.secondary);
    m_splits.erase(found);
  }
  if (!right.selected && !right.tabs.empty()) {
    right.selected = right.tabs.front();
  }
}

void luciole::TabWorkspace::setTabsPerPane(bool enabled) {
  if (m_tabsPerPane == enabled) {
    return;
  }
  m_tabsPerPane = enabled;
  for (auto& [id, window] : m_windows) {
    (void)id;
    if (enabled) {
      separate(window);
    } else {
      combine(window);
    }
  }
  if (enabled && !m_splits.empty()) {
    // Reopen the focused half first when a closed split becomes two independent tabs.
    auto closed = std::exchange(m_closed, {});
    for (auto tab : closed) {
      const auto pair = layout(tab);
      if (pair.secondary) {
        rememberClosed(pair.active == pair.primary ? pair.secondary : pair.primary);
        m_splits.erase(tab);
      }
      rememberClosed(pair.active);
    }
  }
}

std::size_t luciole::TabWorkspace::openTabCount() const {
  std::size_t count = 0;
  for (const auto& [id, window] : m_windows) {
    (void)id;
    count += window.tabCount();
  }
  return count;
}

void luciole::TabWorkspace::sessionChanged(WindowId id) const {
  if (m_sessionChanged) {
    m_sessionChanged(id);
  }
}

luciole::WindowId luciole::TabWorkspace::addWindow() {
  const auto id = ++m_nextWindow;
  m_windows.emplace(id, TabWindow{});
  return id;
}

std::vector<luciole::TabLayout>
luciole::TabWorkspace::restore(WindowId id, const SavedWindow& saved, std::size_t availablePages) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || found->second.active || saved.activeTab >= saved.tabs.size()) {
    return {};
  }
  const auto pages = saved.tabs.size()
      + std::ranges::count_if(saved.tabs, [](const auto& entry) { return entry.secondary.has_value(); });
  const auto count = m_tabsPerPane ? pages : saved.tabs.size() - (saved.split ? 1 : 0);
  const auto open = openTabCount();
  // Paired sessions can hold twice the tab limit. Only startup may restore that many (restorePairedSession).
  if (pages > availablePages || pages > 2 * tabLimit || (open && open + count > tabLimit)) {
    return {};
  }

  // StateStore validates the two representations. Convert them exactly as for a live preference change.
  auto& window = found->second;
  std::vector<TabLayout> layouts;
  layouts.reserve(saved.tabs.size());
  for (std::size_t i = 0; i < saved.tabs.size(); ++i) {
    const auto& entry = saved.tabs[i];
    const auto tab = ++m_nextTab;
    TabLayout value{.primary = tab, .active = tab};
    if (entry.secondary) {
      value.secondary = ++m_nextTab;
      if (entry.activePane == ActivePane::Secondary) {
        value.active = value.secondary;
      }
      m_splits.emplace(tab, value);
    }
    layouts.push_back(value);
    auto& pane = window.panes[saved.split && i >= saved.split->firstSecondary ? 1 : 0];
    pane.tabs.push_back(tab);
    if (i == saved.activeTab) {
      pane.selected = tab;
      window.active = value.active;
    } else if (saved.split && i == saved.split->otherTab) {
      pane.selected = tab;
    }
  }
  if (m_tabsPerPane && !saved.split) {
    separate(window);
  } else if (!m_tabsPerPane && saved.split) {
    combine(window);
  }
  return layouts;
}

bool luciole::TabWorkspace::append(WindowId id, TabId tab, bool activate, TabId source) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || openTabCount() >= tabLimit) {
    return false;
  }
  auto& window = found->second;
  const auto target = source ? window.paneFor(tabFor(source)) : window.activeIndex();
  if (!target) {
    return false;
  }
  auto& pane = window.panes[*target];
  pane.tabs.push_back(tab);
  if (activate || !pane.selected) {
    pane.selected = tab;
    window.active = layout(tab).active;
  }
  sessionChanged(id);
  return true;
}

luciole::TabId luciole::TabWorkspace::addTab(WindowId id, bool activate, TabId source) {
  return append(id, m_nextTab + 1, activate, source) ? ++m_nextTab : 0;
}

std::optional<luciole::WindowId> luciole::TabWorkspace::owner(TabId page) const {
  const auto tab = tabFor(page);
  for (const auto& [id, window] : m_windows) {
    if (window.paneFor(tab)) {
      return id;
    }
  }
  return std::nullopt;
}

bool luciole::TabWorkspace::select(WindowId id, TabId page) {
  const auto tab = tabFor(page);
  const auto found = m_windows.find(id);
  if (found == m_windows.end()) {
    return false;
  }
  for (auto& pane : found->second.panes) {
    if (std::ranges::contains(pane.tabs, tab)) {
      pane.selected = tab;
      const auto active = layout(tab).active;
      if (std::exchange(found->second.active, active) != active) {
        sessionChanged(id);
      }
      return true;
    }
  }
  return false;
}

bool luciole::TabWorkspace::focus(WindowId id, TabId page) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !page) {
    return false;
  }
  const auto current = visible(found->second);
  if (page != current.primary && page != current.secondary) {
    return false;
  }
  if (auto pair = m_splits.find(tabFor(page)); pair != m_splits.end()) {
    pair->second.active = page;
  }
  if (std::exchange(found->second.active, page) != page) {
    sessionChanged(id);
  }
  return true;
}

void luciole::TabWorkspace::rememberClosed(TabId tab) {
  m_closed.push_back(tab);
  if (m_closed.size() > 16) {
    m_splits.erase(m_closed.front());
    m_closed.erase(m_closed.begin());
  }
}

bool luciole::TabWorkspace::close(TabId page) {
  const auto tab = tabFor(page);
  const auto id = owner(tab);
  if (!id) {
    return false;
  }
  auto& window = m_windows.at(*id);
  removeTab(window, *window.paneFor(tab), tab);
  rememberClosed(tab);
  sessionChanged(*id);
  return true;
}

bool luciole::TabWorkspace::reopen(WindowId id, TabId source) {
  if (m_closed.empty() || !append(id, m_closed.back(), true, source)) {
    return false;
  }
  m_closed.pop_back();
  return true;
}

bool luciole::TabWorkspace::move(TabId page, WindowId destination, std::size_t index, TabId target) {
  const auto tab = tabFor(page);
  const auto origin = owner(tab);
  if (!origin || !m_windows.contains(destination)) {
    return false;
  }
  auto& from = m_windows.at(*origin);
  auto& to = m_windows.at(destination);
  const auto sourceIndex = *from.paneFor(tab);
  auto& source = from.panes[sourceIndex];
  const auto pane = target ? to.paneFor(tabFor(target)) : *origin == destination ? sourceIndex : to.activeIndex();
  if (!pane) {
    return false;
  }
  auto& dest = to.panes[*pane];
  const bool reorder = &source == &dest;
  if (reorder) {
    index = std::min(index, dest.tabs.size() - 1);
    if (dest.tabs[index] == tab) {
      return true;
    }
    std::erase(dest.tabs, tab);
  }
  dest.tabs.insert(dest.tabs.begin() + static_cast<std::ptrdiff_t>(std::min(index, dest.tabs.size())), tab);
  if (!reorder) {
    dest.selected = tab;
    removeTab(from, sourceIndex, tab);
    to.active = layout(tab).active;
  }
  sessionChanged(destination);
  return true;
}

luciole::TabId luciole::TabWorkspace::addPane(WindowId id) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !found->second.active || other(id) || (m_tabsPerPane && openTabCount() >= tabLimit)) {
    return 0;
  }
  const auto tab = ++m_nextTab;
  if (m_tabsPerPane) {
    found->second.panes[1] = {.tabs = {tab}, .selected = tab};
  } else {
    const auto primary = found->second.active;
    m_splits.emplace(primary, TabLayout{primary, tab, tab});
  }
  found->second.active = tab;
  sessionChanged(id);
  return tab;
}

bool luciole::TabWorkspace::unsplit(WindowId id) {
  const auto inactive = other(id);
  return inactive && closePane(id, *inactive);
}

bool luciole::TabWorkspace::closePane(WindowId id, TabId page) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end()) {
    return false;
  }
  auto& window = found->second;
  const auto current = visible(window);
  if (!current.secondary || (page != current.primary && page != current.secondary)) {
    return false;
  }
  if (!window.hasPaneTabs()) {
    auto& pane = window.panes[0];
    const auto survivor = page == current.primary ? current.secondary : current.primary;
    m_splits.erase(pane.selected);
    std::ranges::replace(pane.tabs, pane.selected, survivor);
    pane.selected = window.active = survivor;
    sessionChanged(id);
    return true;
  }
  if (page == window.panes[0].selected) {
    std::swap(window.panes[0], window.panes[1]);
  }
  for (auto tab : window.panes[1].tabs) {
    if (tab != page) {
      rememberClosed(tab);
    }
  }
  rememberClosed(page);
  window.panes[1] = {};
  window.active = window.panes[0].selected;
  sessionChanged(id);
  return true;
}

bool luciole::TabWorkspace::swapPanes(TabId page) {
  const auto id = owner(page);
  if (!id) {
    return false;
  }
  auto& window = m_windows.at(*id);
  if (window.hasPaneTabs()) {
    std::swap(window.panes[0], window.panes[1]);
  } else if (auto pair = m_splits.find(tabFor(page)); pair != m_splits.end()) {
    std::swap(pair->second.primary, pair->second.secondary);
  } else {
    return false;
  }
  sessionChanged(*id);
  return true;
}

bool luciole::TabWorkspace::resize(WindowId id, float value) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !std::isfinite(value)) {
    return false;
  }
  const auto split = m_splits.find(found->second.panes[0].selected);
  auto& fraction = split == m_splits.end() ? found->second.fraction : split->second.fraction;
  fraction = std::clamp(value, 0.2F, 0.8F);
  return true;
}

std::optional<luciole::TabId> luciole::TabWorkspace::other(WindowId id) const {
  const auto found = m_windows.find(id);
  if (found == m_windows.end()) {
    return std::nullopt;
  }
  const auto current = visible(found->second);
  if (!current.secondary) {
    return std::nullopt;
  }
  return current.active == current.primary ? current.secondary : current.primary;
}

bool luciole::TabWorkspace::removeWindow(WindowId id) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || found->second.tabCount() != 0) {
    return false;
  }
  m_windows.erase(found);
  return true;
}
