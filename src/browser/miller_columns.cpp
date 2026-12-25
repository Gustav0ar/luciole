#include "browser/miller_columns.h"

#include <algorithm>
#include <ranges>

void luciole::MillerColumns::notify() const {
  if (m_changed) {
    m_changed();
  }
}

std::unique_ptr<luciole::MillerColumns::Column>
luciole::MillerColumns::makeColumn(BrowserController& source, const Location& location, bool inheritHistory) {
  auto column = std::make_unique<Column>(Column{
      ++m_nextId,
      std::make_unique<BrowserController>(
          source.defaultSort(), source.model().filter().showHidden, source.model().filter().showBackups, m_mediaFacts
      ),
      location, std::nullopt, defaultWidth
  });
  column->browser->setFolderViews(source.folderViews());
  column->browser->model().setGroupingEnabled(false);
  column->browser->setSearchRecursive(source.searchRecursive());
  column->browser->setFolderSizeLimit(source.folderSizeLimit());
  column->browser->setFolderSizeEnabled(source.folderSizeEnabled());
  // File pickers limit what every column lists and selects.
  column->browser->model().setSingleSelection(source.model().singleSelection());
  if (const auto& filter = source.model().entryFilter()) {
    column->browser->model().setEntryFilter(filter);
  }
  if (inheritHistory) {
    column->browser->duplicateFrom(source);
  } else {
    column->browser->setRecentSort(source.recentSort());
  }
  column->browser->setViewDefaults(
      ViewMode::Miller, inheritHistory ? column->browser->viewport().iconSize : source.viewport().iconSize
  );
  column->browser->setChangedCallback([this] { notify(); });
  column->browser->setFileActivatedCallback([this](const Location& target) {
    if (m_activate) {
      m_activate(target);
    }
  });
  return column;
}

void luciole::MillerColumns::start(BrowserController& source, bool showParents) {
  const auto location = source.model().snapshot().location;
  if (!location) {
    return;
  }
  clear();
  m_showParents = showParents;
  m_history.clear();
  for (auto& visited : source.visitedLocations()) {
    if (m_history.empty() || m_history.back() != visited) {
      m_history.push_back(std::move(visited));
    }
  }
  m_historyIndex = m_history.empty() ? 0 : m_history.size() - 1;
  buildChain(makeColumn(source, *location));
}

// Keeps the columns up to the nearest one showing an ancestor; otherwise parents go up to a root folder.
void luciole::MillerColumns::buildChain(std::unique_ptr<Column> current) {
  std::vector<Location> parents;
  std::optional<std::size_t> kept;
  auto file = current->location;
  while (parents.size() + 1 < maxColumns && !(m_isRoot && m_isRoot(file))) {
    auto parent = file.parent();
    if (!parent || file == *parent) {
      break;
    }
    const auto found = std::ranges::find(m_columns, *parent, [](const auto& column) { return column->location; });
    if (found != m_columns.end()) {
      kept = static_cast<std::size_t>(found - m_columns.begin());
      break;
    }
    parents.push_back(*parent);
    file = std::move(*parent);
  }
  if (!kept && !m_showParents) {
    parents.clear();
  }
  trim(kept ? *kept + 1 : 0);
  if (kept) {
    auto& column = *m_columns.back();
    column.browser->model().clearSelection();
    column.seedPath = true;
    column.seedRevision = 0;
    column.pathEntry.reset();
  }
  for (const auto& parent : parents | std::views::reverse) {
    auto column = makeColumn(*current->browser, parent, false);
    column->seedPath = true;
    column->explicitPath = !m_columns.empty();
    m_columns.push_back(std::move(column));
  }
  current->identity.reset();
  current->explicitPath = !m_columns.empty();
  current->seedPath = false;
  current->seedRevision = 0;
  current->pathEntry.reset();
  m_columns.push_back(std::move(current));
  while (m_columns.size() > maxColumns) {
    dropFirst();
  }
  m_focused = m_columns.size() - 1;
  notify();
}

void luciole::MillerColumns::retire(std::unique_ptr<Column> column) {
  column->browser->setChangedCallback({});
  column->browser->setFileActivatedCallback({});
  column->browser->stop();
  m_retired.push_back(std::move(column));
}

void luciole::MillerColumns::trim(std::size_t count) {
  while (m_columns.size() > count) {
    auto column = std::move(m_columns.back());
    m_columns.pop_back();
    retire(std::move(column));
  }
  m_focused = m_columns.empty() ? 0 : std::min(m_focused, m_columns.size() - 1);
}

void luciole::MillerColumns::dropFirst() {
  auto first = std::move(m_columns.front());
  m_columns.erase(m_columns.begin());
  retire(std::move(first));
  m_focused = m_focused > 0 ? m_focused - 1 : 0;
}

void luciole::MillerColumns::clear() { trim(0); }
void luciole::MillerColumns::collectRetired() { m_retired.clear(); }

bool luciole::MillerColumns::focus(std::size_t index) {
  load(index);
  if (index >= m_columns.size() || index == m_focused) {
    return false;
  }
  m_focused = index;
  notify();
  return true;
}

void luciole::MillerColumns::load(std::size_t index) {
  if (index < m_columns.size() && m_columns[index]->browser->model().snapshot().status == DirectoryStatus::Idle) {
    m_columns[index]->browser->open(m_columns[index]->location);
  }
}

void luciole::MillerColumns::interact(std::size_t index) {
  if (index < m_columns.size() && m_columns[index]->seedPath) {
    m_columns[index]->seedPath = false;
    notify();
  }
}

void luciole::MillerColumns::synchronize() {
  if (!enabled()) {
    return;
  }
  // Address-bar, history, search-result and sidebar navigation can replace a
  // column's location. Reuse the controller carrying that visit's history.
  for (std::size_t i = 0; i < m_columns.size(); ++i) {
    const auto target = m_columns[i]->browser->model().snapshot().location;
    if (!target || *target == m_columns[i]->location) {
      continue;
    }
    std::optional<std::size_t> ancestor;
    for (std::size_t j = 0; j < i; ++j) {
      if (m_columns[j]->location == *target) {
        ancestor = j;
      }
    }
    auto moved = std::move(m_columns[i]);
    m_columns.erase(m_columns.begin() + static_cast<std::ptrdiff_t>(i));
    moved->location = *target;
    if (ancestor) {
      moved->identity = m_columns[*ancestor]->identity;
      moved->explicitPath = m_columns[*ancestor]->explicitPath;
      moved->seedPath = false;
      moved->pathEntry.reset();
      trim(*ancestor);
      m_columns.push_back(std::move(moved));
      m_focused = *ancestor;
      notify();
    } else {
      buildChain(std::move(moved));
    }
    break;
  }
  for (std::size_t i = 0; i < m_columns.size(); ++i) {
    auto& browser = *m_columns[i]->browser;
    const auto& model = browser.model();
    if (!browser.searchQuery().empty()) {
      if (i + 1 < m_columns.size()) {
        trim(i + 1);
        notify();
      }
      continue;
    }
    if (model.snapshot().status == DirectoryStatus::Loading || model.snapshot().status == DirectoryStatus::Idle) {
      continue;
    }
    auto& parent = *m_columns[i];
    if (parent.seedPath && i + 1 < m_columns.size()) {
      auto& child = *m_columns[i + 1];
      if (!model.selection().selected.empty()) {
        parent.seedPath = false;
      } else {
        if (parent.seedRevision != model.snapshot().generation) {
          parent.seedRevision = model.snapshot().generation;
          parent.pathEntry.reset();
          const auto& entries = model.snapshot().entries;
          for (std::size_t source = 0; source < entries.size(); ++source) {
            if (entries.location(source) != child.location) {
              continue;
            }
            const auto& entry = *model.entry(entries.brief(source).id);
            if (entry.metadataPending) {
              break;
            }
            auto identity = entry.identity();
            if (child.identity && child.identity != identity) {
              parent.seedPath = false;
              break;
            }
            child.identity = std::move(identity);
            if (entry.type == luciole::FileType::Directory || entry.symlink) {
              parent.pathEntry = entry.id;
            }
            break;
          }
        }
        if (parent.pathEntry && browser.model().select(*parent.pathEntry)) {
          parent.seedPath = false;
        }
        // Hidden or unreadable ancestors must not discard the requested folder.
        if (parent.seedPath) {
          continue;
        }
      }
    }
    const auto& selected = model.selection().selected;
    const auto* entry = selected.size() == 1 ? model.entry(*selected.begin()) : nullptr;
    if (entry && entry->metadataPending) {
      continue;
    }
    const bool folder = entry && entry->isFolderLink() && !entry->symlink && browser.searchQuery().empty();
    if (i + 1 < m_columns.size()) {
      auto& child = *m_columns[i + 1];
      const auto location = entry ? std::optional(entry->navigationLocation()) : std::nullopt;
      const auto identity = entry ? entry->identity() : std::nullopt;
      if (child.explicitPath && !child.identity && entry && location == child.location) {
        child.identity = identity;
      }
      const bool linkedPath = child.explicitPath && entry && entry->symlink;
      if ((!folder && !linkedPath) || location != child.location || identity != child.identity) {
        trim(i + 1);
        notify();
      }
    }
    if (i != m_focused || !folder || i + 1 < m_columns.size()) {
      continue;
    }
    const auto destination = entry->navigationLocation();
    const auto identity = entry->identity();
    const bool cycle = std::ranges::any_of(m_columns, [&](const auto& column) {
      return column->location == destination || (identity && column->identity == identity);
    });
    if (cycle) {
      continue;
    }
    auto child = makeColumn(browser, destination, false);
    child->identity = identity;
    child->width = m_columns[i]->width;
    child->fixedWidth = m_columns[i]->fixedWidth;
    child->browser->open(destination);
    if (m_columns.size() == maxColumns) {
      dropFirst();
    }
    m_columns.push_back(std::move(child));
    notify();
    break;
  }
  record();
}

void luciole::MillerColumns::record() {
  const auto& target = m_columns.back()->location;
  if (!m_history.empty() && m_history[m_historyIndex] == target) {
    return;
  }
  if (!m_history.empty()) {
    m_history.erase(m_history.begin() + static_cast<std::ptrdiff_t>(m_historyIndex + 1), m_history.end());
  }
  m_history.push_back(target);
  if (m_history.size() > maxHistory) {
    m_history.erase(m_history.begin());
  }
  m_historyIndex = m_history.size() - 1;
}

void luciole::MillerColumns::show(const Location& target) {
  const auto found = std::ranges::find(m_columns, target, [](const auto& column) { return column->location; });
  if (found != m_columns.end()) {
    const auto index = static_cast<std::size_t>(found - m_columns.begin());
    trim(index + 1);
    m_columns[index]->browser->model().clearSelection();
    m_focused = index;
    notify();
    return;
  }
  auto column = makeColumn(active(), target, false);
  column->browser->open(target);
  buildChain(std::move(column));
}

bool luciole::MillerColumns::back() {
  if (!enabled() || !canBack()) {
    return false;
  }
  show(m_history[--m_historyIndex]);
  return true;
}

bool luciole::MillerColumns::forward() {
  if (!enabled() || !canForward()) {
    return false;
  }
  show(m_history[++m_historyIndex]);
  return true;
}

bool luciole::MillerColumns::up() {
  if (!enabled() || m_focused != 0) {
    return false;
  }
  auto parent = m_columns.front()->location.parent();
  if (!parent || *parent == m_columns.front()->location) {
    return false;
  }
  if (m_columns.size() == maxColumns) {
    trim(maxColumns - 1);
  }
  auto column = makeColumn(*m_columns.front()->browser, *parent, false);
  column->seedPath = true;
  m_columns.front()->explicitPath = true;
  m_columns.insert(m_columns.begin(), std::move(column));
  m_focused = 0;
  notify();
  return true;
}

bool luciole::MillerColumns::enter() {
  synchronize();
  return focus(m_focused + 1);
}

void luciole::MillerColumns::reroot() {
  if (!m_isRoot) {
    return;
  }
  const auto root = std::ranges::find_if(m_columns | std::views::reverse, [this](const auto& column) {
    return m_isRoot(column->location);
  });
  if (root == m_columns.rend()) {
    return;
  }
  const auto count = m_columns.size() - 1 - static_cast<std::size_t>(std::distance(m_columns.rbegin(), root));
  for (std::size_t i = 0; i < count; ++i) {
    dropFirst();
  }
  if (count > 0) {
    notify();
  }
}
