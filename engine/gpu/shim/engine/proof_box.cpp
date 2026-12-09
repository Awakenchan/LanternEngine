// SPDX-License-Identifier: GPL-3.0-or-later
#include "proof_box.h"
#include "../lantern_steps.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "gx_records.h"
#include "proof_capture.h"

#include <chrono>
#include <cstdio>

namespace BbEngine::ProofBox {
namespace {
struct Owner {
    bool started = false;
    bool active = false;
    Box box;
};

Owner g_owner;

bool Boxed(const Batch::Step& s) {
    return s.mode == Batch::Compare && s.boxed.load(std::memory_order_acquire);
}

bool AnyCompare() {
    if (GxRecords::WholeRequested() == GxWhole::Mode::Compare) return true;
    const int count = Batch::g_count.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        if (Boxed(Batch::g_steps[i])) return true;
    }
    return false;
}

void ListLanes() {
    if (GxRecords::WholeRequested() == GxWhole::Mode::Compare) std::printf(" GX whole (LANTERN_GX_WHOLE=2);");
    const int count = Batch::g_count.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        const Batch::Step& s = Batch::g_steps[i];
        if (Boxed(s)) std::printf(" %.*s;", int(s.name.size()), s.name.data());
    }
}

void ReportSteps(double seconds) {
    const int count = Batch::g_count.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        const Batch::Step& s = Batch::g_steps[i];
        if (!Boxed(s)) continue;
        char line[512];
        const std::size_t used = FormatStep(line, sizeof line, s.name.data(), s.name.size(), s.checked.load(std::memory_order_relaxed),
                                            s.differ.load(std::memory_order_relaxed), seconds,
                                            s.unchecked_why.load(std::memory_order_relaxed));
        std::printf("%.*s\n", int(used), line);
    }
}

void Open(const Box& box) {
    if (box.budget > 0) {
        std::printf("Proof window: opens at the first in-game frame; compares for %.0f s of in-game frames (LANTERN_PROOF_SECONDS), "
                    "loading screens not counted, then every lane below takes its =1 path. Lanes at =2:",
                    box.budget);
    } else {
        std::printf("Proof window: LANTERN_PROOF_SECONDS=0, lanes at =2 compare for the whole session. Lanes at =2:");
    }
    ListLanes();
    std::printf("\n");
    std::fflush(stdout);
}

void Close(const Box& box, i64 now_ns) {
    g_closed.store(true, std::memory_order_relaxed);
    std::printf("Proof window: closed after %.1f s in game (%llu frames, %.1f s since it opened); lanes at =2 take their =1 path from now on\n",
                box.counted, static_cast<unsigned long long>(box.frames), double(now_ns - box.opened_ns) / kNanosecondsPerSecond);
    ReportSteps(box.counted);
    ProofCapture::Finish(box.counted);
    std::fflush(stdout);
}
}

}

namespace BbEngine::ProofCapture {
namespace {
std::unique_ptr<Journal> g_owned;
}

bool Begin(bool compares) {
    if (g_journal) return true;
    auto journal = std::make_unique<Journal>();
    if (!journal->Start(kDefaultCapacity, kDefaultTableBits)) {
        std::printf("Proof capture: no room for %llu MiB; nothing is recorded\n", static_cast<unsigned long long>(kDefaultCapacity >> 20));
        return false;
    }
    g_owned = std::move(journal);
    g_journal = g_owned.get();
    g_on.store(true, std::memory_order_release);
    std::printf("Proof capture: %s every draw's digest are recorded until the proof window closes (LANTERN_PROOF_CAPTURE=1, "
                "LANTERN_PROOF_SECONDS of in-game frames, up to %llu MiB), then written to proof-capture.bin beside the log\n",
                compares ? "the =2 lanes' checks and" : "no lane is at =2;", static_cast<unsigned long long>(kDefaultCapacity >> 20));
    return true;
}

void Finish(double seconds) {
    if (!g_journal || !g_on.exchange(false, std::memory_order_acq_rel)) return;
    char path[1024];
    Lantern::Diagnosis::Path(path, sizeof path, "proof-capture.bin");
    std::FILE* file = std::fopen(path, "wb");
    const bool written = file && g_journal->Write(file, seconds);
    if (file) std::fclose(file);
    const FileHeader& h = g_journal->Header();
    u64 dropped = 0;
    for (u32 k = 1; k < kKinds; ++k) dropped += h.dropped[k];
    std::printf("Proof capture: %s %s, %llu records, %.1f MiB; events seen: index %llu, stage A %llu, whole %llu, dispatch %llu, draw digests %llu; not stored %llu\n",
                written ? "written to" : "could not write", path, static_cast<unsigned long long>(h.records),
                double(g_journal->Used()) / double(1u << 20), static_cast<unsigned long long>(h.seen[u32(Kind::Index)]),
                static_cast<unsigned long long>(h.seen[u32(Kind::StageA)]), static_cast<unsigned long long>(h.seen[u32(Kind::Whole)]),
                static_cast<unsigned long long>(h.seen[u32(Kind::Dispatch)]), static_cast<unsigned long long>(h.seen[u32(Kind::Digest)]),
                static_cast<unsigned long long>(dropped));
}
}

namespace BbEngine::ProofBox {
void Tick(bool in_world) {
    Owner& o = g_owner;
    if (!o.started) {
        if (!in_world) return;
        o.started = true;
        o.active = AnyCompare() || ProofCapture::On();
        o.box.budget = double(Lantern::Switches::Get().proof_seconds);
    }
    if (!o.active) return;
    const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const Event event = Step(o.box, in_world, now_ns);
    if (event == Event::Opened) Open(o.box);
    else if (event == Event::Closed) Close(o.box, now_ns);
}
}
