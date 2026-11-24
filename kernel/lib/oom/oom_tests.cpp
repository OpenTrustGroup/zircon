// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <lib/unittest/unittest.h>

#include "oom_priv.h"

namespace {

constexpr size_t kMB = 1024 * 1024;
constexpr size_t kRedline = 50 * kMB;
constexpr size_t kDebounce = 1 * kMB;

// A system the tests drive by hand: the free level a re-read finds, what an
// eviction frees, and what the free level becomes while the eviction runs,
// standing for another eviction in flight that the OOM thread waited for.
struct FakeSystem {
    size_t free_bytes = 0;
    size_t evict_frees = 0;
    // If nonzero, the free level once the eviction returns.
    size_t free_after_evict = 0;
    int evicts = 0;
    int kills = 0;
    size_t last_kill_bytes = 0;
    // Set once the thread would wait after a kill. The tests stand for the
    // thread: they run no further check while it waits, as the thread does
    // not until free memory comes back.
    bool waiting = false;
    size_t wait_lower_bytes = 0;
    size_t wait_upper_bytes = 0;

    OomOps ops() {
        OomOps ops = {};
        ops.evict = [](void* ctx, size_t, size_t) -> size_t {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->evicts++;
            sys->free_bytes += sys->evict_frees;
            if (sys->free_after_evict != 0) {
                sys->free_bytes = sys->free_after_evict;
            }
            return sys->evict_frees;
        };
        ops.free_bytes = [](void* ctx) -> size_t {
            return static_cast<FakeSystem*>(ctx)->free_bytes;
        };
        ops.kill = [](void* ctx, size_t shortfall_bytes) {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->kills++;
            sys->last_kill_bytes = shortfall_bytes;
        };
        ops.wait_after_kill = [](void* ctx, size_t lower_bytes, size_t upper_bytes) {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->waiting = true;
            sys->wait_lower_bytes = lower_bytes;
            sys->wait_upper_bytes = upper_bytes;
        };
        ops.ctx = this;
        return ops;
    }

    // Runs one check against the current free level.
    void step(OomState* state, bool simulated = false) {
        oom_step(state, free_bytes, kRedline, kDebounce, simulated, ops());
    }
};

// A free level at or above the redline neither evicts nor kills.
bool above_redline_does_nothing() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(0, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    EXPECT_EQ(1, state.loops_above_redline, "");
    END_TEST;
}

// Eviction that frees the whole shortfall stands in for the kill.
bool eviction_answers_shortfall() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline - 4 * kMB;
    sys.evict_frees = 4 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    EXPECT_EQ(1, state.eviction_only_loops, "");
    END_TEST;
}

// Eviction that leaves part of the shortfall kills, passing what is missing.
bool partial_eviction_kills_for_the_rest() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline - 4 * kMB;
    sys.evict_frees = 1 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(3 * kMB, sys.last_kill_bytes, "");
    END_TEST;
}

// Eviction that keeps answering the shortfall while the free level never stays
// off the redline is given up on, and the next low check kills without evicting.
bool eviction_is_given_up_on() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.evict_frees = 4 * kMB;
    OomState state;
    int checks = 0;
    while (sys.kills == 0 && checks < 10) {
        // The evicted pages are faulted straight back in.
        sys.free_bytes = kRedline - 4 * kMB;
        sys.step(&state);
        checks++;
    }
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(kMaxEvictionOnlyLoops + 1, checks, "");
    EXPECT_EQ(kMaxEvictionOnlyLoops, sys.evicts, "the killing check does not evict");
    END_TEST;
}

// The console's simulated condition kills a fixed 512KB without evicting.
bool simulated_condition_kills_without_evicting() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline;
    sys.evict_frees = 4 * kMB;
    OomState state;
    sys.step(&state, /*simulated=*/true);
    EXPECT_EQ(0, sys.evicts, "");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(512 * 1024u, sys.last_kill_bytes, "");
    END_TEST;
}

// A free level that stays at or above the redline for kRecoveredLoops checks
// lets eviction be tried again after it was given up on.
bool eviction_is_tried_again_after_recovery() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.evict_frees = 4 * kMB;
    OomState state;
    state.eviction_only_loops = kMaxEvictionOnlyLoops;  // Given up on.
    sys.free_bytes = kRedline;
    for (int i = 0; i < kRecoveredLoops - 1; i++) {
        sys.step(&state);
    }
    EXPECT_EQ(kMaxEvictionOnlyLoops, state.eviction_only_loops, "one check short");
    sys.step(&state);
    EXPECT_EQ(0, state.eviction_only_loops, "");
    sys.free_bytes = kRedline - 4 * kMB;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    END_TEST;
}

// A kill is followed by a wait for free memory to come back, so that the next
// check, still low while the killed job's processes die, does not kill another
// job. The thread waits for free memory to go kDebounce above the redline.
bool kill_waits_for_free_memory() {
    BEGIN_TEST;
    FakeSystem sys;
    OomState state;
    state.eviction_only_loops = kMaxEvictionOnlyLoops;  // Kill without evicting.
    // The killed job has not freed its memory yet.
    sys.free_bytes = kRedline - 4 * kMB;
    for (int checks = 0; checks < 3 && !sys.waiting; checks++) {
        sys.step(&state);
    }
    EXPECT_EQ(1, sys.kills, "another job was killed before the first one's memory came back");
    EXPECT_TRUE(sys.waiting, "");
    EXPECT_EQ(kRedline + kDebounce, sys.wait_upper_bytes, "");
    // A further fall ends the wait too, for the next check to kill again.
    EXPECT_EQ(kRedline - 4 * kMB - kDebounce, sys.wait_lower_bytes, "");
    END_TEST;
}

// A low check ends a run of checks off the redline, so eviction that was given
// up on is tried again only after kRecoveredLoops checks off it in a row.
bool low_check_ends_recovery() {
    BEGIN_TEST;
    FakeSystem sys;
    OomState state;
    state.eviction_only_loops = kMaxEvictionOnlyLoops;  // Given up on.
    sys.free_bytes = kRedline;
    for (int i = 0; i < kRecoveredLoops - 1; i++) {
        sys.step(&state);
    }
    // Eviction is given up on, so the low check kills.
    sys.free_bytes = kRedline - 4 * kMB;
    sys.step(&state);
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(0, state.loops_above_redline, "");
    sys.free_bytes = kRedline;
    for (int i = 0; i < kRecoveredLoops - 1; i++) {
        sys.step(&state);
    }
    EXPECT_EQ(kMaxEvictionOnlyLoops, state.eviction_only_loops, "the run was not ended");
    END_TEST;
}

#if WITH_USER_PAGER
// An eviction already in flight frees the shortfall while this check's eviction
// waits behind it, leaving it nothing to evict. The free level is off the
// redline when the eviction returns, so the check must not kill a job.
bool eviction_in_flight_answers_shortfall() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline - 4 * kMB;
    sys.evict_frees = 0;
    sys.free_after_evict = kRedline + 8 * kMB;
    OomState state;
    state.loops_above_redline = 2;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "a job was killed although memory had recovered");
    // Nothing of its own was evicted, so the check does not count towards
    // giving eviction up, and it leaves the count of checks off the redline
    // as it was.
    EXPECT_EQ(0, state.eviction_only_loops, "");
    EXPECT_EQ(2, state.loops_above_redline, "");
    END_TEST;
}

// This check's eviction frees part of the shortfall and one in flight the rest:
// no kill, and the check counts as answered by eviction.
bool eviction_with_one_in_flight_answers_shortfall() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline - 4 * kMB;
    sys.evict_frees = 1 * kMB;
    sys.free_after_evict = kRedline + 1 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(0, sys.kills, "a job was killed although memory had recovered");
    EXPECT_EQ(1, state.eviction_only_loops, "");
    END_TEST;
}

// The same, but the eviction in flight frees only part: the kill is passed what
// is missing now, not the shortfall measured before the wait.
bool eviction_in_flight_leaves_less_to_kill_for() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kRedline - 8 * kMB;
    sys.evict_frees = 0;
    sys.free_after_evict = kRedline - 2 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(2 * kMB, sys.last_kill_bytes, "");
    END_TEST;
}
#endif  // WITH_USER_PAGER

}  // namespace

UNITTEST_START_TESTCASE(oom_tests)
UNITTEST("above_redline_does_nothing", above_redline_does_nothing)
UNITTEST("eviction_answers_shortfall", eviction_answers_shortfall)
UNITTEST("partial_eviction_kills_for_the_rest", partial_eviction_kills_for_the_rest)
UNITTEST("eviction_is_given_up_on", eviction_is_given_up_on)
UNITTEST("simulated_condition_kills_without_evicting", simulated_condition_kills_without_evicting)
UNITTEST("eviction_is_tried_again_after_recovery", eviction_is_tried_again_after_recovery)
UNITTEST("low_check_ends_recovery", low_check_ends_recovery)
UNITTEST("kill_waits_for_free_memory", kill_waits_for_free_memory)
#if WITH_USER_PAGER
UNITTEST("eviction_in_flight_answers_shortfall", eviction_in_flight_answers_shortfall)
UNITTEST("eviction_with_one_in_flight_answers_shortfall",
         eviction_with_one_in_flight_answers_shortfall)
UNITTEST("eviction_in_flight_leaves_less_to_kill_for", eviction_in_flight_leaves_less_to_kill_for)
#endif
UNITTEST_END_TESTCASE(oom_tests, "oom", "OOM thread decisions");
