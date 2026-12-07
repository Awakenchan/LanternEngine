// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/proof_replay.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace PC = BbEngine::ProofCapture;
namespace PR = BbEngine::ProofReplay;

bool Load(const char* path, PC::Capture& capture) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "proof-replay: cannot open %s\n", path);
        return false;
    }
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!PC::Parse(bytes, capture)) {
        std::fprintf(stderr, "proof-replay: %s: %s\n", path, capture.error);
        return false;
    }
    return true;
}
}

int main(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "--digest") == 0) {
        PC::Capture a, b;
        if (!Load(argv[2], a) || !Load(argv[3], b)) return 1;
        const PR::DigestDiff d = PR::CompareDigests(a, b);
        std::fputs(PR::FormatDigests(d).c_str(), stdout);
        return d.differ ? 2 : 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "--digest-list") == 0) {
        PC::Capture capture;
        if (!Load(argv[2], capture)) return 1;
        std::fputs(PR::ListDigests(capture).c_str(), stdout);
        return 0;
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: proof-replay <proof-capture.bin>\n       proof-replay --digest <first.bin> <second.bin>\n"
                             "       proof-replay --digest-list <proof-capture.bin>\n");
        return 1;
    }
    PC::Capture capture;
    if (!Load(argv[1], capture)) return 1;
    const PR::Result result = PR::Replay(capture);
    std::fputs(PR::Format(capture, result).c_str(), stdout);
    for (const PR::Lane& lane : result.lanes) {
        if (lane.differ) return 2;
    }
    return 0;
}
