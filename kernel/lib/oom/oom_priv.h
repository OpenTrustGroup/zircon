// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <stdint.h>
#include <sys/types.h>
#include <zircon/types.h>

class Event;

// The OOM thread does as upstream's memory watchdog with
// kernel.oom.behavior=jobkill (F31 MemoryWatchdog::WorkerThread), with the
// out-of-memory level only: it sleeps until the PMM signals that free memory
// has left the range of its level; below the redline it evicts synchronously
// until free memory is a debounce above it or nothing is left to evict; if it
// is not, or a page could not be allocated, it kills a job and waits for the
// job's memory to come back, or for free memory to fall further.

// The thread's levels. Upstream has more, which signal user space; this tree
// has none of those signals.
enum class OomLevel {
    kOutOfMemory,
    kNormal,
};

struct OomConfig {
    // Free memory below this is out of memory.
    size_t redline_bytes;
    // How far free memory must go past the redline to change level.
    size_t debounce_bytes;
    // How much each synchronous eviction asks for.
    size_t eviction_delta_bytes;
    // Whether an allocation that failed for want of free pages calls for a
    // kill, as upstream's kernel.oom.trigger-on-alloc-failure.
    bool trigger_on_alloc_failure;
};

// What a pass of the OOM thread acts through. The thread uses the PMM, the
// evictor, the kill callback given to oom_init and its event; the unit tests
// pass fakes.
struct OomOps {
    // The number of free bytes now.
    size_t (*free_bytes)(void* ctx);
    // Evicts, aiming to free at least |min_bytes|; returns the bytes freed.
    size_t (*evict)(void* ctx, size_t min_bytes);
    // True if an allocation has failed for want of free pages since the last
    // call, which consumes it.
    bool (*take_alloc_failure)(void* ctx);
    // Kills a job, passing how far free memory is below the redline.
    void (*kill)(void* ctx, size_t shortfall_bytes);
    // Called after a kill: waits until free memory is above |upper_bytes| or
    // below |lower_bytes|.
    void (*wait_after_kill)(void* ctx, size_t lower_bytes, size_t upper_bytes);
    // Waits until free memory leaves [|lower_bytes|, |upper_bytes|], or an
    // allocation fails, or the console asks for a pass.
    void (*wait_for_change)(void* ctx, size_t lower_bytes, size_t upper_bytes);
    void* ctx;
};

// What the OOM thread carries from one pass to the next.
struct OomState {
    OomLevel level = OomLevel::kNormal;
};

// True if |config| makes sense: the normal level's lower bound, the redline
// less the debounce, is above zero, as upstream's watermark checks require
// (F31 MemoryWatchdog::Init).
bool oom_config_valid(const OomConfig& config);

// The free memory range of |level|, debounce included, as upstream's
// MemoryWatchdog::FreeMemBoundsForLevel.
void oom_level_bounds(OomLevel level, const OomConfig& config, size_t* lower_bytes,
                      size_t* upper_bytes);

// The level for |free_bytes| coming from |level|: unchanged while free memory
// is within the bounds of |level|, as upstream's CalculatePressureLevel.
OomLevel oom_calculate_level(OomLevel level, size_t free_bytes, const OomConfig& config);

// Runs one pass of the OOM thread and waits at its end. |simulated| stands for
// the console's simulated low-memory condition, which kills without evicting.
void oom_step(OomState* state, const OomConfig& config, bool simulated, const OomOps& ops);

// What oom_wait acts through. The thread arms the PMM's free memory signal and
// checks its console flags and the PMM's allocation failure; the unit tests
// pass fakes.
struct OomWaitOps {
    // Arms |event| to be signaled once free memory leaves
    // [|lower_bytes|, |upper_bytes|]; false if it is outside already.
    bool (*arm)(void* ctx, size_t lower_bytes, size_t upper_bytes, Event* event);
    // True if there is something to act on already, so no wait.
    bool (*should_not_wait)(void* ctx);
    void* ctx;
};

// Waits on |event| until free memory leaves [|lower_bytes|, |upper_bytes|] or
// should_not_wait holds, as upstream's MemoryWatchdog::WaitForMemChange, and
// waits again after a wake-up for neither. Returns ZX_OK, or the Wait's error
// once |deadline| passes.
zx_status_t oom_wait(Event* event, size_t lower_bytes, size_t upper_bytes, zx_time_t deadline,
                     const OomWaitOps& ops);
