#include "browser/tab_workspace.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
  using luciole::TabId;
  using luciole::TabWindow;

  void removeTab(TabWindow& window, std::size_t index, TabId tab) {
    auto& pane = window.panes[index];
    const auto next = pane.tabs.erase(std::ranges::find(pane.tabs, tab));
    if (pane.selected == tab) {
      pane.selected = pane.tabs.empty() ? 0 : next == pane.tabs.end() ? pane.tabs.back() : *next;
    }
    if (window.active == tab) {
      window.active = pane.selected ? pane.selected : window.panes[1 - index].selected;
    }
    if (window.panes[0].tabs.empty()) {
      window.panes[0] = std::exchange(window.panes[1], {});
    }
  }
} // namespace

std::optional<std::size_t> luciole::TabWindow::paneFor(TabId tab) const {
  for (std::size_t i = 0; i < panes.size(); ++i) {
    if (std::ranges::contains(panes[i].tabs, tab)) {
      return i;
    }
  }
  return std::nullopt;
}

std::size_t luciole::TabWorkspace::openTabCount() const {
  std::size_t count = 0;
  for (const auto& [id, window] : m_windows) {
    (void)id;
    count += window.tabCount();
  }
  return count;
}

luciole::WindowId luciole::TabWorkspace::addWindow() {
  const auto id = ++m_nextWindow;
  m_windows.emplace(id, TabWindow{});
  return id;
}

std::vector<luciole::TabId> luciole::TabWorkspace::restore(WindowId id, std::size_t count, std::size_t firstSecondary) {
  const auto found = m_windows.find(id);
  const auto open = openTabCount();
  // Paired sessions can hold twice the tab limit. Only startup may restore that many (restorePairedSession).
  if (found == m_windows.end()
      || found->second.active
      || !firstSecondary
      || firstSecondary > count
      || count > 2 * tabLimit
      || (open && open + count > tabLimit)) {
    return {};
  }
  auto& window = found->second;
  std::vector<TabId> tabs;
  tabs.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    auto& pane = window.panes[i < firstSecondary ? 0 : 1];
    tabs.push_back(++m_nextTab);
    pane.tabs.push_back(tabs.back());
    if (!pane.selected) {
      pane.selected = tabs.back();
    }
  }
  window.active = tabs.front();
  return tabs;
}

bool luciole::TabWorkspace::append(WindowId id, TabId tab, bool activate, TabId source) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || openTabCount() >= tabLimit) {
    return false;
  }
  auto& window = found->second;
  const auto target = source ? window.paneFor(source) : window.activeIndex();
  if (!target) {
    return false;
  }
  auto& pane = window.panes[*target];
  pane.tabs.push_back(tab);
  if (activate || !pane.selected) {
    pane.selected = window.active = tab;
  }
  return true;
}

luciole::TabId luciole::TabWorkspace::addTab(WindowId id, bool activate, TabId source) {
  return append(id, m_nextTab + 1, activate, source) ? ++m_nextTab : 0;
}

std::optional<luciole::WindowId> luciole::TabWorkspace::owner(TabId tab) const {
  for (const auto& [id, window] : m_windows) {
    if (window.paneFor(tab)) {
      return id;
    }
  }
  return std::nullopt;
}

bool luciole::TabWorkspace::select(WindowId id, TabId tab) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end()) {
    return false;
  }
  for (auto& pane : found->second.panes) {
    if (std::ranges::contains(pane.tabs, tab)) {
      pane.selected = found->second.active = tab;
      return true;
    }
  }
  return false;
}

bool luciole::TabWorkspace::focus(WindowId id, TabId page) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end()
      || !page
      || (page != found->second.panes[0].selected && page != found->second.panes[1].selected)) {
    return false;
  }
  found->second.active = page;
  return true;
}

void luciole::TabWorkspace::rememberClosed(TabId tab) {
  m_closed.push_back(tab);
  if (m_closed.size() > 16) {
    m_closed.erase(m_closed.begin());
  }
}

bool luciole::TabWorkspace::close(TabId tab) {
  const auto id = owner(tab);
  if (!id) {
    return false;
  }
  auto& window = m_windows.at(*id);
  removeTab(window, *window.paneFor(tab), tab);
  rememberClosed(tab);
  return true;
}

bool luciole::TabWorkspace::reopen(WindowId id, TabId source) {
  if (m_closed.empty() || !append(id, m_closed.back(), true, source)) {
    return false;
  }
  m_closed.pop_back();
  return true;
}

bool luciole::TabWorkspace::move(TabId tab, WindowId destination, std::size_t index, TabId target) {
  const auto origin = owner(tab);
  if (!origin || !m_windows.contains(destination)) {
    return false;
  }
  auto& from = m_windows.at(*origin);
  auto& to = m_windows.at(destination);
  const auto sourceIndex = *from.paneFor(tab);
  auto& source = from.panes[sourceIndex];
  const auto pane = target ? to.paneFor(target) : *origin == destination ? sourceIndex : to.activeIndex();
  if (!pane) {
    return false;
  }
  auto& dest = to.panes[*pane];
  const bool reorder = &source == &dest;
  if (reorder) {
    std::erase(dest.tabs, tab);
  }
  dest.tabs.insert(dest.tabs.begin() + static_cast<std::ptrdiff_t>(std::min(index, dest.tabs.size())), tab);
  if (!reorder) {
    dest.selected = tab;
    removeTab(from, sourceIndex, tab);
    to.active = tab;
  }
  return true;
}

luciole::TabId luciole::TabWorkspace::addPane(WindowId id) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !found->second.active || found->second.split() || openTabCount() >= tabLimit) {
    return 0;
  }
  const auto tab = ++m_nextTab;
  found->second.panes[1] = {.tabs = {tab}, .selected = tab};
  found->second.active = tab;
  return tab;
}

bool luciole::TabWorkspace::unsplit(WindowId id) {
  const auto inactive = other(id);
  return inactive && closePane(id, *inactive);
}

bool luciole::TabWorkspace::closePane(WindowId id, TabId page) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !found->second.split()) {
    return false;
  }
  auto& window = found->second;
  if (page == window.panes[0].selected) {
    std::swap(window.panes[0], window.panes[1]);
  } else if (page != window.panes[1].selected) {
    return false;
  }
  for (auto tab : window.panes[1].tabs) {
    if (tab != page) {
      rememberClosed(tab);
    }
  }
  rememberClosed(page);
  window.panes[1] = {};
  window.active = window.panes[0].selected;
  return true;
}

bool luciole::TabWorkspace::swap(WindowId id) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !found->second.split()) {
    return false;
  }
  std::swap(found->second.panes[0], found->second.panes[1]);
  return true;
}

bool luciole::TabWorkspace::resize(WindowId id, float value) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !std::isfinite(value)) {
    return false;
  }
  found->second.fraction = std::clamp(value, 0.2F, 0.8F);
  return true;
}

std::optional<luciole::TabId> luciole::TabWorkspace::other(WindowId id) const {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || !found->second.split()) {
    return std::nullopt;
  }
  const auto& window = found->second;
  return window.panes[1 - window.activeIndex()].selected;
}

bool luciole::TabWorkspace::removeWindow(WindowId id) {
  const auto found = m_windows.find(id);
  if (found == m_windows.end() || found->second.tabCount() != 0) {
    return false;
  }
  m_windows.erase(found);
  return true;
}
