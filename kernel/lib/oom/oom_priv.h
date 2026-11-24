// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <sys/types.h>

// What one check of the OOM thread acts through. The thread evicts through the
// evictor and kills through the callback given to oom_init; the unit tests pass
// fakes, so that a check can be run against any free level and any outcome of
// eviction without touching the system's memory.
struct OomOps {
    // Evicts to answer a |shortfall_bytes| shortfall against |redline_bytes|,
    // returning the number of bytes freed.
    size_t (*evict)(void* ctx, size_t shortfall_bytes, size_t redline_bytes);
    // Called with what is still missing when the check decides to kill.
    void (*kill)(void* ctx, size_t shortfall_bytes);
    void* ctx;
};

// What the OOM thread carries from one check to the next.
struct OomState {
    // Checks in which eviction answered the shortfall, since the free level
    // last stayed at or above the redline for kRecoveredLoops checks.
    int eviction_only_loops = 0;
    // Checks in a row that found the free level at or above the redline. A
    // check that evicts or kills ends the run.
    int loops_above_redline = 0;
};

// Runs one check of the OOM thread: |free_bytes| is the free level the check
// read, against |redline_bytes|, and |simulated| stands for the console's
// simulated low-memory condition.
void oom_step(OomState* state, size_t free_bytes, size_t redline_bytes,
              bool simulated, const OomOps& ops);
