// Copyright 2017 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <lib/oom.h>

#include "oom_priv.h"

#include <kernel/event.h>
#include <kernel/thread.h>
#include <vm/pmm.h>
#if WITH_USER_PAGER
#include <vm/evictor.h>
#endif
#include <lib/console.h>
#include <fbl/auto_lock.h>
#include <fbl/mutex.h>
#include <platform.h>
#include <pretty/sizes.h>
#include <zircon/errors.h>
#include <zircon/types.h>

#include <inttypes.h>
#include <string.h>
#include <sys/types.h>

using fbl::AutoLock;

// Guards the oom_* values below.
static fbl::Mutex oom_mutex;

// Function to call when we hit a low-memory condition.
static oom_lowmem_callback_t* oom_lowmem_callback TA_GUARDED(oom_mutex);

// The thread, if it's running; nullptr otherwise.
static thread_t* oom_thread TA_GUARDED(oom_mutex);

// True if the thread should keep running.
static bool oom_running TA_GUARDED(oom_mutex);

// How long the OOM thread sleeps between checks.
static uint64_t oom_sleep_duration_ns TA_GUARDED(oom_mutex);

// If the PMM has fewer than this many bytes free, start killing processes.
static uint64_t oom_redline_bytes TA_GUARDED(oom_mutex);

// After a kill, the thread waits for free memory to go this far above the
// redline.
static uint64_t oom_debounce_bytes TA_GUARDED(oom_mutex);

// Signaled by the PMM when free memory leaves the range the thread waits on,
// and by "oom stop" to wake the thread.
static Event oom_mem_signal(EVENT_FLAG_AUTOUNSIGNAL);

// True if the thread should print the current free value when it runs.
static bool oom_printing TA_GUARDED(oom_mutex);

// True if the thread should simulate a low-memory condition on its next loop.
static bool oom_simulate_lowmem TA_GUARDED(oom_mutex);

#if WITH_USER_PAGER
// Eviction aims to leave the free level this far above the redline. Freeing
// exactly the shortfall leaves it sitting on the redline, where the next
// allocation trips it again.
constexpr size_t kEvictionMarginPercent = 25;

// Evicts pager-backed memory to answer a |shortfall_bytes| shortfall against
// |redline_bytes|, returning the number of bytes freed. Upstream drives
// eviction from a memory pressure watchdog that trips at a level above the OOM
// redline; this tree has only the OOM thread, so the attempt is made here
// instead. The alternative at this point is killing a job, so pages are taken
// from the newest queues as well as the oldest rather than from the oldest
// alone. The active queues are still left alone, but they hold only pages
// supplied, hinted or looked up through the kernel within the last couple of
// aging intervals. An access through a mapping is not seen, so a page used only
// through a mapping ages out like any other and can be evicted here, to be
// faulted back in from the pager. TODO(OT-241): harvest the accessed bits.
//
// This runs inline on the OOM thread and waits for any eviction already in
// flight, so a console "scanner reclaim_all" can delay the kill. The wait is on
// the evictor's mutex, which lends the OOM thread's priority to the holder, so
// the delay is the rest of that eviction at the OOM thread's priority. The
// kernel lends a priority one level deep only: a holder blocked on a VMO lock
// does not pass it on to that lock's owner. Console eviction is a debugging
// tool, and giving the OOM thread its own concurrent eviction would just
// overshoot the target. Because of that wait, the shortfall measured before
// the call can be stale by the time it returns; oom_step reads the free level
// again.
static size_t oom_evict(size_t shortfall_bytes, size_t redline_bytes) {
    const size_t free_target_bytes =
        redline_bytes + redline_bytes * kEvictionMarginPercent / 100;
    // The target is this call's own. The one-shot target the console and
    // the eviction thread share could be overwritten, or taken by them,
    // between setting it here and evicting from it, which would leave the
    // kill to cover a shortfall that eviction was meant to.
    const Evictor::EvictedPageCounts counts =
        pmm_evictor().EvictFromExternalTarget(Evictor::EvictionTarget{
            .pending = true,
            .free_pages_target = free_target_bytes / PAGE_SIZE,
            .min_pages_to_free = shortfall_bytes / PAGE_SIZE,
            .level = Evictor::EvictionLevel::IncludeNewest,
            .print_counts = false,
        });
    return (counts.pager_backed + counts.discardable) * PAGE_SIZE;
}
#else
// Without the user pager there are no pager-backed pages to reclaim.
static size_t oom_evict(size_t, size_t) {
    return 0;
}
#endif

void oom_step(OomState* state, size_t free_bytes, size_t redline_bytes,
              size_t debounce_bytes, bool simulated, const OomOps& ops) {
    if (free_bytes >= redline_bytes && !simulated) {
        if (++state->loops_above_redline >= kRecoveredLoops) {
            state->eviction_only_loops = 0;
        }
        return;
    }
    const size_t shortfall_bytes =
        simulated ? 512 * 1024 : redline_bytes - free_bytes;

    // Reclaim pager-backed memory before killing anything: a page that
    // is still clean in its pager can be evicted and faulted back in,
    // which is far cheaper than losing a job. The kill callback runs
    // only when the free level is still below the redline after
    // eviction, and is passed what is missing, though the kernel's
    // callback kills a whole job whatever the size.
    //
    // Eviction is given up on once it has answered the shortfall,
    // alone or with another eviction in flight, |kMaxEvictionOnlyLoops|
    // times without the free level staying off the redline for
    // |kRecoveredLoops| loops in between, so that refaulting cannot
    // keep the kill away indefinitely. Once the killer takes over it
    // keeps running every low loop until the free level has recovered.
    //
    // A simulated condition skips eviction altogether. Its shortfall is
    // a fixed 512KB that says nothing about the real free level, and
    // eviction would answer it on almost any system, leaving no way to
    // exercise the killer from the console. Use "scanner reclaim" and
    // "scanner reclaim_all" to drive eviction instead.
    //
    // Eviction waits for any eviction already in flight, which may free
    // everything evictable meanwhile and leave this one nothing to evict
    // although the free level is now well off the redline. So when
    // eviction alone does not answer the shortfall, the free level is
    // read again, and only what is still missing is left for the killer.
    // A check whose shortfall went away while eviction waited, freeing
    // nothing itself, neither kills nor counts towards the eviction-only
    // limit, and leaves the count of checks off the redline as it was.
    size_t evicted_bytes = 0;
    size_t remaining_bytes = shortfall_bytes;
    if (!simulated && state->eviction_only_loops < kMaxEvictionOnlyLoops) {
        evicted_bytes = ops.evict(ops.ctx, shortfall_bytes, redline_bytes);
        if (evicted_bytes > 0) {
            char evicted_buf[MAX_FORMAT_SIZE_LEN];
            format_size(evicted_buf, sizeof(evicted_buf), evicted_bytes);
            printf("OOM: evicted %s of pager-backed memory\n",
                   evicted_buf);
        }
        if (evicted_bytes >= shortfall_bytes) {
            remaining_bytes = 0;
        } else {
#if WITH_USER_PAGER
            const size_t now_free_bytes = ops.free_bytes(ops.ctx);
            remaining_bytes = now_free_bytes < redline_bytes
                                  ? redline_bytes - now_free_bytes
                                  : 0;
#else
            // Without the user pager eviction waits for nothing, so the
            // shortfall just measured still stands.
            remaining_bytes = shortfall_bytes - evicted_bytes;
#endif
        }
    }
    if (evicted_bytes >= shortfall_bytes ||
        (evicted_bytes > 0 && remaining_bytes == 0)) {
        state->eviction_only_loops++;
        state->loops_above_redline = 0;
    } else if (remaining_bytes > 0) {
        ops.kill(ops.ctx, remaining_bytes);
        state->loops_above_redline = 0;
        // Or until free memory falls a debounce below where it was: the
        // killed job may free too little while others go on allocating.
        // Upstream waits on the upper bound alone, as its delayed
        // allocations (PMM_ALLOC_FLAG_CAN_WAIT) hold back the allocations
        // that would make free memory fall further; this tree has none.
        const size_t lower_bytes =
            free_bytes > debounce_bytes ? free_bytes - debounce_bytes : 0;
        ops.wait_after_kill(ops.ctx, lower_bytes, redline_bytes + debounce_bytes);
    }
}

// The thread's OomOps: |ctx| is the kill callback given to oom_init.
static size_t oom_evict_op(void*, size_t shortfall_bytes,
                           size_t redline_bytes) {
    return oom_evict(shortfall_bytes, redline_bytes);
}

static size_t oom_free_bytes_op(void*) {
    return pmm_count_free_pages() * PAGE_SIZE;
}

// As upstream's memory watchdog after a kill (F31 MemoryWatchdog::OnOom and
// WaitForMemChange): pause for the system to quiesce, then sleep until the PMM
// signals that free memory has gone above |upper_bytes| or below
// |lower_bytes|, or that an allocation has failed. If it is outside those
// already, there is nothing to wait for.
static void oom_wait_after_kill_op(void*, size_t lower_bytes, size_t upper_bytes) {
    thread_sleep_relative(ZX_MSEC(500));
    // A signal left over from an earlier wait, or from "oom stop" racing the
    // start of the thread, must not end this one.
    oom_mem_signal.Unsignal();
    if (!pmm_set_free_memory_signal(lower_bytes / PAGE_SIZE, upper_bytes / PAGE_SIZE,
                                    &oom_mem_signal)) {
        return;
    }
    {
        // "oom stop" clears this and then signals, so a stop after this check
        // still ends the wait.
        AutoLock lock(&oom_mutex);
        if (!oom_running) {
            return;
        }
    }
    oom_mem_signal.Wait(ZX_TIME_INFINITE);
}

static void oom_kill_op(void* ctx, size_t shortfall_bytes) {
    reinterpret_cast<oom_lowmem_callback_t*>(ctx)(shortfall_bytes);
}

static int oom_loop(void* arg) {
    const size_t total_bytes = pmm_count_total_bytes();
    char total_buf[MAX_FORMAT_SIZE_LEN];
    format_size_fixed(total_buf, sizeof(total_buf), total_bytes, 'M');

    size_t last_free_bytes = total_bytes;
    OomState state;
    while (true) {
        const size_t free_bytes = pmm_count_free_pages() * PAGE_SIZE;

        bool lowmem = false;
        bool simulated = false;
        bool printing = false;
        size_t redline_bytes = 0;
        size_t debounce_bytes = 0;
        oom_lowmem_callback_t* lowmem_callback = nullptr;
        uint64_t sleep_duration_ns = 0;
        OomOps ops = {};
        {
            AutoLock lock(&oom_mutex);
            if (!oom_running) {
                break;
            }
            if (oom_simulate_lowmem) {
                printf("OOM: simulating low-memory situation\n");
            }
            lowmem = free_bytes < oom_redline_bytes || oom_simulate_lowmem;
            simulated = oom_simulate_lowmem;
            redline_bytes = oom_redline_bytes;
            debounce_bytes = oom_debounce_bytes;
            oom_simulate_lowmem = false;

            printing =
                lowmem || (oom_printing && free_bytes != last_free_bytes);
            lowmem_callback = oom_lowmem_callback;
            DEBUG_ASSERT(lowmem_callback != nullptr);
            sleep_duration_ns = oom_sleep_duration_ns;
        }
        ops.evict = oom_evict_op;
        ops.free_bytes = oom_free_bytes_op;
        ops.kill = oom_kill_op;
        ops.wait_after_kill = oom_wait_after_kill_op;
        ops.ctx = reinterpret_cast<void*>(lowmem_callback);

        if (printing) {
            char free_buf[MAX_FORMAT_SIZE_LEN];
            format_size_fixed(free_buf, sizeof(free_buf), free_bytes, 'M');

            int64_t free_delta_bytes = free_bytes - last_free_bytes;
            char delta_sign = '+';
            if (free_delta_bytes < 0) {
                free_delta_bytes *= -1;
                delta_sign = '-';
            }
            char delta_buf[MAX_FORMAT_SIZE_LEN];
            format_size(delta_buf, sizeof(delta_buf), free_delta_bytes);

            printf("OOM: %s free (%c%s) / %s total\n",
                   free_buf,
                   delta_sign,
                   delta_buf,
                   total_buf);
        }
        last_free_bytes = free_bytes;

        oom_step(&state, free_bytes, redline_bytes, debounce_bytes, simulated, ops);

        thread_sleep_relative(sleep_duration_ns);
    }

    return 0;
}

static void start_thread_locked() TA_REQ(oom_mutex) {
    DEBUG_ASSERT(oom_thread == nullptr);
    DEBUG_ASSERT(oom_running == false);
    thread_t* t = thread_create("oom", oom_loop, nullptr,
                                HIGH_PRIORITY, DEFAULT_STACK_SIZE);
    if (t != nullptr) {
        oom_running = true;
        oom_thread = t;
        thread_resume(t);
        printf("OOM: started thread\n");
    } else {
        printf("OOM: failed to create thread\n");
    }
}

void oom_init(bool enable, uint64_t sleep_duration_ns, size_t redline_bytes,
              size_t debounce_bytes, oom_lowmem_callback_t* lowmem_callback) {
    DEBUG_ASSERT(sleep_duration_ns > 0);
    DEBUG_ASSERT(redline_bytes > 0);
    DEBUG_ASSERT(lowmem_callback != nullptr);

    AutoLock lock(&oom_mutex);
    DEBUG_ASSERT(oom_lowmem_callback == nullptr);
    oom_lowmem_callback = lowmem_callback;
    oom_sleep_duration_ns = sleep_duration_ns;
    oom_redline_bytes = redline_bytes;
    oom_debounce_bytes = debounce_bytes;
    oom_printing = false;
    oom_simulate_lowmem = false;
    if (enable) {
        start_thread_locked();
    } else {
        printf("OOM: thread disabled\n");
    }
}

static int cmd_oom(int argc, const cmd_args* argv, uint32_t flags) {
    if (argc < 2) {
        printf("Not enough arguments:\n");
    usage:
        printf("oom start  : ensure that the OOM thread is running\n");
        printf("oom stop   : ensure that the OOM thread is not running\n");
        printf("oom info   : dump OOM params/state\n");
        printf("oom print  : continually print free memory (toggle)\n");
        printf("oom lowmem : act as if the redline was just hit (once)\n");
        return -1;
    }

    AutoLock lock(&oom_mutex);
    if (strcmp(argv[1].str, "start") == 0) {
        if (!oom_running) {
            start_thread_locked();
        } else {
            printf("OOM thread already running\n");
        }
    } else if (strcmp(argv[1].str, "stop") == 0) {
        if (oom_running) {
            printf("Stopping OOM thread...\n");
            oom_running = false;
            thread_t* t = oom_thread;
            oom_thread = nullptr;
            zx_time_t deadline = current_time() + 4 * oom_sleep_duration_ns;

            lock.release();
            // Wake the thread if it is waiting for free memory after a kill.
            // It runs once the join below blocks; SignalNoResched, as nebula's
            // Event::Signal does not reschedule, so that this builds on both.
            oom_mem_signal.SignalNoResched();
            zx_status_t s = thread_join(t, nullptr, deadline);
            if (s == ZX_OK) {
                printf("OOM thread stopped.\n");
            } else {
                printf("Error stopping OOM thread: %d\n", s);
            }
            // We released the mutex; avoid executing any further.
            return 0;
        } else {
            printf("OOM thread already stopped\n");
        }
    } else if (strcmp(argv[1].str, "info") == 0) {
        printf("OOM info:\n");
        printf("  running: %s\n", oom_running ? "true" : "false");
        printf("  printing: %s\n", oom_printing ? "true" : "false");
        printf("  simulating lowmem: %s\n",
               oom_simulate_lowmem ? "true" : "false");

        printf("  sleep duration: %" PRIu64 "ms\n",
               oom_sleep_duration_ns / 1000000);

        char buf[MAX_FORMAT_SIZE_LEN];
        format_size_fixed(buf, sizeof(buf), oom_redline_bytes, 'M');
        printf("  redline: %s (%" PRIu64 " bytes)\n", buf, oom_redline_bytes);
        format_size_fixed(buf, sizeof(buf), oom_debounce_bytes, 'M');
        printf("  debounce: %s (%" PRIu64 " bytes)\n", buf, oom_debounce_bytes);
    } else if (strcmp(argv[1].str, "print") == 0) {
        oom_printing = !oom_printing;
        printf("OOM print is now %s\n", oom_printing ? "on" : "off");
    } else if (strcmp(argv[1].str, "lowmem") == 0) {
        oom_simulate_lowmem = true;
    } else {
        printf("Unrecognized subcommand '%s'\n", argv[1].str);
        goto usage;
    }
    return 0;
}

STATIC_COMMAND_START
STATIC_COMMAND("oom", "out-of-memory watcher/killer", &cmd_oom)
STATIC_COMMAND_END(oom);
