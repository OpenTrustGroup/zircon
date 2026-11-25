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

// If the PMM has fewer than this many bytes free, start killing processes.
static uint64_t oom_redline_bytes TA_GUARDED(oom_mutex);

// How far free memory must go past the redline to change level.
static uint64_t oom_debounce_bytes TA_GUARDED(oom_mutex);

// How much each synchronous eviction below the redline asks for.
static uint64_t oom_eviction_delta_bytes TA_GUARDED(oom_mutex);

// Whether an allocation that failed for want of free pages calls for a kill.
static bool oom_trigger_on_alloc_failure TA_GUARDED(oom_mutex);

// Signaled by the PMM when free memory leaves the range the thread waits on or
// an allocation fails, and by the console to wake the thread.
static Event oom_mem_signal(EVENT_FLAG_AUTOUNSIGNAL);

// True if the thread should print the current free value when it runs.
static bool oom_printing TA_GUARDED(oom_mutex);

// True if the thread should simulate a low-memory condition on its next pass.
static bool oom_simulate_lowmem TA_GUARDED(oom_mutex);

// Evicts pager-backed memory, aiming to free at least |min_bytes|, and returns
// the number of bytes freed, as upstream's synchronous eviction at the OOM
// level (F31 MemoryWatchdog::WorkerThread). The alternative at this point is
// killing a job, so pages are taken from the newest queues as well as the
// oldest rather than from the oldest alone. The active queues are still left
// alone, but they hold only pages supplied, hinted or looked up through the
// kernel within the last couple of aging intervals.
//
// This runs inline on the OOM thread and waits for any eviction already in
// flight, such as a console "scanner reclaim_all". The thread reads the free
// level again after each eviction, so what such an eviction frees counts too.
#if WITH_USER_PAGER
static size_t oom_evict(size_t min_bytes) {
    // The target is this call's own. The one-shot target the console and
    // the eviction thread share could be overwritten, or taken by them,
    // between setting it here and evicting from it.
    const Evictor::EvictedPageCounts counts =
        pmm_evictor().EvictFromExternalTarget(Evictor::EvictionTarget{
            .pending = true,
            .free_pages_target = 0,
            .min_pages_to_free = min_bytes / PAGE_SIZE,
            .level = Evictor::EvictionLevel::IncludeNewest,
            .print_counts = false,
        });
    return (counts.pager_backed + counts.discardable) * PAGE_SIZE;
}
#else
// Without the user pager there are no pager-backed pages to reclaim.
static size_t oom_evict(size_t) {
    return 0;
}
#endif

bool oom_config_valid(const OomConfig& config) {
    return config.redline_bytes > config.debounce_bytes;
}

void oom_level_bounds(OomLevel level, const OomConfig& config, size_t* lower_bytes,
                      size_t* upper_bytes) {
    if (level == OomLevel::kOutOfMemory) {
        *lower_bytes = 0;
        *upper_bytes = config.redline_bytes + config.debounce_bytes;
    } else {
        *lower_bytes = config.redline_bytes > config.debounce_bytes
                           ? config.redline_bytes - config.debounce_bytes
                           : 0;
        *upper_bytes = SIZE_MAX;
    }
}

OomLevel oom_calculate_level(OomLevel level, size_t free_bytes, const OomConfig& config) {
    size_t lower_bytes, upper_bytes;
    oom_level_bounds(level, config, &lower_bytes, &upper_bytes);
    if (free_bytes >= lower_bytes && free_bytes <= upper_bytes) {
        return level;
    }
    return free_bytes > config.redline_bytes ? OomLevel::kNormal : OomLevel::kOutOfMemory;
}

void oom_step(OomState* state, const OomConfig& config, bool simulated, const OomOps& ops) {
    size_t free_bytes = ops.free_bytes(ops.ctx);
    state->level = oom_calculate_level(state->level, free_bytes, config);

    // Out of memory: evict synchronously, a delta at a time, for as long as
    // eviction frees something and free memory is not yet a debounce above
    // the redline (the out-of-memory level's upper bound). A
    // page that is still clean in its pager can be evicted and faulted back
    // in, which is far cheaper than losing a job. A simulated condition skips
    // eviction, which would answer it on almost any system and leave no way to
    // exercise the killer from the console.
    if (state->level == OomLevel::kOutOfMemory && !simulated) {
#if WITH_USER_PAGER
        printf("OOM: beginning reclamation to avoid OOM\n");
#endif
        while (state->level == OomLevel::kOutOfMemory) {
            const size_t evicted_bytes = ops.evict(ops.ctx, config.eviction_delta_bytes);
            // Read the free level after every eviction, the last one too:
            // eviction waits for any already in flight, which may have freed
            // enough meanwhile and left this one nothing to evict.
            free_bytes = ops.free_bytes(ops.ctx);
            state->level = oom_calculate_level(state->level, free_bytes, config);
            if (evicted_bytes == 0) {
#if WITH_USER_PAGER
                if (state->level == OomLevel::kOutOfMemory) {
                    printf("OOM: found no pages to evict\n");
                }
#endif
                break;
            }
        }
    }

    // An allocation that failed for want of free pages calls for a kill
    // whatever the free level, as upstream's kernel.oom.trigger-on-alloc-failure:
    // whoever saw it fail may be wedged. Upstream latches the failure for good,
    // which its default behavior, a reboot, never comes back from; with only
    // job kills here, each failure is taken once, and the next one calls for
    // another kill.
    bool kill = state->level == OomLevel::kOutOfMemory || simulated;
    if (config.trigger_on_alloc_failure && ops.take_alloc_failure(ops.ctx)) {
        printf("OOM: an allocation failed for want of memory, killing\n");
        kill = true;
    }

    if (kill) {
        const size_t shortfall_bytes =
            simulated ? 512 * 1024
                      : (free_bytes < config.redline_bytes ? config.redline_bytes - free_bytes
                                                           : 0);
        ops.kill(ops.ctx, shortfall_bytes);
        // Killing is asynchronous: the job's memory comes back only once its
        // processes have died, and a dying process no longer counts as
        // running, so a pass now would skip the job and kill the next one.
        // Wait for free memory to come back above the redline instead.
        //
        // Or for it to fall a debounce below where it was at the kill: the
        // killed job may free too little while others go on allocating.
        // Upstream waits on the upper bound alone, as its delayed allocations
        // (PMM_ALLOC_FLAG_CAN_WAIT) hold back the allocations that would make
        // free memory fall further; this tree has none, so without a lower
        // bound nothing would happen until an allocation failed.
        const size_t lower_bytes =
            free_bytes > config.debounce_bytes ? free_bytes - config.debounce_bytes : 0;
        ops.wait_after_kill(ops.ctx, lower_bytes,
                            config.redline_bytes + config.debounce_bytes);
        return;
    }

    size_t lower_bytes, upper_bytes;
    oom_level_bounds(state->level, config, &lower_bytes, &upper_bytes);
    ops.wait_for_change(ops.ctx, lower_bytes, upper_bytes);
}

// The thread's OomOps: |ctx| is the kill callback given to oom_init.
static size_t oom_free_bytes_op(void*) {
    return pmm_count_free_pages() * PAGE_SIZE;
}

static size_t oom_evict_op(void*, size_t min_bytes) {
    return oom_evict(min_bytes);
}

static bool oom_take_alloc_failure_op(void*) {
    return pmm_take_alloc_failed_no_mem();
}

static void oom_kill_op(void* ctx, size_t shortfall_bytes) {
    reinterpret_cast<oom_lowmem_callback_t*>(ctx)(shortfall_bytes);
}

zx_status_t oom_wait(Event* event, size_t lower_bytes, size_t upper_bytes, zx_time_t deadline,
                     const OomWaitOps& ops) {
    // As upstream, wait again after a wake-up that nothing below explains: a
    // signal set for an earlier range can go out after the Unsignal, and the
    // PMM signals an allocation failure even with the trigger off.
    while (true) {
        // A signal left over from an earlier wait must not end this one. It
        // is cleared before arming, so a signal that goes out once armed,
        // before the Wait, is kept: the event stays signaled for a waiter.
        event->Unsignal();
        if (!ops.arm(ops.ctx, lower_bytes, upper_bytes, event)) {
            return ZX_OK;
        }
        // Checked once armed, so that what is set before the check returns
        // here and what is set after it signals the event.
        if (ops.should_not_wait(ops.ctx)) {
            return ZX_OK;
        }
        const zx_status_t status = event->Wait(deadline);
        if (status != ZX_OK) {
            return status;
        }
    }
}

static bool oom_arm_op(void*, size_t lower_bytes, size_t upper_bytes, Event* event) {
    return pmm_set_free_memory_signal(lower_bytes / PAGE_SIZE, upper_bytes / PAGE_SIZE, event);
}

static bool oom_should_not_wait_op(void*) {
    // The console sets these and then signals.
    AutoLock lock(&oom_mutex);
    if (!oom_running || oom_simulate_lowmem) {
        return true;
    }
    // The PMM signals only the first failure since the thread took the last
    // one, so check for one that came before the signal was set.
    return oom_trigger_on_alloc_failure && pmm_has_alloc_failed_no_mem();
}

// Sleeps until the PMM signals that free memory has left
// [|lower_bytes|, |upper_bytes|] or that an allocation has failed, or the
// console wakes the thread, as upstream's MemoryWatchdog::WaitForMemChange.
static void oom_wait_for_pmm(size_t lower_bytes, size_t upper_bytes) {
    OomWaitOps ops = {};
    ops.arm = oom_arm_op;
    ops.should_not_wait = oom_should_not_wait_op;
    oom_wait(&oom_mem_signal, lower_bytes, upper_bytes, ZX_TIME_INFINITE, ops);
}

static void oom_wait_for_change_op(void*, size_t lower_bytes, size_t upper_bytes) {
    oom_wait_for_pmm(lower_bytes, upper_bytes);
}

// As upstream's memory watchdog after a kill (F31 MemoryWatchdog::OnOom):
// pause for the system to quiesce, then wait for free memory to come back.
static void oom_wait_after_kill_op(void*, size_t lower_bytes, size_t upper_bytes) {
    thread_sleep_relative(ZX_MSEC(500));
    oom_wait_for_pmm(lower_bytes, upper_bytes);
}

static int oom_loop(void* arg) {
    const size_t total_bytes = pmm_count_total_bytes();
    char total_buf[MAX_FORMAT_SIZE_LEN];
    format_size_fixed(total_buf, sizeof(total_buf), total_bytes, 'M');

    size_t last_free_bytes = total_bytes;
    OomState state;
    while (true) {
        const size_t free_bytes = pmm_count_free_pages() * PAGE_SIZE;

        bool simulated = false;
        bool printing = false;
        OomConfig config = {};
        oom_lowmem_callback_t* lowmem_callback = nullptr;
        {
            AutoLock lock(&oom_mutex);
            if (!oom_running) {
                break;
            }
            if (oom_simulate_lowmem) {
                printf("OOM: simulating low-memory situation\n");
            }
            simulated = oom_simulate_lowmem;
            oom_simulate_lowmem = false;
            config.redline_bytes = oom_redline_bytes;
            config.debounce_bytes = oom_debounce_bytes;
            config.eviction_delta_bytes = oom_eviction_delta_bytes;
            config.trigger_on_alloc_failure = oom_trigger_on_alloc_failure;

            printing = free_bytes < oom_redline_bytes || simulated ||
                       (oom_printing && free_bytes != last_free_bytes);
            lowmem_callback = oom_lowmem_callback;
            DEBUG_ASSERT(lowmem_callback != nullptr);
        }
        OomOps ops = {};
        ops.free_bytes = oom_free_bytes_op;
        ops.evict = oom_evict_op;
        ops.take_alloc_failure = oom_take_alloc_failure_op;
        ops.kill = oom_kill_op;
        ops.wait_after_kill = oom_wait_after_kill_op;
        ops.wait_for_change = oom_wait_for_change_op;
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

        oom_step(&state, config, simulated, ops);
    }

    return 0;
}

static void start_thread_locked() TA_REQ(oom_mutex) {
    DEBUG_ASSERT(oom_thread == nullptr);
    DEBUG_ASSERT(oom_running == false);
    OomConfig config = {};
    config.redline_bytes = oom_redline_bytes;
    config.debounce_bytes = oom_debounce_bytes;
    if (!oom_config_valid(config)) {
        printf("OOM: not starting: kernel.oom.redline-mb must be above "
               "kernel.oom.debounce-mb\n");
        return;
    }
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

void oom_init(bool enable, size_t redline_bytes, size_t debounce_bytes,
              size_t eviction_delta_bytes, bool trigger_on_alloc_failure,
              oom_lowmem_callback_t* lowmem_callback) {
    DEBUG_ASSERT(lowmem_callback != nullptr);

    AutoLock lock(&oom_mutex);
    DEBUG_ASSERT(oom_lowmem_callback == nullptr);
    oom_lowmem_callback = lowmem_callback;
    oom_redline_bytes = redline_bytes;
    oom_debounce_bytes = debounce_bytes;
    oom_eviction_delta_bytes = eviction_delta_bytes;
    oom_trigger_on_alloc_failure = trigger_on_alloc_failure;
    oom_printing = false;
    oom_simulate_lowmem = false;
    if (enable) {
        // As upstream, which checks its watermarks only with the OOM
        // response enabled (F31 MemoryWatchdog::Init): with it off, the
        // values go unused, and "oom start" refuses them if they are bad.
        OomConfig config = {};
        config.redline_bytes = redline_bytes;
        config.debounce_bytes = debounce_bytes;
        ASSERT(oom_config_valid(config));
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
        printf("oom print  : print free memory whenever the thread wakes (toggle)\n");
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
            // Long enough for a pass's evictions and its pause after a kill.
            zx_time_t deadline = current_time() + ZX_SEC(10);

            lock.release();
            // Wake the thread if it is waiting. It runs once the join below
            // blocks; SignalNoResched, as nebula's Event::Signal does not
            // reschedule, so that this builds on both.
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

        char buf[MAX_FORMAT_SIZE_LEN];
        format_size_fixed(buf, sizeof(buf), oom_redline_bytes, 'M');
        printf("  redline: %s (%" PRIu64 " bytes)\n", buf, oom_redline_bytes);
        format_size_fixed(buf, sizeof(buf), oom_debounce_bytes, 'M');
        printf("  debounce: %s (%" PRIu64 " bytes)\n", buf, oom_debounce_bytes);
        format_size_fixed(buf, sizeof(buf), oom_eviction_delta_bytes, 'M');
        printf("  eviction delta: %s (%" PRIu64 " bytes)\n", buf,
               oom_eviction_delta_bytes);
        printf("  trigger on alloc failure: %s\n",
               oom_trigger_on_alloc_failure ? "true" : "false");
    } else if (strcmp(argv[1].str, "print") == 0) {
        oom_printing = !oom_printing;
        printf("OOM print is now %s\n", oom_printing ? "on" : "off");
    } else if (strcmp(argv[1].str, "lowmem") == 0) {
        oom_simulate_lowmem = true;
        // Wake the thread for the simulated pass, at the next reschedule.
        oom_mem_signal.SignalNoResched();
    } else {
        printf("Unrecognized subcommand '%s'\n", argv[1].str);
        goto usage;
    }

    return 0;
}

STATIC_COMMAND_START
STATIC_COMMAND("oom", "out-of-memory watcher/killer", &cmd_oom)
STATIC_COMMAND_END(oom);
