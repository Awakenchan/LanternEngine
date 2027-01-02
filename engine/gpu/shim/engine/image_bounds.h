// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

#ifdef LANTERN_IMAGE_BOUNDS_MUTANTS
namespace BbEngine::ImageBounds {
inline int g_mutant = 0;
}
#define LANTERN_IMAGE_BOUNDS_PICK(n, wrong, right) (::BbEngine::ImageBounds::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_IMAGE_BOUNDS_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ImageBounds {

inline constexpr int kMutants = 11;

struct Extent {
    std::uint32_t width = 1;
    std::uint32_t height = 1;
    std::uint32_t depth = 1;
};

struct Range {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
};

struct Box {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t z = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
};

struct Corners {
    std::int32_t x0 = 0;
    std::int32_t y0 = 0;
    std::int32_t z0 = 0;
    std::int32_t x1 = 0;
    std::int32_t y1 = 0;
    std::int32_t z1 = 0;
};

struct Blit {
    Corners src;
    Corners dst;
};

inline Extent MipExtent(const Extent& base, std::uint32_t mip) {
    const std::uint32_t shift = LANTERN_IMAGE_BOUNDS_PICK(1, 0u, std::min(mip, 31u));
    return {std::max(base.width >> shift, 1u), std::max(base.height >> shift, 1u), std::max(base.depth >> shift, 1u)};
}

inline Range ClampRange(std::uint32_t base, std::uint32_t count, std::uint32_t total) {
    if (total == 0) {
        return {};
    }
    const std::uint32_t first = LANTERN_IMAGE_BOUNDS_PICK(3, base, std::min(base, total - 1));
    const std::uint32_t room = first < total ? total - first : 0;
    const std::uint32_t want = std::max(count, 1u);
    return {first, LANTERN_IMAGE_BOUNDS_PICK(2, want, std::min(want, room))};
}

inline bool Same(const Range& a, const Range& b) {
    return a.base == b.base && a.count == b.count;
}

inline Box ClampBox(const Box& box, const Extent& extent) {
    const auto edge = [](std::int32_t start, std::uint32_t size, std::uint32_t limit, std::int32_t& out_start,
                         std::uint32_t& out_size, bool keep_far, bool keep_negative) {
        const std::int64_t lim = std::int64_t(limit);
        const std::int64_t a = std::clamp<std::int64_t>(start, keep_negative ? INT32_MIN : 0, lim);
        const std::int64_t b = keep_far ? std::int64_t(start) + size
                                        : std::clamp<std::int64_t>(std::int64_t(start) + size, a, lim);
        out_start = std::int32_t(a);
        out_size = std::uint32_t(std::max<std::int64_t>(b - a, 0));
    };
    Box out;
    edge(box.x, box.width, extent.width, out.x, out.width, LANTERN_IMAGE_BOUNDS_PICK(4, true, false),
         LANTERN_IMAGE_BOUNDS_PICK(5, true, false));
    edge(box.y, box.height, extent.height, out.y, out.height, LANTERN_IMAGE_BOUNDS_PICK(4, true, false),
         LANTERN_IMAGE_BOUNDS_PICK(5, true, false));
    edge(box.z, box.depth, extent.depth, out.z, out.depth, LANTERN_IMAGE_BOUNDS_PICK(8, true, false), false);
    return out;
}

inline bool Same(const Box& a, const Box& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.width == b.width && a.height == b.height && a.depth == b.depth;
}

inline bool Empty(const Box& box) {
    return box.width == 0 || box.height == 0 || box.depth == 0;
}

namespace Detail {
inline bool Window(double a, double b, double limit, double& lo, double& hi) {
    if (b == 0.0) {
        return a >= 0.0 && a <= limit;
    }
    double t0 = -a / b, t1 = (limit - a) / b;
    if (t0 > t1) {
        std::swap(t0, t1);
    }
    lo = std::max(lo, t0);
    hi = std::min(hi, t1);
    return lo <= hi;
}

inline void Axis(std::int32_t& s0, std::int32_t& s1, std::uint32_t s_limit, std::int32_t& d0, std::int32_t& d1,
                 std::uint32_t d_limit, bool scale, bool clamp_dst) {
    if (!scale) {
        s0 = std::clamp<std::int32_t>(s0, 0, std::int32_t(s_limit));
        s1 = std::clamp<std::int32_t>(s1, 0, std::int32_t(s_limit));
        if (clamp_dst) {
            d0 = std::clamp<std::int32_t>(d0, 0, std::int32_t(d_limit));
            d1 = std::clamp<std::int32_t>(d1, 0, std::int32_t(d_limit));
        }
        return;
    }
    const double sa = s0, sb = double(s1) - s0, da = d0, db = double(d1) - d0;
    double lo = 0.0, hi = 1.0;
    bool inside = Window(sa, sb, double(s_limit), lo, hi);
    if (inside && clamp_dst) {
        inside = Window(da, db, double(d_limit), lo, hi);
    }
    if (!inside) {
        s1 = s0 = std::clamp<std::int32_t>(s0, 0, std::int32_t(s_limit));
        d1 = d0 = std::clamp<std::int32_t>(d0, 0, std::int32_t(d_limit));
        return;
    }
    if (lo == 0.0 && hi == 1.0) {
        return;
    }
    s0 = std::int32_t(std::lround(sa + lo * sb));
    s1 = std::int32_t(std::lround(sa + hi * sb));
    d0 = std::int32_t(std::lround(da + lo * db));
    d1 = std::int32_t(std::lround(da + hi * db));
}
}

inline Blit ClampBlit(const Blit& blit, const Extent& src, const Extent& dst) {
    Blit out = blit;
    const bool scale = LANTERN_IMAGE_BOUNDS_PICK(6, false, true);
    const bool clamp_dst = LANTERN_IMAGE_BOUNDS_PICK(7, false, true);
    Detail::Axis(out.src.x0, out.src.x1, src.width, out.dst.x0, out.dst.x1, dst.width, scale, clamp_dst);
    Detail::Axis(out.src.y0, out.src.y1, src.height, out.dst.y0, out.dst.y1, dst.height, scale, clamp_dst);
    Detail::Axis(out.src.z0, out.src.z1, LANTERN_IMAGE_BOUNDS_PICK(9, 1u << 30, src.depth), out.dst.z0, out.dst.z1,
                 dst.depth, scale, clamp_dst);
    return out;
}

inline bool Same(const Corners& a, const Corners& b) {
    return a.x0 == b.x0 && a.y0 == b.y0 && a.z0 == b.z0 && a.x1 == b.x1 && a.y1 == b.y1 && a.z1 == b.z1;
}

inline bool Same(const Blit& a, const Blit& b) {
    return Same(a.src, b.src) && Same(a.dst, b.dst);
}

inline bool Empty(const Blit& blit) {
    return blit.src.x0 == blit.src.x1 || blit.src.y0 == blit.src.y1 || blit.src.z0 == blit.src.z1 ||
           blit.dst.x0 == blit.dst.x1 || blit.dst.y0 == blit.dst.y1 || blit.dst.z0 == blit.dst.z1;
}

inline Extent ClampCopyExtent(const Extent& want, const Box& src_at, const Extent& src_mip, const Box& dst_at,
                              const Extent& dst_mip, bool same_units) {
    const auto room = [](std::int32_t offset, std::uint32_t size) {
        return offset < 0 ? 0u : (std::uint32_t(offset) >= size ? 0u : size - std::uint32_t(offset));
    };
    Extent out{std::min(want.width, room(src_at.x, src_mip.width)), std::min(want.height, room(src_at.y, src_mip.height)),
               std::min(want.depth, room(src_at.z, src_mip.depth))};
    if (LANTERN_IMAGE_BOUNDS_PICK(10, false, same_units)) {
        out.width = std::min(out.width, room(dst_at.x, dst_mip.width));
        out.height = std::min(out.height, room(dst_at.y, dst_mip.height));
        out.depth = std::min(out.depth, room(dst_at.z, dst_mip.depth));
    }
    return out;
}

inline bool Same(const Extent& a, const Extent& b) {
    return a.width == b.width && a.height == b.height && a.depth == b.depth;
}

inline Extent AreaOf(const Extent& asked, const Extent& attachment) {
    return {LANTERN_IMAGE_BOUNDS_PICK(11, asked.width, std::min(asked.width, attachment.width)),
            LANTERN_IMAGE_BOUNDS_PICK(11, asked.height, std::min(asked.height, attachment.height)), 1};
}

enum class Site : std::uint32_t {
    View,
    Upload,
    Download,
    UiDepthBlit,
    UiColorBlit,
    SceneProxyBlit,
    ImageCopy,
    Resolve,
    RenderArea,
    Count,
};

inline const char* SiteName(Site site) {
    switch (site) {
    case Site::View:
        return "image view";
    case Site::Upload:
        return "buffer-to-image copy";
    case Site::Download:
        return "image-to-buffer copy";
    case Site::UiDepthBlit:
        return "UI depth blit (PrepareUiDepth)";
    case Site::UiColorBlit:
        return "UI background blit (RunUiOnly)";
    case Site::SceneProxyBlit:
        return "scene proxy blit";
    case Site::ImageCopy:
        return "image-to-image copy";
    case Site::Resolve:
        return "image resolve";
    case Site::RenderArea:
        return "render area";
    default:
        return "?";
    }
}

inline constexpr std::uint32_t kReportsPerSite = 8;

struct Counters {
    std::atomic<std::uint64_t> clamped[std::size_t(Site::Count)]{};

    bool ShouldReport(Site site) {
        return clamped[std::size_t(site)].fetch_add(1, std::memory_order_relaxed) < kReportsPerSite;
    }
    std::uint64_t Clamped(Site site) const {
        return clamped[std::size_t(site)].load(std::memory_order_relaxed);
    }
};

inline Counters& Get() {
    static Counters counters;
    return counters;
}

}
