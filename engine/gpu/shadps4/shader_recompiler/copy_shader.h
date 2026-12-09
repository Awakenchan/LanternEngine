// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include "shader_recompiler/info.h"

namespace Shader {

inline bool CopyShaderBuffers(const Info& info, std::array<const BufferResource*, 3>& out) {
    size_t count = 0;
    for (const auto& buffer : info.buffers) {
        if (buffer.IsSpecial()) {
            continue;
        }
        if (count == out.size()) {
            return false;
        }
        out[count++] = &buffer;
    }
    return count == out.size();
}

}
