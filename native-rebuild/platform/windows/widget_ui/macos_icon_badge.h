#pragma once
#include "platform/windows/widget_ui/widget_canvas.h"
#include <algorithm>
#include <cmath>
#include <memory>

namespace lume::platform::windows::macos_icon {

enum class Shape {
    Irregular,   // Windows cutout / circle / triangle / small icon -> wrap in Sequoia white squircle tile
    FullRounded, // Already a full rounded-square / squircle (e.g. FakeM, WeChat) -> keep cleanly
    FullSharp    // Full-bleed sharp 90-degree square -> clip smoothly to macOS squircle corners
};

inline unsigned AlphaAt(const WidgetBitmap& bitmap, float fx, float fy) noexcept {
    if (!bitmap.width || !bitmap.height || bitmap.pixels.size() < static_cast<std::size_t>(bitmap.width) * bitmap.height)
        return 0;
    const unsigned x = std::min(bitmap.width - 1, static_cast<unsigned>(std::clamp(fx, 0.f, 1.f) * (bitmap.width - 1)));
    const unsigned y = std::min(bitmap.height - 1, static_cast<unsigned>(std::clamp(fy, 0.f, 1.f) * (bitmap.height - 1)));
    return (bitmap.pixels[static_cast<std::size_t>(y) * bitmap.width + x] >> 24) & 255u;
}

inline Shape Classify(const WidgetBitmap& bitmap) noexcept {
    if (bitmap.width < 8 || bitmap.height < 8 ||
        bitmap.pixels.size() < static_cast<std::size_t>(bitmap.width) * bitmap.height)
        return Shape::Irregular;

    // Sample the four inner squircle corner points (at 16% inset from each edge).
    // A circle of diameter <= 98% misses these points (dist 0.48 > 0.49? 0.34*sqrt(2)=0.481),
    // whereas a full macOS squircle tile (pad ~6%, radius ~22%) solidly covers all four.
    constexpr float corner = 0.16f;
    const bool cornersFilled =
        AlphaAt(bitmap, corner, corner) >= 180 &&
        AlphaAt(bitmap, 1.f - corner, corner) >= 180 &&
        AlphaAt(bitmap, corner, 1.f - corner) >= 180 &&
        AlphaAt(bitmap, 1.f - corner, 1.f - corner) >= 180;
    if (!cornersFilled) return Shape::Irregular;

    // Verify high opaque coverage across an 8x8 interior grid ([14%, 86%]).
    unsigned opaque = 0;
    constexpr unsigned grid = 8;
    for (unsigned gy = 0; gy < grid; ++gy) {
        const float fy = 0.14f + 0.72f * (static_cast<float>(gy) + 0.5f) / static_cast<float>(grid);
        for (unsigned gx = 0; gx < grid; ++gx) {
            const float fx = 0.14f + 0.72f * (static_cast<float>(gx) + 0.5f) / static_cast<float>(grid);
            if (AlphaAt(bitmap, fx, fy) >= 180) ++opaque;
        }
    }
    if (opaque * 100 < grid * grid * 84) return Shape::Irregular;

    // Distinguish sharp 90-degree square icons from already-rounded macOS squircles.
    constexpr float tip = 0.03f;
    const bool sharpCorners =
        AlphaAt(bitmap, tip, tip) >= 200 &&
        AlphaAt(bitmap, 1.f - tip, tip) >= 200 &&
        AlphaAt(bitmap, tip, 1.f - tip) >= 200 &&
        AlphaAt(bitmap, 1.f - tip, 1.f - tip) >= 200;
    return sharpCorners ? Shape::FullSharp : Shape::FullRounded;
}

// Draws an app icon in macOS Sequoia squircle style:
// - Full squircle icons keep their native artwork cleanly (no double-boxing).
// - Full sharp-cornered square icons are clipped to smooth macOS squircle corners.
// - Irregular Windows icons (circles, cutouts, glyphs) receive a crisp luminous white
//   Sequoia squircle backing tile with subtle vertical sheen, border and soft drop shadow.
inline bool DrawIcon(WidgetCanvas& canvas, const std::shared_ptr<const WidgetBitmap>& bitmap,
                     WidgetRect r, float opacity = 1.f, bool subtle = false) {
    if (!bitmap || r.width <= 0.f || r.height <= 0.f) return false;
    const Shape shape = Classify(*bitmap);

    if (shape == Shape::FullRounded) {
        return canvas.ImageBitmap(bitmap, r, opacity);
    }

    if (shape == Shape::FullSharp) {
        const float pad = subtle ? 0.f : std::min(r.width, r.height) * 0.045f;
        const WidgetRect tile{r.x + pad, r.y + pad, r.width - pad * 2.f, r.height - pad * 2.f};
        const float tileRadius = std::min(tile.width, tile.height) * 0.225f;
        if (!subtle && tile.width >= 24.f) {
            canvas.Rounded({tile.x, tile.y + tile.height * 0.035f, tile.width, tile.height},
                tileRadius, 0x000000, 0.20f * opacity);
        }
        const bool drawn = canvas.ImageBitmap(bitmap, tile, opacity, tileRadius);
        if (drawn && tile.width >= 20.f) {
            canvas.OutlineRounded({tile.x + 0.5f, tile.y + 0.5f, tile.width - 1.f, tile.height - 1.f},
                std::max(1.f, tileRadius - 0.5f), 0xffffff, 0.9f, 0.22f * opacity);
        }
        return drawn;
    }

    // Irregular Windows icon -> classic macOS Sequoia luminous white squircle tile.
    const float pad = subtle ? 0.f : std::min(r.width, r.height) * 0.045f;
    const WidgetRect tile{r.x + pad, r.y + pad, r.width - pad * 2.f, r.height - pad * 2.f};
    const float tileRadius = std::min(tile.width, tile.height) * 0.225f;

    if (!subtle && tile.width >= 22.f) {
        canvas.Rounded({tile.x, tile.y + tile.height * 0.038f, tile.width, tile.height},
            tileRadius, 0x000000, 0.22f * opacity);
    }
    canvas.Rounded(tile, tileRadius, 0xF8F9FB, 0.97f * opacity);
    if (tile.width >= 22.f) {
        canvas.VerticalShade(tile, tileRadius, {0.0f, 0.01f, 0.025f, 0.055f, 0.085f});
        canvas.OutlineRounded({tile.x + 0.5f, tile.y + 0.5f, tile.width - 1.f, tile.height - 1.f},
            std::max(1.f, tileRadius - 0.5f), 0xffffff, 1.0f, 0.85f * opacity);
        canvas.OutlineRounded(tile, tileRadius, 0x000000, 0.75f, 0.10f * opacity);
    } else {
        canvas.OutlineRounded(tile, tileRadius, 0x000000, 0.6f, 0.08f * opacity);
    }

    const float inset = tile.width * (subtle ? 0.12f : 0.145f);
    const WidgetRect inner{tile.x + inset, tile.y + inset,
        tile.width - inset * 2.f, tile.height - inset * 2.f};
    return canvas.ImageBitmap(bitmap, inner, opacity);
}

}  // namespace lume::platform::windows::macos_icon
