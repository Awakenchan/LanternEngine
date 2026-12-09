// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "gpu/shim/engine/gx_texture_bind.h"

namespace {
namespace B = BbEngine::GxTextureBind;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_GX_TEXTURE_BIND_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

B::Now ServedNow() {
    B::Now now;
    now.key_same = true;
    now.state = B::State::Served;
    now.registered = true;
    now.same_backing = true;
    now.same_layout = true;
    now.up_to_date = true;
    return now;
}

B::Settle AdmittedSettle() {
    B::Settle s;
    s.exact = true;
    s.own_view = true;
    s.settled = true;
    s.held = true;
    return s;
}

void TestSlotsAndKeys() {
    Expect(B::SlotOf(u64(1) << 63) != B::SlotOf(0), "the slot comes from the hash's high bits");
    Expect(B::SlotOf(0xabc) == B::SlotOf(0), "the hash's low bits do not pick the slot");
    Expect(B::SlotOf(~u64(0)) < B::kSlots, "slots stay inside the table");
    B::Object object;
    object.sharp = {0x1000, 2, 3, 4};
    object.view_flags = B::ViewFlags(false, true);
    Expect(B::SameKey(object, {0x1000, 2, 3, 4}, B::ViewFlags(false, true)), "the same T# and view flags match");
    Expect(!B::SameKey(object, {0x2000, 2, 3, 4}, B::ViewFlags(false, true)), "another address does not match");
    Expect(!B::SameKey(object, {0x1000, 2, 3, 5}, B::ViewFlags(false, true)), "another last word does not match");
    Expect(!B::SameKey(object, {0x1000, 2, 3, 4}, B::ViewFlags(true, true)), "another depth flag does not match");
    Expect(!B::SameKey(object, {0x1000, 2, 3, 4}, B::ViewFlags(false, false)), "another array flag does not match");
    Expect(B::NullBinding(0, false), "address 0 is a null binding");
    Expect(B::NullBinding(0x1000, true), "an invalid format is a null binding");
    Expect(!B::NullBinding(0x1000, false), "a valid T# is not null");
}

void TestStage() {
    B::StageFacts facts{.images = 3, .sharps_known = true, .revalidation = true};
    Expect(B::StageEligible(facts), "a plain stage is eligible");
    auto with = facts;
    with.images = 0;
    Expect(!B::StageEligible(with), "a stage without images is not");
    with = facts;
    with.images = B::kMaxImages + 1;
    Expect(!B::StageEligible(with), "a stage over the image limit is not");
    with = facts;
    with.images = B::kMaxImages;
    Expect(B::StageEligible(with), "a stage at the image limit is");
    with = facts;
    with.any_written = true;
    Expect(!B::StageEligible(with), "a stage writing an image is not");
    with = facts;
    with.any_mip_override = true;
    Expect(!B::StageEligible(with), "a stage with a mip override is not");
    with = facts;
    with.sharps_known = false;
    Expect(!B::StageEligible(with), "a stage without its sharps is not");
    with = facts;
    with.on_helper = true;
    Expect(!B::StageEligible(with), "the bind helper does not bind from objects");
    with = facts;
    with.capture = true;
    Expect(!B::StageEligible(with), "a frame capture does not bind from objects");
    with = facts;
    with.revalidation = false;
    Expect(!B::StageEligible(with), "without exact-match revalidation objects are not used");
}

void TestPrefetch() {
    Expect(B::PrefetchObjects(B::On), "mode 1 warms the objects, not the texture set the old path reads");
    Expect(!B::PrefetchObjects(B::Compare), "mode 2 binds the old way too, so it warms the texture set");
    Expect(!B::PrefetchObjects(B::Off), "a stage the objects do not take warms the texture set");
}

void TestJudge() {
    Expect(B::Judge(ServedNow()) == B::Served, "a valid object serves");
    auto now = ServedNow();
    now.key_same = false;
    Expect(B::Judge(now) == B::NoObject, "another key is no object");
    now = ServedNow();
    now.state = B::State::Empty;
    Expect(B::Judge(now) == B::NoObject, "an empty slot is no object");
    now = ServedNow();
    now.state = B::State::Refused;
    now.registered = false;
    Expect(B::Judge(now) == B::Refused, "a refused object does not serve");
    now = ServedNow();
    now.registered = false;
    Expect(B::Judge(now) == B::Gone, "an unregistered image does not serve");
    const struct {
        bool B::Now::*field;
        bool value;
        B::Miss miss;
        const char* what;
    } cases[] = {
        {&B::Now::same_backing, false, B::Moved, "another backing"},
        {&B::Now::same_layout, false, B::Layout, "a changed layout state"},
        {&B::Now::up_to_date, false, B::Stale, "an image not up to date"},
        {&B::Now::target, true, B::Target, "a render target"},
        {&B::Now::force_general, true, B::General, "a forced general layout"},
        {&B::Now::rebind, true, B::Rebind, "a pending rebind"},
        {&B::Now::proxy, true, B::Proxy, "a scene proxy"},
        {&B::Now::depth, true, B::Depth, "a depth association"},
        {&B::Now::redirected, true, B::Redirect, "an upscaler redirect"},
    };
    for (const auto& c : cases) {
        now = ServedNow();
        now.*c.field = c.value;
        Expect(B::Judge(now) == c.miss, c.what);
    }
}

void TestUnchanged() {
    B::Object object;
    object.state = B::State::Served;
    object.image_uid = 7;
    int backing = 0, other = 0;
    object.backing = &backing;
    object.layout_version = 3;
    Expect(B::Unchanged(object, 7, &backing, 3), "the same image, backing and version are unchanged");
    Expect(!B::Unchanged(object, 8, &backing, 3), "another uid changed");
    Expect(!B::Unchanged(object, 7, &other, 3), "another backing changed");
    Expect(!B::Unchanged(object, 7, &backing, 4), "another layout version changed");
    object.state = B::State::Empty;
    Expect(!B::Unchanged(object, 7, &backing, 3), "an empty slot is never unchanged");
}

void TestAdmit() {
    Expect(B::Admit(AdmittedSettle()) == B::Admitted, "a settled exact held image is admitted");
    const struct {
        bool B::Settle::*field;
        bool value;
        B::Refusal refusal;
        const char* what;
    } cases[] = {
        {&B::Settle::null, true, B::NullImage, "a null image"},
        {&B::Settle::exact, false, B::NotExact, "a lookup that was not exact"},
        {&B::Settle::storage, true, B::Storage, "a storage binding"},
        {&B::Settle::target, true, B::TargetUse, "a render target"},
        {&B::Settle::force_general, true, B::TargetUse, "a forced general layout"},
        {&B::Settle::proxy, true, B::ProxyRead, "a scene proxy"},
        {&B::Settle::ui, true, B::UiReplaced, "a 4K menus image"},
        {&B::Settle::depth_redirect, true, B::DepthRedirect, "a depth redirect"},
        {&B::Settle::own_view, false, B::Redirected, "a view other than the image's own"},
        {&B::Settle::redirected, true, B::Redirected, "an upscaler redirect"},
        {&B::Settle::settled, false, B::NotSettled, "a layout not settled"},
        {&B::Settle::held, false, B::NotHeld, "an image its GX texture does not hold"},
    };
    for (const auto& c : cases) {
        auto s = AdmittedSettle();
        s.*c.field = c.value;
        Expect(B::Admit(s) == c.refusal, c.what);
    }
}

void TestStateMoved() {
    Expect(!B::StateMoved(4, 4, 0, 0, true), "a settled read changes nothing");
    Expect(B::StateMoved(4, 5, 0, 0, true), "a barrier is a change");
    Expect(B::StateMoved(4, 4, 0, 6, true), "per-mip states made is a change");
    Expect(B::StateMoved(4, 4, 6, 0, true), "per-mip states cleared is a change");
    Expect(B::StateMoved(4, 4, 6, 6, false), "another last state is a change");
}

void TestCompare() {
    Expect(B::SameBinding({11, 5}, {11, 5}, false), "the same view and layout agree");
    Expect(!B::SameBinding({11, 5}, {12, 5}, false), "another view differs");
    Expect(!B::SameBinding({11, 5}, {11, 1}, false), "another layout differs");
    Expect(!B::SameBinding({11, 5}, {11, 5}, true), "a layout state the old path moved differs");
}

void TestReport() {
    B::Tally t;
    Expect(!B::Suspect(t, B::On), "no stages is not suspect");
    t.stages = 10;
    Expect(B::Suspect(t, B::On), "stages without one served are suspect");
    t.served = 4;
    Expect(!B::Suspect(t, B::On), "served stages in mode 1 are fine");
    Expect(B::Suspect(t, B::Compare), "served but never checked in mode 2 is suspect");
    t.checked = 4;
    Expect(!B::Suspect(t, B::Compare), "checked with no difference is fine");
    t.differ = 4;
    Expect(B::Suspect(t, B::Compare), "every check differing is suspect");
    B::Tally later = t;
    later.stages = 30;
    later.misses[B::Layout] = 2;
    const B::Tally window = B::Since(later, t);
    Expect(window.stages == 20 && window.misses[B::Layout] == 2 && window.served == 0, "a window subtracts the shown counts");
    char line[1024];
    B::Format(line, sizeof(line), t, B::Compare, 2);
    Expect(std::strstr(line, "stages 4 covered of 10") != nullptr, "the line gives covered of total");
    Expect(std::strstr(line, "old path for 6 missed stages") != nullptr, "the line counts the stages the old path bound");
    Expect(std::strstr(line, "INSTRUMENT SUSPECT") != nullptr, "the line carries the suspect mark");
}

int RunSuite() {
    g_failed = 0;
    TestSlotsAndKeys();
    TestStage();
    TestPrefetch();
    TestJudge();
    TestUnchanged();
    TestAdmit();
    TestStateMoved();
    TestCompare();
    TestReport();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_TEXTURE_BIND_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= B::kMutants; ++m) {
        B::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("gx-texture-bind mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("gx-texture-bind mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("gx-texture-bind mutants: all %d caught\n", B::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx-texture-bind: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("gx-texture-bind: all tests passed\n");
    return 0;
#endif
}
