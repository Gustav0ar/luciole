#include "render/animation/animation_manager.h"
#include "render/text/cairo_text_renderer.h"
#include "test_check.h"
#include "ui/browser/file_view.h"
#include "ui/browser/file_view_metrics.h"
#include "ui/controls/label.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <print>
#include <string>

namespace {
  // Real Pango measurements without a graphics context; file icons stay outside the viewport.
  class TextRenderer final : public Renderer {
  public:
    TextRenderer() { m_text.initialize(nullptr, nullptr); }
    void setTextScale(float scale) {
      m_scale = scale;
      ++m_generation;
    }
    TextMetrics measureText(
        std::string_view text, float size, const TextFont& font, float width, int lines, TextAlign align,
        TextEllipsize ellipsize, bool markup
    ) override {
      return metrics(m_text.measure(1.0F, text, size * m_scale, font, width, lines, align, ellipsize, markup));
    }
    TextMetrics measureFont(float size, const TextFont& font) override {
      return metrics(m_text.measureFont(1.0F, size * m_scale, font));
    }
    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}
    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}
    TextMetrics measureGlyph(char32_t, float) override { std::abort(); }
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
    std::uint64_t textMetricsGeneration() const noexcept override { return m_generation; }

  private:
    static TextMetrics metrics(const CairoTextRenderer::TextMetrics& m) {
      return {
          .width = m.width,
          .left = m.left,
          .right = m.right,
          .top = m.top,
          .bottom = m.bottom,
          .inkTop = m.inkTop,
          .inkBottom = m.inkBottom,
          .inkLeft = m.inkLeft,
          .inkRight = m.inkRight,
          .capHeight = m.capHeight,
          .lineCount = m.lineCount,
          .alignOffsetX = m.alignOffsetX
      };
    }
    CairoTextRenderer m_text;
    float m_scale = 1.0F;
    std::uint64_t m_generation = 0;
  };

  void testLiveInsertion() {
    const auto file = [](luciole::EntryId id, const std::string& name) {
      return luciole::DirectoryEntry{
          .id = id,
          .place = luciole::Location::fromPath("/fixture/" + name),
          .name = name,
          .type = luciole::FileType::Regular,
          .size = {},
          .modifiedSeconds = {}
      };
    };
    for (const auto mode : {luciole::ViewMode::List, luciole::ViewMode::Grid}) {
      luciole::BrowserController browser({}, false);
      luciole::FileIconCache icons;
      luciole::ThumbnailService thumbnails;
      luciole::FileViewAdapter adapter(browser, icons, thumbnails, mode, [] { return 0U; }, [] { return false; });
      AnimationManager animations;
      auto tile = adapter.createTile();
      tile->setAnimationManager(&animations);
      const auto bind = [&](std::size_t index) {
        adapter.setTileVisible(*tile, true);
        adapter.bindTile(*tile, index, false, false);
      };
      luciole::DirectorySnapshot listing{
          .generation = 1,
          .location = luciole::Location::fromPath("/fixture"),
          .status = luciole::DirectoryStatus::Ready,
          .entries = {file(1, "b"), file(2, "c"), file(4, "d")},
          .error = {},
          .monitorError = {}
      };
      browser.model().applySnapshot(listing);
      bind(0);
      adapter.finishLayout();
      TEST_CHECK(animations.hasActive());
      animations.reduceMotion();
      animations.tick(0);

      // A new file sorts ahead of the visible entry, reusing its slot in the same viewport.
      ++listing.generation;
      listing.entries = {file(3, "a"), file(1, "b"), file(2, "c"), file(4, "d")};
      browser.model().applySnapshot(listing);
      bind(0);
      TEST_CHECK(tile->opacity() == 1.0F);
      TEST_CHECK(tile->translateY() == 0.0F);
      TEST_CHECK(!animations.hasActive());

      // Scrolling an older file into view in the same layout still starts its reveal.
      bind(2);
      TEST_CHECK(animations.hasActive());
      adapter.finishLayout();
      bind(0);
      TEST_CHECK(!animations.hasActive());

      // A metadata publication can share a frame with a scroll. Only arrivals skip the reveal.
      ++listing.generation;
      auto updated = file(1, "b");
      updated.size = 42;
      listing.entries = {file(3, "a"), updated, file(2, "c"), file(4, "d")};
      browser.model().applySnapshot(listing);
      bind(3);
      TEST_CHECK(animations.hasActive());
    }
  }

  void testCatalogueRowMovesWhileRefreshing() {
    luciole::BrowserController browser({}, false);
    luciole::FileIconCache icons;
    luciole::ThumbnailService thumbnails;
    luciole::FileViewAdapter adapter(
        browser, icons, thumbnails, luciole::ViewMode::List, [] { return 0U; }, [] { return false; }
    );
    auto first = adapter.createTile();
    auto second = adapter.createTile();
    luciole::BrowseCatalogue catalogue;
    catalogue.folder = std::make_shared<const luciole::Location>(luciole::Location::fromPath("/fixture"));
    catalogue.names = "b";
    catalogue.items.push_back({.id = 1, .length = 1, .type = luciole::FileType::Regular});
    luciole::DirectoryEntry file{
        .id = 1,
        .place = catalogue.folder->child("b"),
        .name = "b",
        .type = luciole::FileType::Regular,
        .size = 123,
        .modifiedSeconds = {}
    };
    luciole::DirectorySnapshot listing{
        .generation = 1,
        .location = *catalogue.folder,
        .status = luciole::DirectoryStatus::Ready,
        .entries = luciole::DirectoryEntries(catalogue).withFacts({{0, file}}),
        .error = {},
        .monitorError = {}
    };
    const auto hasSize = [](this const auto& self, const Node& node) -> bool {
      if (const auto* label = dynamic_cast<const Label*>(&node); label && label->text().contains("123")) {
        return true;
      }
      return std::ranges::any_of(node.children(), [&](const auto& child) { return self(*child); });
    };
    browser.model().applySnapshot(listing);
    adapter.setTileVisible(*first, true);
    adapter.bindTile(*first, 0, false, false);
    adapter.finishLayout();
    TEST_CHECK(hasSize(*first));

    catalogue.names += 'a';
    catalogue.items.push_back({.id = 2, .offset = 1, .length = 1, .type = luciole::FileType::Regular});
    const auto refresh = [&] {
      ++listing.generation;
      listing.entries = luciole::DirectoryEntries(catalogue);
      browser.model().applySnapshot(listing);
      adapter.setTileVisible(*first, true);
      adapter.bindTile(*first, 0, false, false);
      adapter.setTileVisible(*second, true);
      adapter.bindTile(*second, 1, false, false);
      adapter.finishLayout();
    };
    refresh();
    TEST_CHECK(browser.model().entry(1)->metadataPending);
    TEST_CHECK(!hasSize(*first));
    TEST_CHECK(hasSize(*second));

    // Switching views destroys the old pool. A later visit must not resurrect its cached details.
    adapter.destroyTile(*first);
    adapter.destroyTile(*second);
    first = adapter.createTile();
    second = adapter.createTile();
    refresh();
    TEST_CHECK(!hasSize(*second));

    // Rebind a known entry to exercise replacement independently of the view switch.
    listing.entries = listing.entries.withFacts({{0, file}});
    browser.model().applySnapshot(listing);
    adapter.bindTile(*second, 1, false, false);
    adapter.finishLayout();
    TEST_CHECK(hasSize(*second));

    // Replacing b with another file at the same path must retire its presentation.
    catalogue.items.front().id = 3;
    refresh();
    TEST_CHECK(!hasSize(*second));
  }

  void testTextInsideHighlight() {
    TextRenderer renderer;
    luciole::BrowserController browser({}, false);
    luciole::FileIconCache icons;
    luciole::ThumbnailService thumbnails;
    luciole::FileViewAdapter adapter(
        browser, icons, thumbnails, luciole::ViewMode::Grid, [] { return 0U; }, [] { return false; }
    );
    adapter.setGridIconSize(160.0F);
    auto tile = adapter.createTile();
    adapter.setTileVisible(*tile, false);
    auto extra = std::make_shared<luciole::EntryExtra>();
    extra->parentDisplayName = "wallpapers";
    const luciole::DirectoryEntry entry{
        .id = 1,
        .place = luciole::Location::fromPath("/fixture/sculpted_ascent_light.webp"),
        .name = "sculpted_ascent_light.webp",
        .type = luciole::FileType::Regular,
        .size = 4096,
        .modifiedSeconds = 12345,
        .extra = extra
    };
    bool wrapped = false;
    std::uint64_t generation = 0;
    for (const float scale : {1.0F, 16.0F / 14.0F, 24.0F / 14.0F, 2.0F}) {
      renderer.setTextScale(scale);
      for (const auto density : {luciole::ViewDensity::Compact, luciole::ViewDensity::Comfortable}) {
        for (const bool captions : {false, true}) {
          for (const bool context : {false, true}) {
            auto shown = entry;
            if (!context) {
              shown.extra.reset();
            }
            browser.model().applySnapshot(
                {.generation = ++generation,
                 .location = luciole::Location::fromPath("/fixture"),
                 .status = luciole::DirectoryStatus::Ready,
                 .entries = {shown},
                 .error = {},
                 .monitorError = {}}
            );
            for (const bool gutters : {true, false}) {
              const luciole::BrowsePresentation presentation{
                  .density = density,
                  .captions = {.size = captions, .type = captions, .modified = captions},
                  .showEmblems = false,
                  .selectionGutters = gutters
              };
              adapter.setPresentation(presentation, false);
              for (const float width : {200.0F, 204.6F, 242.4F}) {
                const auto grid = luciole::gridMetrics(renderer, 160.0F, presentation, context);
                tile->setSize(width, grid.height);
                adapter.bindTile(*tile, 0, false, true);
                tile->layout(renderer);
                const auto& highlight = *tile->children().front();
                std::vector<const Label*> labels;
                for (const auto& child : tile->children()) {
                  const auto* label = dynamic_cast<const Label*>(child.get());
                  if (label != nullptr && label->visible()) {
                    labels.push_back(label);
                  }
                }
                std::ranges::sort(labels, {}, &Label::y);
                float previousBottom = 0.0F;
                for (const auto* label : labels) {
                  const bool name = label->text() == entry.name;
                  const auto ink = renderer.measureText(
                      label->text(), label->fontSize(), label->font(), label->textWrapWidth(), name ? 2 : 1,
                      label->textAlign(), label->ellipsize(), false
                  );
                  wrapped = wrapped || (name && ink.lineCount == 2);
                  const float top = label->y() + label->baselineOffset() + ink.inkTop;
                  const float bottom = label->y() + label->baselineOffset() + ink.inkBottom;
                  TEST_CHECK(top >= highlight.y() - 1.0F);
                  TEST_CHECK(bottom <= highlight.y() + highlight.height() + 1.0F);
                  TEST_CHECK(label->y() + label->height() <= highlight.y() + highlight.height() + 0.01F);
                  TEST_CHECK(top >= previousBottom - 1.0F);
                  previousBottom = bottom;
                }
              }
            }
          }
        }
      }
    }
    TEST_CHECK(wrapped);
  }
} // namespace

int main() {
  testLiveInsertion();
  testCatalogueRowMovesWhileRefreshing();
  testTextInsideHighlight();
  std::println("file grid layout checks passed");
}
