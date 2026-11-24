// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <sys/types.h>

// Eviction stands in for a kill at most this many loops in a row. An evicted
// page that the next fault brings straight back frees memory only for an
// instant, so a working set larger than memory would otherwise keep the loop
// evicting forever and never reach the kill that ends the episode.
constexpr int kMaxEvictionOnlyLoops = 3;

// The eviction count above resets only once the free level has stayed above
// the redline this many loops running. Eviction aims above the redline, so
// the loop right after one is above it even when the evicted pages are
// refaulted over the next few seconds; resetting there would let a slow
// thrash evict forever without reaching the kill.
constexpr int kRecoveredLoops = 3;

// What one check of the OOM thread acts through. The thread evicts through the
// evictor and kills through the callback given to oom_init; the unit tests pass
// fakes, so that a check can be run against any free level and any outcome of
// eviction without touching the system's memory.
struct OomOps {
    // Evicts to answer a |shortfall_bytes| shortfall against |redline_bytes|,
    // returning the number of bytes freed.
    size_t (*evict)(void* ctx, size_t shortfall_bytes, size_t redline_bytes);
    // Reads the free level again, after an eviction that did not answer the
    // shortfall by itself.
    size_t (*free_bytes)(void* ctx);
    // Called with what is still missing when the check decides to kill.
    void (*kill)(void* ctx, size_t shortfall_bytes);
    // Called after a kill. Killing is asynchronous: the job's memory comes
    // back only once its processes have died. So the thread does not check
    // again until free memory has gone above |upper_bytes|, rather than
    // killing another job meanwhile, or has fallen below |lower_bytes|.
    void (*wait_after_kill)(void* ctx, size_t lower_bytes, size_t upper_bytes);
    void* ctx;
};

// What the OOM thread carries from one check to the next.
struct OomState {
    // Checks in which eviction answered the shortfall, since the free level
    // last stayed at or above the redline for kRecoveredLoops checks.
    int eviction_only_loops = 0;
    // Checks in a row that found the free level at or above the redline. A
    // check that evicts or kills ends the run; one whose shortfall went away
    // while its eviction waited, freeing nothing itself, leaves it as it was.
    int loops_above_redline = 0;
};

// Runs one check of the OOM thread: |free_bytes| is the free level the check
// read, against |redline_bytes|, and |simulated| stands for the console's
// simulated low-memory condition. After a kill the check waits for free memory
// to go |debounce_bytes| above the redline, or |debounce_bytes| below
// |free_bytes|.
void oom_step(OomState* state, size_t free_bytes, size_t redline_bytes,
              size_t debounce_bytes, bool simulated, const OomOps& ops);
