#include "browser/tab_workspace.h"
#include "config/state_store.h"
#include "test_check.h"

#include <algorithm>
#include <cmath>
#include <print>
#include <random>
#include <set>
#include <stdexcept>

namespace {
  void invariant(const luciole::TabWorkspace& workspace, std::size_t limit = luciole::TabWorkspace::tabLimit) {
    std::set<luciole::TabId> ids;
    std::size_t tabCount = 0;
    for (const auto& [id, window] : workspace.windows()) {
      tabCount += window.tabCount();
      TEST_CHECK(window.panes[0].selected || !window.hasPaneTabs());
      TEST_CHECK(window.active == workspace.layout(window.activePane().selected).active);
      const auto visible = workspace.visible(window);
      TEST_CHECK(visible.active == window.active);
      TEST_CHECK(visible.active == visible.primary || visible.active == visible.secondary);
      TEST_CHECK(workspace.other(id).has_value() == (visible.secondary != 0));
      TEST_CHECK(std::isfinite(window.fraction) && window.fraction >= 0.2F && window.fraction <= 0.8F);
      for (const auto& pane : window.panes) {
        TEST_CHECK(pane.tabs.empty() ? !pane.selected : std::ranges::contains(pane.tabs, pane.selected));
        for (auto tab : pane.tabs) {
          TEST_CHECK(tab && workspace.owner(tab) == id);
          const auto pages = workspace.layout(tab);
          TEST_CHECK(pages.primary && ids.insert(pages.primary).second && workspace.owner(pages.primary) == id);
          if (pages.secondary) {
            TEST_CHECK(!window.hasPaneTabs());
            TEST_CHECK(ids.insert(pages.secondary).second && workspace.owner(pages.secondary) == id);
            TEST_CHECK(workspace.tabFor(pages.secondary) == tab && workspace.tabFor(pages.primary) == tab);
          }
        }
      }
    }
    TEST_CHECK(tabCount == workspace.openTabCount());
    TEST_CHECK(tabCount <= limit);
    for (auto tab : workspace.closed()) {
      const auto pages = workspace.layout(tab);
      TEST_CHECK(ids.insert(pages.primary).second && !workspace.owner(pages.primary));
      if (pages.secondary) {
        TEST_CHECK(ids.insert(pages.secondary).second && !workspace.owner(pages.secondary));
      }
    }
    TEST_CHECK(workspace.closed().size() <= 16);
  }

  void workflows() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow(), other = workspace.addWindow();
    const auto a = workspace.addTab(window);
    const auto b = workspace.addTab(window);
    const auto c = workspace.addPane(window);
    const auto d = workspace.addTab(window);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(c && d && !workspace.addPane(window));
    TEST_CHECK(view.active == d && workspace.other(window) == b);
    TEST_CHECK(workspace.resize(window, 0.35F));
    TEST_CHECK(workspace.select(window, a) && workspace.other(window) == d);
    TEST_CHECK(!workspace.focus(window, c) && workspace.focus(window, d));
    TEST_CHECK(workspace.select(window, c) && workspace.other(window) == a);
    TEST_CHECK(view.fraction == 0.35F);
    TEST_CHECK(workspace.swapPanes(c) && view.active == c);
    TEST_CHECK(view.panes[0].tabs == std::vector({c, d}) && view.panes[1].tabs == std::vector({a, b}));
    TEST_CHECK(workspace.move(b, window, 0) && view.panes[1].tabs == std::vector({b, a}));
    TEST_CHECK(workspace.move(d, other, 0) && workspace.owner(d) == other && view.active == c);
    TEST_CHECK(workspace.move(c, other, 1) && !view.hasPaneTabs() && view.active == a);
    TEST_CHECK(workspace.windows().at(other).activePane().tabs == std::vector({d, c}));
    TEST_CHECK(!workspace.select(window, c) && !workspace.addTab(window, false, c));
    invariant(workspace);
  }

  void backgroundTabs() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto original = workspace.addTab(window, false);
    const auto split = workspace.addPane(window);
    const auto background = workspace.addTab(window, false);
    const auto left = workspace.addTab(window, false, original);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(view.panes[0].tabs == std::vector({original, left}));
    TEST_CHECK(view.panes[1].tabs == std::vector({split, background}));
    TEST_CHECK(view.active == split && workspace.other(window) == original);
    TEST_CHECK(workspace.close(left) && view.active == split && workspace.other(window) == original);
    TEST_CHECK(workspace.reopen(window, original) && view.active == left && workspace.other(window) == split);
    const auto foreground = workspace.addTab(window, true, background);
    TEST_CHECK(view.active == foreground && workspace.other(window) == left);
    TEST_CHECK(workspace.close(foreground) && view.active == background);
    TEST_CHECK(workspace.close(left) && view.active == background && workspace.other(window) == original);
    TEST_CHECK(workspace.close(original) && !view.hasPaneTabs() && view.active == background);
    invariant(workspace);
  }

  void moveBetweenPanes() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto a = workspace.addTab(window), b = workspace.addTab(window);
    const auto c = workspace.addPane(window);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(workspace.move(b, window, 0, c));
    TEST_CHECK(view.active == b && workspace.other(window) == a);
    TEST_CHECK(view.panes[1].tabs == std::vector({b, c}));
    TEST_CHECK(!workspace.move(a, window, 0, 999));
    TEST_CHECK(workspace.move(a, window, 1, b) && !view.hasPaneTabs());
    TEST_CHECK(view.active == a && view.activePane().tabs == std::vector({b, a, c}));
    invariant(workspace);
  }

  void closeEitherPane() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto a = workspace.addTab(window), b = workspace.addTab(window);
    const auto c = workspace.addPane(window), d = workspace.addTab(window);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(!workspace.closePane(window, a));
    TEST_CHECK(workspace.closePane(window, b) && view.active == d && !view.hasPaneTabs());
    TEST_CHECK(view.activePane().tabs == std::vector({c, d}));
    TEST_CHECK(!workspace.owner(a) && !workspace.owner(b) && workspace.closed().back() == b);
    TEST_CHECK(!workspace.closePane(window, d) && !workspace.unsplit(window));
    const auto added = workspace.addPane(window);
    TEST_CHECK(!workspace.focus(window, c));
    TEST_CHECK(workspace.focus(window, d) && workspace.unsplit(window));
    TEST_CHECK(view.active == d && !workspace.owner(added) && !view.hasPaneTabs());
    TEST_CHECK(workspace.addPane(window) && workspace.reopen(window));
    TEST_CHECK(view.active == added && workspace.other(window) == d);
    TEST_CHECK(workspace.unsplit(window) && view.active == added && !workspace.owner(d));
    invariant(workspace);
  }

  void windowsShareTabLimit() {
    luciole::TabWorkspace workspace;
    const auto first = workspace.addWindow();
    const auto tab = workspace.addTab(first);
    const auto pane = workspace.addPane(first);
    TEST_CHECK(tab && pane);
    for (std::size_t i = 2; i < luciole::TabWorkspace::tabLimit; ++i) {
      const auto window = workspace.addWindow();
      TEST_CHECK(window && workspace.addTab(window));
    }
    TEST_CHECK(!workspace.addTab(first));
    const auto detached = workspace.addWindow();
    TEST_CHECK(workspace.move(tab, detached, 0));
    TEST_CHECK(workspace.owner(pane) == first && workspace.windows().at(first).active == pane);
    TEST_CHECK(!workspace.addTab(detached) && !workspace.addPane(detached));
    TEST_CHECK(workspace.close(tab) && workspace.removeWindow(detached));
    TEST_CHECK(workspace.addTab(first) && !workspace.reopen(first));
    invariant(workspace);
  }

  void sessionChanges() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto other = workspace.addWindow();
    std::vector<luciole::WindowId> changes;
    workspace.setSessionChangedCallback([&](auto id) { changes.push_back(id); });
    const auto tab = workspace.addTab(window);
    TEST_CHECK(workspace.select(window, tab) && workspace.focus(window, tab) && workspace.move(tab, window, 1));
    TEST_CHECK(workspace.resize(window, 0.25F) && changes.size() == 1);
    const auto pane = workspace.addPane(window);
    TEST_CHECK(workspace.focus(window, tab) && workspace.swapPanes(tab) && workspace.closePane(window, pane));
    TEST_CHECK(workspace.move(tab, other, 0) && workspace.close(tab) && workspace.reopen(window));
    TEST_CHECK((changes == std::vector{window, window, window, window, window, other, other, window}));
  }

  void restorePairedSession() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto other = workspace.addWindow();
    constexpr auto count = luciole::TabWorkspace::tabLimit;
    luciole::SavedWindow saved;
    saved.tabs.assign(
        count, {.primary = luciole::Location::fromPath("/left"), .secondary = luciole::Location::fromPath("/right")}
    );
    saved.activeTab = count - 1;
    saved.tabs.back().activePane = luciole::ActivePane::Secondary;
    TEST_CHECK(workspace.restore(window, saved, 2 * count - 1).empty());
    const auto tabs = workspace.restore(window, saved, 2 * count);
    TEST_CHECK(tabs.size() == count && workspace.windows().at(window).active == tabs.back().secondary);
    TEST_CHECK(workspace.other(window) == tabs.back().primary);
    TEST_CHECK(!workspace.addTab(window) && workspace.restore(other, saved, 2 * count).empty());
    invariant(workspace, 2 * count);
    TEST_CHECK(workspace.unsplit(window) && workspace.openTabCount() == count);
    TEST_CHECK(!workspace.addTab(window) && !workspace.reopen(window));
    TEST_CHECK(workspace.close(tabs.back().secondary) && workspace.reopen(window));
    invariant(workspace);
  }

  void splitInsideTab() {
    luciole::TabWorkspace workspace;
    workspace.setTabsPerPane(false);
    const auto window = workspace.addWindow();
    const auto other = workspace.addWindow();
    const auto left = workspace.addTab(window);
    const auto right = workspace.addPane(window);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(right && view.tabCount() == 1 && workspace.other(window) == left);
    TEST_CHECK(workspace.resize(window, 0.35F));
    const auto single = workspace.addTab(window, true, right);
    TEST_CHECK(single && !workspace.other(window) && view.active == single);
    TEST_CHECK(workspace.swapPanes(right) && view.active == single && !workspace.other(window));
    TEST_CHECK(workspace.select(window, left) && view.active == right && workspace.other(window) == left);
    TEST_CHECK(workspace.visible(view).fraction == 0.35F);
    TEST_CHECK(!workspace.swapPanes(single) && workspace.visible(view).primary == right);
    TEST_CHECK(workspace.focus(window, left) && workspace.select(window, single));
    TEST_CHECK(workspace.select(window, left) && view.active == left && workspace.other(window) == right);
    TEST_CHECK(workspace.close(right) && view.active == single && !workspace.owner(left));
    TEST_CHECK(workspace.reopen(window) && view.active == left && workspace.other(window) == right);
    TEST_CHECK(workspace.move(right, other, 0) && view.active == single);
    TEST_CHECK(workspace.owner(right) == other && workspace.owner(left) == other);
    TEST_CHECK(workspace.closePane(other, left) && !workspace.owner(left));
    TEST_CHECK(!workspace.other(other) && workspace.windows().at(other).active == right);
    TEST_CHECK(workspace.addPane(other) && workspace.focus(other, right) && workspace.unsplit(other));
    TEST_CHECK(workspace.windows().at(other).active == right);
    invariant(workspace);
  }

  void changeTabMode() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto a = workspace.addTab(window), b = workspace.addTab(window);
    const auto c = workspace.addPane(window), d = workspace.addTab(window);
    const auto& view = workspace.windows().at(window);
    workspace.setTabsPerPane(false);
    TEST_CHECK(view.active == d && workspace.other(window) == b && !view.hasPaneTabs());
    TEST_CHECK(view.panes[0].tabs == std::vector({a, b, c}));
    TEST_CHECK(workspace.select(window, a) && !workspace.other(window));
    const auto extra = workspace.addPane(window);
    TEST_CHECK(extra && workspace.focus(window, a));
    workspace.setTabsPerPane(true);
    TEST_CHECK(view.active == a && workspace.other(window) == extra);
    TEST_CHECK(view.panes[0].tabs == std::vector({a, b, c}) && view.panes[1].tabs == std::vector({extra, d}));
    workspace.setTabsPerPane(false);
    TEST_CHECK(workspace.close(a));
    workspace.setTabsPerPane(true);
    TEST_CHECK(workspace.reopen(window) && view.active == a);
    TEST_CHECK(workspace.reopen(window) && view.active == extra);
    invariant(workspace);
  }

  void restoreSharedBar() {
    luciole::TabWorkspace workspace;
    workspace.setTabsPerPane(false);
    const auto window = workspace.addWindow();
    luciole::SavedWindow saved;
    saved.tabs.assign(5, {.primary = luciole::Location::fromPath("/home"), .secondary = std::nullopt});
    saved.split = luciole::SavedSplit{.firstSecondary = 2, .otherTab = 1};
    saved.activeTab = 3;
    const auto tabs = workspace.restore(window, saved, 5);
    const auto& view = workspace.windows().at(window);
    TEST_CHECK(tabs.size() == 5 && view.active == tabs[3].primary && workspace.other(window) == tabs[1].primary);
    TEST_CHECK(view.panes[0].tabs == std::vector({tabs[0].primary, tabs[1].primary, tabs[2].primary, tabs[4].primary}));
    TEST_CHECK(workspace.unsplit(window) && view.tabCount() == 4 && view.active == tabs[3].primary);
    while (workspace.openTabCount() < luciole::TabWorkspace::tabLimit) {
      TEST_CHECK(workspace.addTab(window));
    }
    TEST_CHECK(!workspace.addTab(window) && workspace.addPane(window));
    invariant(workspace);
  }

  void transitions() {
    luciole::TabWorkspace workspace;
    std::mt19937 random(42);
    for (int i = 0; i < 4; ++i) {
      workspace.addWindow();
    }
    for (int i = 0; i < 10000; ++i) {
      const auto window = 1 + random() % 4;
      const auto page = 1 + random() % 500;
      switch (random() % 14) {
      case 12:
        workspace.setTabsPerPane(random() % 2 != 0);
        break;
      case 13:
        workspace.close(workspace.windows().at(window).active);
        break;
      case 0:
        workspace.addTab(window, random() % 2 != 0);
        break;
      case 1:
        workspace.close(page);
        break;
      case 2:
        workspace.reopen(window);
        break;
      case 3:
        workspace.select(window, page);
        break;
      case 4:
        workspace.move(page, window, random() % 40);
        break;
      case 5:
        workspace.addPane(window);
        break;
      case 6:
        workspace.unsplit(window);
        break;
      case 7:
        workspace.swapPanes(workspace.windows().at(window).active);
        break;
      case 8:
        workspace.resize(window, static_cast<float>(random() % 400) / 100 - 1);
        break;
      case 10:
        workspace.closePane(window, workspace.windows().at(window).active);
        break;
      case 11:
        if (const auto other = workspace.other(window)) {
          workspace.move(workspace.windows().at(window).active, window, random() % 40, *other);
        }
        break;
      case 9:
        workspace.focus(window, page);
        break;
      }
      invariant(workspace, 2 * luciole::TabWorkspace::tabLimit);
    }
    TEST_CHECK(!workspace.resize(1, NAN));
  }
} // namespace
int main() {
  try {
    workflows();
    backgroundTabs();
    moveBetweenPanes();
    closeEitherPane();
    windowsShareTabLimit();
    sessionChanges();
    restorePairedSession();
    splitInsideTab();
    changeTabMode();
    restoreSharedBar();
    transitions();
    std::println("tab workspace checks passed");
  } catch (const std::exception& error) {
    std::println(stderr, "tab workspace test: {}", error.what());
    return 1;
  }
}
