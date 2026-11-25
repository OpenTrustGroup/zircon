// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <kernel/event.h>
#include <lib/unittest/unittest.h>
#include <platform.h>

#include "oom_priv.h"

namespace {

constexpr size_t kMB = 1024 * 1024;
constexpr OomConfig kConfig = {
    .redline_bytes = 50 * kMB,
    .debounce_bytes = 1 * kMB,
    .eviction_delta_bytes = 10 * kMB,
    .trigger_on_alloc_failure = true,
};

// A system the tests drive by hand. Eviction frees |evict_frees| per call while
// |evictable_bytes| lasts; a kill frees nothing, as a job's memory comes back
// only once its processes have died. The waits record what the thread would
// wait for; while it waits, the tests run no pass, as the thread runs none.
struct FakeSystem {
    size_t free_bytes = 0;
    size_t evict_frees = 0;
    size_t evictable_bytes = SIZE_MAX;
    bool alloc_failure = false;
    // If nonzero, the free level once an eviction returns, standing for
    // another eviction in flight that this one waited behind.
    size_t free_after_evict = 0;

    int evicts = 0;
    int kills = 0;
    size_t last_kill_bytes = 0;

    enum class Wait { kNone, kAfterKill, kForChange };
    Wait waiting = Wait::kNone;
    size_t wait_lower_bytes = 0;
    size_t wait_upper_bytes = 0;

    OomOps ops() {
        OomOps ops = {};
        ops.free_bytes = [](void* ctx) -> size_t {
            return static_cast<FakeSystem*>(ctx)->free_bytes;
        };
        ops.evict = [](void* ctx, size_t) -> size_t {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->evicts++;
            size_t freed = sys->evict_frees < sys->evictable_bytes ? sys->evict_frees
                                                                    : sys->evictable_bytes;
            sys->evictable_bytes -= freed;
            sys->free_bytes += freed;
            if (sys->free_after_evict != 0) {
                sys->free_bytes = sys->free_after_evict;
            }
            return freed;
        };
        ops.take_alloc_failure = [](void* ctx) -> bool {
            auto* sys = static_cast<FakeSystem*>(ctx);
            bool failed = sys->alloc_failure;
            sys->alloc_failure = false;
            return failed;
        };
        ops.kill = [](void* ctx, size_t shortfall_bytes) {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->kills++;
            sys->last_kill_bytes = shortfall_bytes;
        };
        ops.wait_after_kill = [](void* ctx, size_t lower_bytes, size_t upper_bytes) {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->waiting = Wait::kAfterKill;
            sys->wait_lower_bytes = lower_bytes;
            sys->wait_upper_bytes = upper_bytes;
        };
        ops.wait_for_change = [](void* ctx, size_t lower_bytes, size_t upper_bytes) {
            auto* sys = static_cast<FakeSystem*>(ctx);
            sys->waiting = Wait::kForChange;
            sys->wait_lower_bytes = lower_bytes;
            sys->wait_upper_bytes = upper_bytes;
        };
        ops.ctx = this;
        return ops;
    }

    // Runs one pass; the wait before it has ended, as when the PMM signals.
    void step(OomState* state, bool simulated = false, const OomConfig& config = kConfig) {
        waiting = Wait::kNone;
        oom_step(state, config, simulated, ops());
    }
};

// Above the redline the thread neither evicts nor kills, and waits for free
// memory to go the debounce below the redline.
bool normal_waits_for_a_drop() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes + 10 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(0, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kForChange, "");
    EXPECT_EQ(kConfig.redline_bytes - kConfig.debounce_bytes, sys.wait_lower_bytes, "");
    EXPECT_EQ(SIZE_MAX, sys.wait_upper_bytes, "");
    END_TEST;
}

// A dip below the redline by less than the debounce does not change the level.
bool dip_within_debounce_is_not_oom() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - kConfig.debounce_bytes / 2;
    OomState state;
    sys.step(&state);
    EXPECT_TRUE(state.level == OomLevel::kNormal, "");
    EXPECT_EQ(0, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    END_TEST;
}

// Below the redline the thread evicts a delta at a time until free memory is
// back the debounce above the redline, and kills nothing.
bool oom_evicts_until_recovered() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 25 * kMB;
    sys.evict_frees = kConfig.eviction_delta_bytes;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(3, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "");
    EXPECT_TRUE(state.level == OomLevel::kNormal, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kForChange, "");
    END_TEST;
}

// When eviction frees nothing the thread kills, passing the shortfall, and
// waits for free memory to come back the debounce above the redline, or to
// fall the debounce below where it was.
bool oom_kills_when_nothing_is_evicted() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 4 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(4 * kMB, sys.last_kill_bytes, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kAfterKill, "");
    EXPECT_EQ(kConfig.redline_bytes - 4 * kMB - kConfig.debounce_bytes, sys.wait_lower_bytes,
              "");
    EXPECT_EQ(kConfig.redline_bytes + kConfig.debounce_bytes, sys.wait_upper_bytes, "");
    END_TEST;
}

// When eviction runs out short of the redline, the kill is passed what is still
// missing.
bool oom_kills_for_what_eviction_left() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 25 * kMB;
    sys.evict_frees = kConfig.eviction_delta_bytes;
    sys.evictable_bytes = 15 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(3, sys.evicts, "the third finds nothing");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(10 * kMB, sys.last_kill_bytes, "");
    END_TEST;
}

// An eviction already in flight frees memory while this one waits behind it,
// leaving it nothing to evict. Free memory is back above the redline when the
// eviction returns, so no job is killed.
bool eviction_in_flight_answers_shortfall() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 4 * kMB;
    sys.free_after_evict = kConfig.redline_bytes + 8 * kMB;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(1, sys.evicts, "");
    EXPECT_EQ(0, sys.kills, "a job was killed although memory had recovered");
    EXPECT_TRUE(state.level == OomLevel::kNormal, "");
    END_TEST;
}

// While a killed job has not freed its memory, the thread waits rather than
// killing another job.
bool kill_waits_for_free_memory() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 4 * kMB;
    OomState state;
    for (int passes = 0; passes < 3; passes++) {
        sys.step(&state);
        if (sys.waiting == FakeSystem::Wait::kAfterKill) {
            break;
        }
    }
    EXPECT_EQ(1, sys.kills, "another job was killed before the first one's memory came back");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kAfterKill, "");
    END_TEST;
}

// If the killed job frees too little while others go on allocating, the wait
// after the kill ends once free memory falls the debounce below where it was,
// and the next pass kills again, rather than nothing happening until an
// allocation fails.
bool further_fall_after_a_kill_kills_again() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 4 * kMB;
    OomState state;
    sys.step(&state);
    ASSERT_EQ(1, sys.kills, "");
    ASSERT_TRUE(sys.waiting == FakeSystem::Wait::kAfterKill, "");
    const size_t fallen_bytes = sys.free_bytes - kConfig.debounce_bytes - 1;
    EXPECT_LT(fallen_bytes, sys.wait_lower_bytes, "the fall does not end the wait");
    sys.free_bytes = fallen_bytes;
    sys.step(&state);
    EXPECT_EQ(2, sys.kills, "");
    END_TEST;
}

// Once the killed job's memory is back, the thread is back to normal.
bool recovery_after_a_kill() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes - 4 * kMB;
    OomState state;
    sys.step(&state);
    ASSERT_EQ(1, sys.kills, "");
    sys.free_bytes = kConfig.redline_bytes + kConfig.debounce_bytes + 1;
    sys.step(&state);
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_TRUE(state.level == OomLevel::kNormal, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kForChange, "");
    END_TEST;
}

// An allocation that failed for want of memory calls for a kill even above the
// redline, once: the failure is taken, and the next pass does not kill again.
bool alloc_failure_kills_once() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes + 10 * kMB;
    sys.alloc_failure = true;
    OomState state;
    sys.step(&state);
    EXPECT_EQ(0, sys.evicts, "above the redline there is no eviction");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kAfterKill, "");
    sys.step(&state);
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kForChange, "");
    END_TEST;
}

// With kernel.oom.trigger-on-alloc-failure off, a failed allocation calls for
// no kill, and is left for the PMM to report rather than taken.
bool alloc_failure_ignored_when_not_triggering() {
    BEGIN_TEST;
    OomConfig config = kConfig;
    config.trigger_on_alloc_failure = false;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes + 10 * kMB;
    sys.alloc_failure = true;
    OomState state;
    sys.step(&state, /*simulated=*/false, config);
    EXPECT_EQ(0, sys.kills, "");
    EXPECT_TRUE(sys.alloc_failure, "the failure was taken");
    EXPECT_TRUE(sys.waiting == FakeSystem::Wait::kForChange, "");
    END_TEST;
}

// The console's simulated condition kills a fixed 512KB without evicting.
bool simulated_condition_kills_without_evicting() {
    BEGIN_TEST;
    FakeSystem sys;
    sys.free_bytes = kConfig.redline_bytes + 10 * kMB;
    sys.evict_frees = 4 * kMB;
    OomState state;
    sys.step(&state, /*simulated=*/true);
    EXPECT_EQ(0, sys.evicts, "");
    EXPECT_EQ(1, sys.kills, "");
    EXPECT_EQ(512 * 1024u, sys.last_kill_bytes, "");
    END_TEST;
}

// The redline must be above the debounce, as upstream's watermarks must be.
bool config_needs_redline_above_debounce() {
    BEGIN_TEST;
    EXPECT_TRUE(oom_config_valid(kConfig), "");
    OomConfig config = kConfig;
    config.debounce_bytes = config.redline_bytes;
    EXPECT_FALSE(oom_config_valid(config), "");
    config.redline_bytes = 0;
    config.debounce_bytes = 0;
    EXPECT_FALSE(oom_config_valid(config), "");
    END_TEST;
}

// The levels' bounds include the debounce, as upstream's.
bool level_bounds() {
    BEGIN_TEST;
    size_t lower, upper;
    oom_level_bounds(OomLevel::kOutOfMemory, kConfig, &lower, &upper);
    EXPECT_EQ(0u, lower, "");
    EXPECT_EQ(kConfig.redline_bytes + kConfig.debounce_bytes, upper, "");
    oom_level_bounds(OomLevel::kNormal, kConfig, &lower, &upper);
    EXPECT_EQ(kConfig.redline_bytes - kConfig.debounce_bytes, lower, "");
    EXPECT_EQ(SIZE_MAX, upper, "");
    // Out of memory until free memory goes the debounce above the redline.
    EXPECT_TRUE(oom_calculate_level(OomLevel::kOutOfMemory, kConfig.redline_bytes + 1, kConfig) ==
                    OomLevel::kOutOfMemory,
                "");
    EXPECT_TRUE(oom_calculate_level(OomLevel::kOutOfMemory,
                                    kConfig.redline_bytes + kConfig.debounce_bytes + 1,
                                    kConfig) == OomLevel::kNormal,
                "");
    END_TEST;
}

// A PMM and console the oom_wait tests drive by hand. Arming succeeds while
// |arms_within| lasts, as with free memory within the range, and then fails,
// as once free memory has left it. Arming can signal the event at once, as
// the PMM does when free memory leaves the range right after.
struct FakeWait {
    int arms_within = 1;
    bool signal_on_arm = false;
    bool should_not_wait = false;
    int arms = 0;

    OomWaitOps ops() {
        OomWaitOps ops = {};
        ops.arm = [](void* ctx, size_t, size_t, Event* event) -> bool {
            auto* wait = static_cast<FakeWait*>(ctx);
            if (wait->arms++ >= wait->arms_within) {
                return false;
            }
            if (wait->signal_on_arm) {
                event->SignalNoResched();
            }
            return true;
        };
        ops.should_not_wait = [](void* ctx) -> bool {
            return static_cast<FakeWait*>(ctx)->should_not_wait;
        };
        ops.ctx = this;
        return ops;
    }
};

// Long enough for a wait that should end not to time out.
zx_time_t long_deadline() {
    return current_time() + ZX_SEC(10);
}

// Short, for a wait that should still be waiting.
zx_time_t short_deadline() {
    return current_time() + ZX_MSEC(50);
}

// A signal that goes out once armed and before the wait starts ends the wait:
// the thread then arms again, finds free memory outside the range, and acts.
bool wait_keeps_a_signal_before_the_wait() {
    BEGIN_TEST;
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    FakeWait wait;
    wait.signal_on_arm = true;
    EXPECT_EQ(ZX_OK, oom_wait(&event, 0, 1, long_deadline(), wait.ops()), "");
    EXPECT_EQ(2, wait.arms, "");
    END_TEST;
}

// A signal left over from before the wait does not end it.
bool wait_ignores_an_old_signal() {
    BEGIN_TEST;
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    event.SignalNoResched();
    FakeWait wait;
    EXPECT_EQ(ZX_ERR_TIMED_OUT, oom_wait(&event, 0, 1, short_deadline(), wait.ops()), "");
    EXPECT_EQ(1, wait.arms, "");
    END_TEST;
}

// A wake-up with free memory still within the range waits again.
bool wait_again_after_an_unexplained_wake() {
    BEGIN_TEST;
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    FakeWait wait;
    wait.arms_within = 2;
    wait.signal_on_arm = true;
    EXPECT_EQ(ZX_OK, oom_wait(&event, 0, 1, long_deadline(), wait.ops()), "");
    EXPECT_EQ(3, wait.arms, "");
    END_TEST;
}

// Free memory outside the range already, or something to act on already (a
// stop, a console pass, a failed allocation), means no wait.
bool no_wait_when_there_is_something_to_act_on() {
    BEGIN_TEST;
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    FakeWait outside;
    outside.arms_within = 0;
    EXPECT_EQ(ZX_OK, oom_wait(&event, 0, 1, short_deadline(), outside.ops()), "");
    FakeWait act;
    act.should_not_wait = true;
    EXPECT_EQ(ZX_OK, oom_wait(&event, 0, 1, short_deadline(), act.ops()), "");
    EXPECT_EQ(1, act.arms, "checked once armed");
    END_TEST;
}

}  // namespace

UNITTEST_START_TESTCASE(oom_tests)
UNITTEST("normal_waits_for_a_drop", normal_waits_for_a_drop)
UNITTEST("dip_within_debounce_is_not_oom", dip_within_debounce_is_not_oom)
UNITTEST("oom_evicts_until_recovered", oom_evicts_until_recovered)
UNITTEST("oom_kills_when_nothing_is_evicted", oom_kills_when_nothing_is_evicted)
UNITTEST("oom_kills_for_what_eviction_left", oom_kills_for_what_eviction_left)
UNITTEST("eviction_in_flight_answers_shortfall", eviction_in_flight_answers_shortfall)
UNITTEST("kill_waits_for_free_memory", kill_waits_for_free_memory)
UNITTEST("further_fall_after_a_kill_kills_again", further_fall_after_a_kill_kills_again)
UNITTEST("recovery_after_a_kill", recovery_after_a_kill)
UNITTEST("alloc_failure_kills_once", alloc_failure_kills_once)
UNITTEST("alloc_failure_ignored_when_not_triggering", alloc_failure_ignored_when_not_triggering)
UNITTEST("simulated_condition_kills_without_evicting",
         simulated_condition_kills_without_evicting)
UNITTEST("config_needs_redline_above_debounce", config_needs_redline_above_debounce)
UNITTEST("level_bounds", level_bounds)
UNITTEST("wait_keeps_a_signal_before_the_wait", wait_keeps_a_signal_before_the_wait)
UNITTEST("wait_ignores_an_old_signal", wait_ignores_an_old_signal)
UNITTEST("wait_again_after_an_unexplained_wake", wait_again_after_an_unexplained_wake)
UNITTEST("no_wait_when_there_is_something_to_act_on", no_wait_when_there_is_something_to_act_on)
UNITTEST_END_TESTCASE(oom_tests, "oom", "OOM thread decisions");
