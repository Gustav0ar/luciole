#include "event_loop/glib_poll_source.h"
#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "test_check.h"
#include "ui/browser/file_tooltip.h"
#include "ui/controls/label.h"
#include "ui/controls/tooltip_presenter.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <sys/stat.h>
#include <thread>

namespace {
  namespace fs = std::filesystem;
  class MetricsRenderer final : public Renderer {
  public:
    int measurements = 0;
    std::uint64_t generation = 0;
    std::uint64_t textMetricsGeneration() const noexcept override { return generation; }
    TextMetrics measureText(
        std::string_view text, float size, const TextFont&, float width, int, TextAlign, TextEllipsize, bool
    ) override {
      ++measurements;
      const float natural = static_cast<float>(text.size()) * size * 0.5F;
      return {
          .width = width > 0 ? std::min(width, natural) : natural, .bottom = size, .capHeight = size, .lineCount = 1
      };
    }
    TextMetrics measureFont(float size, const TextFont&) override { return {.bottom = size, .capHeight = size}; }
    TextMetrics measureGlyph(char32_t, float size) override { return {.width = size, .bottom = size}; }
    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}
    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1; }
  };
  void wait(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
      while (g_main_context_iteration(nullptr, false)) {
      }
      TEST_CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  void drain() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    wait([&] { return std::chrono::steady_clock::now() >= deadline; });
  }
  bool hasText(const Node& node, const std::string& text) {
    if (!node.visible()) {
      return false;
    }
    if (const auto* label = dynamic_cast<const Label*>(&node); label && label->text() == text) {
      return true;
    }
    return std::ranges::any_of(node.children(), [&](const auto& child) { return hasText(*child, text); });
  }
  void presenterChecks() {
    MetricsRenderer renderer;
    Node scene;
    scene.setSize(480, 240);
    auto area = std::make_unique<InputArea>();
    area->setSize(100, 32);
    std::string text = "<first>";
    bool empty = false;
    area->setTooltipProvider(
        [&] -> TooltipContent {
          if (empty) {
            return {};
          }
          std::vector<TooltipRow> rows;
          rows.push_back({"<key>", text});
          return rows;
        },
        std::chrono::milliseconds(100)
    );
    scene.addChild(std::move(area));
    int updates = 0;
    TooltipPresenter presenter([&] { ++updates; });
    const auto sync = [&] { presenter.sync(renderer, scene, 10, 10, {480, 240}); };
    const auto wake = [&] {
      const int before = updates;
      wait([&] {
        TimerManager::instance().tick();
        return updates > before;
      });
    };
    presenter.resume();
    sync();
    TEST_CHECK(!presenter.visible());
    wake();
    sync();
    TEST_CHECK(presenter.visible() && hasText(presenter, "<first>") && hasText(presenter, "<key>"));
    TEST_CHECK(presenter.width() <= 480 && presenter.height() <= 240);
    presenter.clearDirty();
    for (int i = 0; i < 43; ++i) {
      sync();
      TEST_CHECK(!presenter.paintDirty() && !presenter.layoutDirty());
    }
    text = "second";
    wake();
    sync();
    TEST_CHECK(presenter.visible() && hasText(presenter, "second") && !hasText(presenter, "<first>"));
    TEST_CHECK(presenter.paintDirty());
    empty = true;
    wake();
    sync();
    TEST_CHECK(!presenter.visible());
    empty = false;
    wake();
    sync();
    TEST_CHECK(presenter.visible());
    presenter.dismiss();
    const int before = updates;
    scene.removeChild(scene.children().front().get()).reset();
    drain();
    TimerManager::instance().tick();
    TEST_CHECK(updates == before && !presenter.visible());
    presenter.resume();
    sync();
    TEST_CHECK(!presenter.visible());
  }
  std::string value(const luciole::FileTooltipData& data, const std::string& key) {
    for (const auto& row : data.rows()) {
      if (row.key == key) {
        return row.value;
      }
    }
    return {};
  }
  luciole::FileTooltipTarget target(const fs::path& path) {
    luciole::FileTooltipTarget result{
        .context = "page:column:context",
        .entry =
            {.id = 1,
             .place = luciole::Location::fromPath(path.native()),
             .name = path.filename().native(),
             .type = luciole::FileType::Regular,
             .size = std::nullopt,
             .modifiedSeconds = std::nullopt},
        .typeLabel = "Unknown",
    };
    result.entry.setDisplayName("<literal> café");
    return result;
  }
  void cursorChecks(const fs::path& root) {
    MetricsRenderer renderer;
    Node scene;
    scene.setSize(600, 400);
    TooltipPresenter presenter([] {});
    const auto file = target(root / "literal <name> café.txt");
    float x = 80, y = 60;
    const auto sync = [&] { presenter.sync(renderer, scene, x, y, {600, 400}, file); };
    const auto show = [&] {
      presenter.resume();
      sync();
      wait([&] {
        TimerManager::instance().tick();
        sync();
        return presenter.visible();
      });
    };
    show();
    TEST_NEAR(presenter.x(), 92.0F, 0.5F);
    TEST_NEAR(presenter.y(), 76.0F, 0.5F);
    // Moving inside the hovered item keeps the tooltip where it appeared.
    x = 82;
    y = 61;
    sync();
    TEST_CHECK(presenter.visible());
    TEST_NEAR(presenter.x(), 92.0F, 0.5F);
    TEST_NEAR(presenter.y(), 76.0F, 0.5F);
    // Leaving the item dismisses it; the next dwell places it at the new pointer.
    x = 580;
    y = 380;
    presenter.sync(renderer, scene, x, y, {600, 400}, std::nullopt);
    TEST_CHECK(!presenter.visible());
    show();
    TEST_CHECK(presenter.x() >= 8 && presenter.x() + presenter.width() <= 592);
    TEST_CHECK(presenter.y() >= 8 && presenter.y() + presenter.height() < y);
    presenter.dismiss();
  }
  void motionInvalidationChecks(const fs::path& root) {
    MetricsRenderer renderer;
    Node scene;
    scene.setSize(600, 400);
    int updates = 0;
    auto overlay = std::make_unique<TooltipPresenter>([&] { ++updates; });
    auto& presenter = *overlay;
    scene.addChild(std::move(overlay));
    scene.clearDirty();
    for (int i = 0; i < 43; ++i) {
      presenter.resume();
      presenter.sync(renderer, scene, 80 + i % 10, 60, {600, 400});
      TEST_CHECK(!scene.paintDirty() && !scene.layoutDirty());
    }
    TEST_CHECK(updates == 0);
    const auto file = target(root / "literal <name> café.txt");
    presenter.resume();
    presenter.sync(renderer, scene, 80, 60, {600, 400}, file);
    TEST_CHECK(!presenter.visible() && !scene.paintDirty() && !scene.layoutDirty());
    // Pending motion updates the anchor without restarting the original dwell.
    for (int i = 0; i < 43; ++i) {
      presenter.sync(renderer, scene, 90, 70, {600, 400}, file);
      TEST_CHECK(!presenter.visible() && !scene.paintDirty() && !scene.layoutDirty());
    }
    wait([&] {
      TimerManager::instance().tick();
      return updates > 0;
    });
    presenter.sync(renderer, scene, 90, 70, {600, 400}, file);
    TEST_CHECK(presenter.visible() && scene.paintDirty());
    TEST_NEAR(presenter.x(), 102.0F, 0.5F);
    TEST_NEAR(presenter.y(), 86.0F, 0.5F);
    // Drain metadata before checking settled motion over the same item.
    drain();
    presenter.sync(renderer, scene, 90, 70, {600, 400}, file);
    scene.clearDirty();
    for (int i = 0; i < 43; ++i) {
      presenter.resume();
      presenter.sync(renderer, scene, 90 + i % 10, 70, {600, 400}, file);
      TEST_CHECK(presenter.visible() && !scene.paintDirty() && !scene.layoutDirty());
      TEST_NEAR(presenter.x(), 102.0F, 0.5F);
      TEST_NEAR(presenter.y(), 86.0F, 0.5F);
    }
    // A resized window and changed font metrics still remeasure and place the overlay.
    presenter.sync(renderer, scene, 90, 70, {250, 200}, file);
    TEST_CHECK(scene.paintDirty());
    TEST_CHECK(presenter.x() >= 8 && presenter.x() + presenter.width() <= 242);
    scene.clearDirty();
    const int measured = renderer.measurements;
    ++renderer.generation;
    presenter.sync(renderer, scene, 90, 70, {250, 200}, file);
    TEST_CHECK(renderer.measurements > measured);
    scene.clearDirty();
    const float previousHeight = presenter.height();
    presenter.setPadding(20, 20);
    presenter.sync(renderer, scene, 90, 70, {250, 200}, file);
    TEST_CHECK(presenter.height() > previousHeight && scene.paintDirty());
    scene.clearDirty();
    presenter.dismiss();
    TEST_CHECK(!presenter.visible() && scene.paintDirty());
    scene.clearDirty();
    presenter.dismiss();
    TEST_CHECK(!scene.paintDirty() && !scene.layoutDirty());
    presenter.resume();
    presenter.sync(renderer, scene, 100, 70, {600, 400}, file);
    TEST_CHECK(!presenter.visible() && !scene.paintDirty() && !scene.layoutDirty());
    const int before = updates;
    wait([&] {
      TimerManager::instance().tick();
      presenter.sync(renderer, scene, 100, 70, {600, 400}, file);
      return presenter.visible();
    });
    TEST_CHECK(updates > before && scene.paintDirty());
    TEST_NEAR(presenter.x(), 112.0F, 0.5F);
    scene.clearDirty();
    auto other = file;
    other.context = "another pane";
    presenter.sync(renderer, scene, 100, 70, {600, 400}, other);
    TEST_CHECK(!presenter.visible() && scene.paintDirty());
  }
  void checks(const fs::path& root) {
    const auto a = root / "literal <name> café.txt", b = root / "another.txt";
    std::ofstream(a) << "abc";
    std::ofstream(b) << "123456789";
    int replies = 0;
    luciole::FileTooltipData data([&] { ++replies; });
    auto first = target(a);
    data.show(first);
    TEST_CHECK(value(data, "Name") == "<literal> café" && value(data, "Size") == "Unknown");
    wait([&] { return replies == 1; });
    TEST_CHECK(value(data, "Name") == a.filename().native());
    TEST_CHECK(value(data, "Size") == "3 bytes" && value(data, "Modified") != "Unknown");
    std::ofstream(a, std::ios::app) << "def";
    data.refresh();
    wait([&] { return replies == 2; });
    TEST_CHECK(value(data, "Size") == "6 bytes");
    // Multi-megabyte files read as megabytes, not a raw byte count.
    const auto big = root / "big.bin";
    std::ofstream(big).close();
    std::filesystem::resize_file(big, 1234567);
    data.show(target(big));
    wait([&] { return replies == 3; });
    TEST_CHECK(value(data, "Size") == "1.2\xC2\xA0MiB");
    auto other = target(b);
    TEST_CHECK(!luciole::sameTooltipFile(first, other));
    auto recycled = first;
    recycled.entry.id = 2;
    TEST_CHECK(!luciole::sameTooltipFile(first, recycled));
    recycled = first;
    recycled.context = "another page";
    TEST_CHECK(!luciole::sameTooltipFile(first, recycled));
    auto twelveHour = first;
    twelveHour.timeFormat = luciole::TimeFormat::Hour12;
    TEST_CHECK(!luciole::sameTooltipFile(first, twelveHour));
    data.show(twelveHour);
    wait([&] { return replies == 4; });
    const auto modified12h = value(data, "Modified");
    TEST_CHECK(modified12h.ends_with(" AM") || modified12h.ends_with(" PM"));
    data.show(first);
    data.refresh();
    data.show(other);
    wait([&] { return value(data, "Size") == "9 bytes"; });
    drain();
    TEST_CHECK(value(data, "Name") == "another.txt");
    const auto before = replies;
    data.refresh();
    data.clear();
    drain();
    TEST_CHECK(replies == before && data.rows().empty());
    {
      luciole::FileTooltipData retired([&] { TEST_CHECK(false); });
      retired.show(first);
    }
    drain();
    const auto folder = root / "folder";
    fs::create_directory(folder);
    data.show(target(folder));
    wait([&] { return value(data, "Type") != "Unknown"; });
    TEST_CHECK(value(data, "Size").empty());
    const auto link = root / "link";
    fs::create_symlink("missing <literal>", link);
    data.show(target(link));
    wait([&] { return !value(data, "Target").empty(); });
    TEST_CHECK(value(data, "Target") == "missing <literal>");
    const auto fifo = root / "fifo";
    TEST_CHECK(::mkfifo(fifo.c_str(), 0600) == 0);
    data.show(target(fifo));
    const int fifoBefore = replies;
    wait([&] { return replies > fifoBefore; });
    fs::remove(b);
    data.show(other);
    wait([&] { return value(data, "Status") == "Metadata unavailable"; });
    TEST_CHECK(value(data, "Size").empty() && value(data, "Modified").empty());
    auto stale = first;
    stale.entry.setIdentity(luciole::FileIdentity{"filesystem", "obsolete"});
    data.show(stale);
    wait([&] { return value(data, "Status") == "This item changed"; });
    TEST_CHECK(value(data, "Size").empty());
  }
} // namespace

int main() {
  const luciole::GString directory(g_dir_make_tmp("luciole-tooltip-test-XXXXXX", nullptr));
  TEST_CHECK(directory != nullptr);
  checks(directory.get());
  presenterChecks();
  cursorChecks(directory.get());
  motionInvalidationChecks(directory.get());
  fs::remove_all(directory.get());
  std::println("file tooltip checks passed");
}
