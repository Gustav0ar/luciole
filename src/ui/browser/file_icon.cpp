#include "ui/browser/file_icon.h"

#include "render/core/renderer.h"
#include "render/core/texture_manager.h"
#include "render/scene/image_node.h"
#include "render/scene/rect_node.h"
#include "ui/browser/preview_layout.h"
#include "ui/builders.h"
#include "ui/surface_shadow.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <tuple>
#include <utility>

luciole::FileIcon::FileIcon(FileIconCache& cache, float size, ThumbnailService* thumbnails)
    : m_cache(cache), m_thumbnails(thumbnails), m_size(size) {
  m_shadow = static_cast<RectNode*>(addChild(std::make_unique<RectNode>()));
  m_shadow->setVisible(false);
  m_checkerClip = addChild(std::make_unique<Node>());
  m_checkerClip->setClipChildren(true);
  m_checkerClip->setVisible(false);
  m_checkerClip->setHitTestVisible(false);
  m_checkerboard = static_cast<ImageNode*>(m_checkerClip->addChild(std::make_unique<ImageNode>()));
  m_checkerboard->setHitTestVisible(false);
  m_image = static_cast<ImageNode*>(addChild(std::make_unique<ImageNode>()));
  m_image->setFitMode(ImageFitMode::Contain);
  for (const auto& [badge, glyph, name] :
       {std::tuple{&m_linkEmblem, &m_linkGlyph, "arrow-up-right"},
        std::tuple{&m_readOnlyEmblem, &m_readOnlyGlyph, "lock"}}) {
    addChild(
        ui::row(
            {.out = badge,
             .align = FlexAlign::Center,
             .justify = FlexJustify::Center,
             .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
             .radius = 12.0F,
             .border = colorSpecFromRole(ColorRole::OutlineVariant),
             .visible = false,
             .participatesInLayout = false},
            ui::glyph(
                {.out = glyph, .glyph = name, .glyphSize = 10.0F, .color = colorSpecFromRole(ColorRole::OnSurface)}
            )
        )
    );
  }
  setHitTestVisible(false);
}
luciole::FileIcon::~FileIcon() {
  m_lifetime.reset();
  m_texture.reset();
}
void luciole::FileIcon::bind(const FileIconSource& source, ColorSpec foreground) {
  setEmblems(false, false);
  if (!m_thumbnailSource && source == m_source && foreground == m_foreground) {
    return;
  }
  m_thumbnailSource.reset();
  m_thumbnail.reset();
  m_thumbnailPixels = 0;
  m_metadataPending = false;
  m_newItem = m_newItem || source != m_source;
  m_source = source;
  m_sourceHandle.reset();
  m_foreground = foreground;
  markLayoutDirty();
}
void luciole::FileIcon::bindFile(const DirectoryEntry& entry, ColorSpec foreground, bool refreshing) {
  const bool sameEntry = m_thumbnailSource
      && entry.id == m_thumbnailSource->id
      && entry.location() == m_thumbnailSource->location()
      && entry.type == m_thumbnailSource->type
      && entry.symlink == m_thumbnailSource->symlink
      && entry.linksToDirectory == m_thumbnailSource->linksToDirectory;
  const bool pending = entry.metadataPending || refreshing;
  const bool pendingChanged = std::exchange(m_metadataPending, pending) != pending;
  // A catalogue rescan temporarily loses facts, not the identity of the bound row. Keep its last artwork, but
  // wait for fresh facts before requesting a thumbnail again.
  if (entry.metadataPending && sameEntry && !m_thumbnailSource->metadataPending && !m_thumbnailSource->metadataFailed) {
    if (pendingChanged || foreground != m_foreground) {
      m_foreground = foreground;
      markLayoutDirty();
    }
    return;
  }
  const bool changed = !sameEntry
      || entry.metadataPending != m_thumbnailSource->metadataPending
      || entry.metadataFailed != m_thumbnailSource->metadataFailed
      || entry.etag() != m_thumbnailSource->etag()
      || entry.size != m_thumbnailSource->size
      || entry.modifiedSeconds != m_thumbnailSource->modifiedSeconds
      || entry.contentRevision != m_thumbnailSource->contentRevision
      || entry.identity() != m_thumbnailSource->identity()
      || entry.contentType != m_thumbnailSource->contentType;
  const bool sameHandle = entry.icon && entry.icon == m_sourceHandle;
  if (!changed && !pendingChanged && (sameHandle || iconSource(entry.icon) == m_source) && foreground == m_foreground) {
    return;
  }
  if (changed) {
    m_thumbnail.reset();
    m_thumbnailPixels = 0;
    m_newItem = m_newItem || !sameEntry;
    m_thumbnailSource = entry;
  }
  if (!sameHandle) {
    m_source = iconSource(entry.icon);
  }
  m_sourceHandle = entry.icon;
  m_foreground = foreground;
  markLayoutDirty();
}
void luciole::FileIcon::setEmblems(bool link, bool readOnly) {
  if (m_linkEmblem->visible() != link || m_readOnlyEmblem->visible() != readOnly) {
    m_linkEmblem->setVisible(link);
    m_readOnlyEmblem->setVisible(readOnly);
    markLayoutDirty();
  }
}
void luciole::FileIcon::setCheckerboard(bool enabled) {
  if (m_checkerboardEnabled != enabled) {
    m_checkerboardEnabled = enabled;
    m_requestedPixels.reset(); // Re-run updateArtwork so the backdrop follows the setting.
    markLayoutDirty();
  }
}
void luciole::FileIcon::setThumbnailVisible(bool visible) {
  if (m_thumbnailVisible != visible) {
    m_thumbnailVisible = visible;
    if (!visible) {
      clearArtwork();
      m_asset.reset();
      m_thumbnail.reset();
    }
    markLayoutDirty();
  }
}
void luciole::FileIcon::releaseFile(Renderer&) {
  setEmblems(false, false);
  const bool changed = m_prepared || m_thumbnailSource || m_thumbnail || m_asset || !m_texture.empty();
  m_prepared.reset();
  m_thumbnailSource.reset();
  m_thumbnail.reset();
  m_thumbnailPixels = 0;
  m_metadataPending = false;
  m_asset.reset();
  clearArtwork();
  if (changed) {
    markLayoutDirty();
  }
}
void luciole::FileIcon::setIconSize(float size) {
  if (m_size != size) {
    m_size = size;
    markLayoutDirty();
  }
}
void luciole::FileIcon::setPreparedImage(std::shared_ptr<const FileIconImage> image) {
  if (m_prepared != image) {
    m_prepared = std::move(image);
    markLayoutDirty();
  }
}
void luciole::FileIcon::setPreviewHeight(float height) {
  if (m_previewHeight != height) {
    m_previewHeight = height;
    markLayoutDirty();
  }
}
void luciole::FileIcon::clearArtwork() {
  m_pendingTexture.reset();
  m_texture.reset();
  m_requestedPixels.reset();
  m_image->setTextureId({});
  clearCheckerboard();
}

void luciole::FileIcon::clearCheckerboard() {
  m_checkerClip->setVisible(false);
  m_checkerboard->setTextureId({});
  m_checkerTexture.reset();
  m_checkerPixels.reset();
}

SharedTextureCache::Lease luciole::FileIcon::acquireTexture(
    const PreparedTextureRequest& request, const std::shared_ptr<const LoadedImageFile>& pixels
) {
  const std::weak_ptr<int> alive = m_lifetime;
  return m_cache.textures().acquirePrepared(request, pixels, nullptr, [this, alive] {
    if (!alive.expired()) {
      markLayoutDirty();
      m_cache.imageChanged();
    }
  });
}

void luciole::FileIcon::updateArtwork(const std::shared_ptr<const FileIconImage>& asset, bool sameItem) {
  if (!asset || !asset->pixels) {
    if (!sameItem || !asset || asset->ready) {
      clearArtwork();
    } else if (!m_pendingTexture.empty()) {
      m_pendingTexture.reset();
      m_requestedPixels.reset();
    }
    return;
  }

  if (!sameItem || asset->pixels != m_requestedPixels) {
    m_pendingTexture.reset();
    m_requestedCheckerboard =
        m_checkerboardEnabled && asset == m_thumbnail && !asset->symbolic && asset->hasTransparency;

    const PreparedTextureRequest request{
        .source = asset->sourceKey, .revision = asset->revision, .mipmap = m_previewHeight > 0
    };
    const bool retainTexture = sameItem && m_texture.texture().valid();
    const bool samePresentation =
        m_requestedCheckerboard == m_textureCheckerboard && asset->symbolic == m_textureSymbolic;
    if (!retainTexture || !samePresentation || !m_texture.setPreparedImage(request, asset->pixels)) {
      auto lease = acquireTexture(request, asset->pixels);
      if (retainTexture) {
        // Keep the old texture and its backdrop together until the replacement can be drawn.
        m_pendingTexture = std::move(lease);
      } else {
        m_texture = std::move(lease);
        m_textureCheckerboard = m_requestedCheckerboard;
        m_textureSymbolic = asset->symbolic;
      }
    }
    m_requestedPixels = asset->pixels;
  }
}

namespace {
  constexpr int tileSize = 16;
  constexpr int checkerSize = 8 * tileSize;

  struct Checkerboard {
    Color surface;
    Color foreground;
    std::shared_ptr<const LoadedImageFile> pixels;
    std::uint64_t revision = 0;
  };

  const Checkerboard& checkerboard() {
    // All browser cells share one immutable pattern per palette on the UI thread.
    static Checkerboard cached;
    const auto surface = resolveColorSpec(colorSpecFromRole(ColorRole::Surface));
    const auto foreground = resolveColorSpec(colorSpecFromRole(ColorRole::OnSurface));
    if (cached.pixels && surface == cached.surface && foreground == cached.foreground) {
      return cached;
    }

    const auto pixel = [](Color color) {
      const auto byte = [](float value) { return static_cast<std::uint8_t>(std::lround(value * 255.0F)); };
      return std::array{byte(color.r), byte(color.g), byte(color.b), byte(color.a)};
    };
    const std::array colors{pixel(lerpColor(surface, foreground, 0.56F)), pixel(lerpColor(surface, foreground, 0.44F))};
    auto image = std::make_shared<LoadedImageFile>();
    image->width = image->height = checkerSize;
    image->rgba.resize(checkerSize * checkerSize * 4);
    auto out = image->rgba.begin();
    for (int y = 0; y < checkerSize; ++y) {
      for (int x = 0; x < checkerSize; ++x) {
        const auto& color = colors[(x / tileSize + y / tileSize) % 2];
        out = std::ranges::copy(color, out).out;
      }
    }
    cached = {surface, foreground, std::move(image), cached.revision + 1};
    return cached;
  }
} // namespace

void luciole::FileIcon::updateCheckerboard() {
  // Request both uploads in the same frame and keep the active backdrop during a swap.
  if ((m_texture.empty() || !m_textureCheckerboard) && (m_pendingTexture.empty() || !m_requestedCheckerboard)) {
    if (m_checkerPixels) {
      clearCheckerboard();
    }
    return;
  }
  const auto& pattern = checkerboard();
  if (m_checkerPixels != pattern.pixels) {
    const PreparedTextureRequest request{
        .source = "luciole:checkerboard", .revision = std::to_string(pattern.revision)
    };
    if (!m_checkerTexture.setPreparedImage(request, pattern.pixels)) {
      m_checkerTexture = acquireTexture(request, pattern.pixels);
    }
    m_checkerPixels = pattern.pixels;
  }
}

void luciole::FileIcon::layoutCheckerboard(float left, float top, float width, float height, bool visible) {
  if (!visible || width <= 0 || height <= 0) {
    m_checkerClip->setVisible(false);
    return;
  }
  const auto texture = m_checkerTexture.texture();
  m_checkerClip->setVisible(texture.valid());
  m_checkerClip->setPosition(left, top);
  m_checkerClip->setFrameSize(width, height);
  // Clip smaller images from the top left, keeping the tiles square at every aspect ratio.
  const float side = std::max({static_cast<float>(checkerSize), width, height});
  m_checkerboard->setFrameSize(side, side);
  m_checkerboard->setTextureSize(texture.width, texture.height);
  m_checkerboard->setTextureId(texture.id);
}

LayoutSize luciole::FileIcon::doMeasure(Renderer&, const LayoutConstraints&) {
  return {m_size, m_previewHeight > 0 ? m_previewHeight : m_size};
}
void luciole::FileIcon::doLayout(Renderer& renderer) {
  if (!m_thumbnailVisible) {
    clearArtwork();
    return;
  }
  const int pixels = static_cast<int>(std::ceil(m_size * renderer.renderScale()));
  if (m_thumbnails
      && m_thumbnailSource
      && m_thumbnailSource->type == luciole::FileType::Regular
      && !m_thumbnailSource->symlink
      && m_thumbnailSource->modifiedSeconds
      && (pixels != m_thumbnailPixels || !m_thumbnails->touch(m_thumbnail, true))) {
    if (!m_metadataPending) {
      m_thumbnail = m_thumbnails->request(*m_thumbnailSource, pixels);
      m_thumbnailPixels = pixels;
    } else if (auto exact = m_thumbnails->prepared(*m_thumbnailSource, pixels)) {
      // Until fresh facts arrive, reuse the old row's exact texture without starting a decode.
      m_thumbnail = std::move(exact);
      m_thumbnailPixels = pixels;
    } else if (!m_thumbnails->touch(m_thumbnail, true)) {
      m_thumbnail.reset();
    }
    // A live thumbnail of another size stays with its old m_thumbnailPixels, so fresh facts request the new size.
  }
  const bool sameItem = !std::exchange(m_newItem, false);
  const bool waitingForThumbnail = sameItem && m_texture.texture().valid() && m_thumbnail && !m_thumbnail->ready;
  const auto asset = m_prepared && m_prepared->pixels               ? m_prepared
      : m_thumbnail && (m_thumbnail->pixels || waitingForThumbnail) ? m_thumbnail
                                                                    : m_cache.request(m_source, pixels);
  m_asset = asset;
  // While the cell still shows the same item, its current artwork stays up until the replacement can be drawn.
  updateArtwork(asset, sameItem);
  updateCheckerboard();
  const bool checkerReady = m_checkerTexture.empty() || m_checkerTexture.failed() || m_checkerTexture.texture().valid();
  if (m_pendingTexture.failed()) {
    m_pendingTexture.reset();
  } else if (m_pendingTexture.texture().valid() && (!m_requestedCheckerboard || checkerReady)) {
    m_texture = std::move(m_pendingTexture);
    m_textureCheckerboard = m_requestedCheckerboard;
    m_textureSymbolic = asset->symbolic;
  }
  const auto texture = m_texture.texture();
  m_image->setVisible(!m_textureCheckerboard || checkerReady);
  m_image->setTextureId(texture.id);
  m_image->setTextureSize(texture.width, texture.height);
  const bool symbolic = !m_texture.empty() && m_textureSymbolic;
  m_image->setAlphaMaskTint(symbolic);
  m_image->setTint(symbolic ? resolveColorSpec(m_foreground) : Color{1, 1, 1, 1});
  // A preview image is placed at its fitted size so its corners can be rounded; icons keep the full box.
  const bool roundPreview = m_previewHeight > 0 && !symbolic && texture.width > 0 && texture.height > 0;
  float imageWidth = width(), imageHeight = height();
  if (texture.width > 0 && texture.height > 0) {
    const float fit = std::min(width() / texture.width, height() / texture.height);
    imageWidth = texture.width * fit;
    imageHeight = texture.height * fit;
  }
  const float left = (width() - imageWidth) * 0.5F;
  const float bottom = (height() + imageHeight) * 0.5F;
  layoutCheckerboard(left, bottom - imageHeight, imageWidth, imageHeight, texture.valid() && m_textureCheckerboard);
  if (roundPreview) {
    m_image->setPosition(left, bottom - imageHeight);
    m_image->setSize(imageWidth, imageHeight);
  } else {
    m_image->setPosition(0, 0);
    m_image->setSize(width(), height());
  }
  m_image->setRadius(roundPreview ? Style::radiusMd : 0.0F);
  m_image->setBorder(
      roundPreview ? resolveColorSpec(colorSpecFromRole(ColorRole::OutlineVariant)) : Color{},
      roundPreview ? Style::borderWidth : 0.0F
  );
  const bool shadow = roundPreview && Style::popupShadowsEnabled();
  m_shadow->setVisible(shadow);
  if (shadow) {
    const auto offset = shadowDirectionOffset(kPreviewShadow.direction);
    m_shadow->setStyle(surface_shadow::style(kPreviewShadow, 1.0F, {.radius = Radii(Style::radiusMd)}));
    m_shadow->setPosition(left + static_cast<float>(offset.x), bottom - imageHeight + static_cast<float>(offset.y));
    m_shadow->setFrameSize(imageWidth, imageHeight);
  }
  const float badgeSize = std::clamp(m_size * 0.3F, 12.0F, 22.0F);
  m_linkGlyph->setGlyphSize(badgeSize * 0.68F);
  m_readOnlyGlyph->setGlyphSize(badgeSize * 0.64F);
  if (m_linkEmblem->visible()) {
    m_linkEmblem->arrange(renderer, {left, bottom - badgeSize, badgeSize, badgeSize});
  }
  if (m_readOnlyEmblem->visible()) {
    m_readOnlyEmblem->arrange(renderer, {left + imageWidth - badgeSize, bottom - badgeSize, badgeSize, badgeSize});
  }
}
void luciole::FileIcon::doInvalidateGpuResources(Renderer&) {
  m_image->setTextureId({});
  m_checkerClip->setVisible(false);
  markLayoutDirty();
}
