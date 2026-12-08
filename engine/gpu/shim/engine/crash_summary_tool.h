// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "crash_summary.h"
#include <string>
#include <string_view>

namespace BbEngine::CrashSummaryTool {
struct Request {
    std::string log;
    std::string out;
    int code = 0;
    CrashSummary::Context context;
};

[[nodiscard]] bool ReadContext(std::string_view text, Request& request);
int Run(const std::string& context_path);
}
