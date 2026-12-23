#include "browser/tab_workspace.h"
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
      TEST_CHECK(window.panes[0].selected || !window.split());
      TEST_CHECK(window.active == window.activePane().selected);
      TEST_CHECK(std::isfinite(window.fraction) && window.fraction >= 0.2F && window.fraction <= 0.8F);
      for (const auto& pane : window.panes) {
        TEST_CHECK(pane.tabs.empty() ? !pane.selected : std::ranges::contains(pane.tabs, pane.selected));
        for (auto tab : pane.tabs) {
          TEST_CHECK(tab && ids.insert(tab).second && workspace.owner(tab) == id);
        }
      }
    }
    TEST_CHECK(tabCount == workspace.openTabCount());
    TEST_CHECK(tabCount <= limit);
    for (auto tab : workspace.closed()) {
      TEST_CHECK(ids.insert(tab).second && !workspace.owner(tab));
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
    TEST_CHECK(workspace.swap(window) && view.active == c);
    TEST_CHECK(view.panes[0].tabs == std::vector({c, d}) && view.panes[1].tabs == std::vector({a, b}));
    TEST_CHECK(workspace.move(b, window, 0) && view.panes[1].tabs == std::vector({b, a}));
    TEST_CHECK(workspace.move(d, other, 0) && workspace.owner(d) == other && view.active == c);
    TEST_CHECK(workspace.move(c, other, 1) && !view.split() && view.active == a);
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
    TEST_CHECK(workspace.close(original) && !view.split() && view.active == background);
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
    TEST_CHECK(workspace.move(a, window, 1, b) && !view.split());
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
    TEST_CHECK(workspace.closePane(window, b) && view.active == d && !view.split());
    TEST_CHECK(view.activePane().tabs == std::vector({c, d}));
    TEST_CHECK(!workspace.owner(a) && !workspace.owner(b) && workspace.closed().back() == b);
    TEST_CHECK(!workspace.closePane(window, d) && !workspace.unsplit(window));
    const auto added = workspace.addPane(window);
    TEST_CHECK(!workspace.focus(window, c));
    TEST_CHECK(workspace.focus(window, d) && workspace.unsplit(window));
    TEST_CHECK(view.active == d && !workspace.owner(added) && !view.split());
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

  void restorePairedSession() {
    luciole::TabWorkspace workspace;
    const auto window = workspace.addWindow();
    const auto other = workspace.addWindow();
    constexpr auto count = luciole::TabWorkspace::tabLimit;
    TEST_CHECK(workspace.restore(window, 2 * count + 1, count).empty());
    const auto tabs = workspace.restore(window, 2 * count, count);
    TEST_CHECK(tabs.size() == 2 * count);
    TEST_CHECK(workspace.select(window, tabs[count - 1]) && workspace.select(window, tabs.back()));
    TEST_CHECK(workspace.other(window) == tabs[count - 1]);
    TEST_CHECK(!workspace.addTab(window) && workspace.restore(other, 1, 1).empty());
    invariant(workspace, 2 * count);
    TEST_CHECK(workspace.unsplit(window) && workspace.openTabCount() == count);
    TEST_CHECK(!workspace.addTab(window) && !workspace.reopen(window));
    TEST_CHECK(workspace.close(tabs.back()) && workspace.reopen(window));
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
      switch (random() % 12) {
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
        workspace.swap(window);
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
      invariant(workspace);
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
    restorePairedSession();
    transitions();
    std::println("tab workspace checks passed");
  } catch (const std::exception& error) {
    std::println(stderr, "tab workspace test: {}", error.what());
    return 1;
  }
}
