// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <optional>
#include <string>

namespace start {

inline bool RtReflectionPassAtStart(const std::optional<std::string>& reflections,
                                    const std::optional<std::string>& ray_tracing,
                                    const std::optional<std::string>& path_tracing,
                                    const std::optional<std::string>& env_reflections,
                                    const std::optional<std::string>& env_path_tracing) {
    const auto on = [](const std::optional<std::string>& value, bool fallback) {
        return value ? std::atoi(value->c_str()) != 0 : fallback;
    };
    const bool reflections_on = env_reflections && !env_reflections->empty() ? (*env_reflections)[0] != '0'
                                                                             : on(reflections, true);
    const bool path_on = on(path_tracing, false) && !(env_path_tracing && *env_path_tracing == "0");
    return reflections_on && (on(ray_tracing, false) || path_on);
}

}
