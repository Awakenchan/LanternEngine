// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdio>

#include "engine/image_bounds.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

inline bool BoundBlit(vk::ImageBlit& region, const vk::Extent3D& src, const vk::Extent3D& dst,
                      BbEngine::ImageBounds::Site site) {
    namespace Bounds = BbEngine::ImageBounds;
    const auto corners = [](const auto& o) {
        return Bounds::Corners{o[0].x, o[0].y, o[0].z, o[1].x, o[1].y, o[1].z};
    };
    const Bounds::Blit asked{corners(region.srcOffsets), corners(region.dstOffsets)};
    const Bounds::Blit fitted = Bounds::ClampBlit(
        asked, Bounds::MipExtent({src.width, src.height, src.depth}, region.srcSubresource.mipLevel),
        Bounds::MipExtent({dst.width, dst.height, dst.depth}, region.dstSubresource.mipLevel));
    if (Bounds::Same(asked, fitted)) {
        return true;
    }
    if (Bounds::Get().ShouldReport(site)) {
        std::printf("Bounds: %s from %d,%d-%d,%d of %ux%u into %d,%d-%d,%d of %ux%u; clamped to %d,%d-%d,%d into "
                    "%d,%d-%d,%d\n",
                    Bounds::SiteName(site), asked.src.x0, asked.src.y0, asked.src.x1, asked.src.y1, src.width,
                    src.height, asked.dst.x0, asked.dst.y0, asked.dst.x1, asked.dst.y1, dst.width, dst.height,
                    fitted.src.x0, fitted.src.y0, fitted.src.x1, fitted.src.y1, fitted.dst.x0, fitted.dst.y0,
                    fitted.dst.x1, fitted.dst.y1);
        std::fflush(stdout);
    }
    region.srcOffsets = std::array{vk::Offset3D{fitted.src.x0, fitted.src.y0, fitted.src.z0},
                                   vk::Offset3D{fitted.src.x1, fitted.src.y1, fitted.src.z1}};
    region.dstOffsets = std::array{vk::Offset3D{fitted.dst.x0, fitted.dst.y0, fitted.dst.z0},
                                   vk::Offset3D{fitted.dst.x1, fitted.dst.y1, fitted.dst.z1}};
    return !Bounds::Empty(fitted);
}

}
