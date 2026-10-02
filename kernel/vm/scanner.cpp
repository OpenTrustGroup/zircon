// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <debug.h>
#include <lib/console.h>
#include <string.h>
#include <sys/types.h>

#include <arch/defines.h>
#include <kernel/cmdline.h>
#include <lk/init.h>
#include <vm/evictor.h>
#include <vm/page_queues.h>
#include <vm/pmm.h>
#include <vm/scanner.h>

// Bring up the page queue aging machinery and enable eviction once the VM is up.
// LK_INIT_LEVEL_LAST ensures the pmm and the page queues are fully initialized,
// and runs on the primary cpu only, so the threads are created exactly once.
//
// The aging and lru threads rotate the pager-backed queues on a timer, so a page
// that is not touched for a few aging intervals drifts into the oldest queues and
// becomes a candidate for eviction. Eviction runs only when something asks for
// it: the OOM thread under memory pressure, or the `scanner reclaim` console
// commands. The evictor starts its own thread, as upstream does, but nothing in
// this tree asks it for asynchronous or continuous eviction. What the aging
// threads add is age information that is maintained continuously rather than
// only while an eviction is in flight.
//
// The aging interval and active ratio knobs use the same names and defaults as
// the upstream boot options. Aging can effectively be turned off by setting the
// intervals to a very large value.
static void scanner_init_func(uint level) {
  pmm_evictor().EnableEviction();

  pmm_page_queues().SetActiveRatioMultiplier(
      static_cast<uint32_t>(cmdline_get_uint64("kernel.page-scanner.active-ratio-multiplier", 0)));
  pmm_page_queues().StartThreads(
      ZX_SEC(cmdline_get_uint64("kernel.page-scanner.min-aging-interval", 5)),
      ZX_SEC(cmdline_get_uint64("kernel.page-scanner.max-aging-interval", 5)));
}
LK_INIT_HOOK(scanner, &scanner_init_func, LK_INIT_LEVEL_LAST);

static int cmd_scanner(int argc, const cmd_args* argv, uint32_t flags) {
  if (argc < 2) {
  usage:
    printf("usage:\n");
    printf("%s dump                    : dump the pager-backed page queues\n", argv[0].str);
    printf("%s rotate_queue            : rotate the pager-backed page queues\n", argv[0].str);
    printf("%s reclaim <MB> [only_old] : evict <MB> of pager-backed memory\n", argv[0].str);
    printf("%s reclaim_all             : evict all evictable pager-backed memory\n", argv[0].str);
    return ZX_ERR_INTERNAL;
  }

  if (!strcmp(argv[1].str, "dump")) {
    pmm_page_queues().Dump();
  } else if (!strcmp(argv[1].str, "rotate_queue")) {
    pmm_page_queues().RotatePagerBackedQueues();
  } else if (!strcmp(argv[1].str, "reclaim_all")) {
    // Evict everything evictable, including the newest non-active pages.
    uint64_t pages = pmm_evictor().EvictOneShotSynchronous(
        UINT64_MAX, Evictor::EvictionLevel::IncludeNewest, Evictor::Output::Print);
    printf("Evicted %lu pages\n", pages);
  } else if (!strcmp(argv[1].str, "reclaim")) {
    if (argc < 3) {
      printf("not enough arguments\n");
      goto usage;
    }
    // The evictor takes a byte count. The optional "only_old" argument restricts
    // eviction to the oldest queues (where DONT_NEED-hinted pages live);
    // otherwise all but the active queues are considered.
    uint64_t target_bytes = argv[2].u * MB;
    Evictor::EvictionLevel level = Evictor::EvictionLevel::IncludeNewest;
    if (argc >= 4 && !strcmp(argv[3].str, "only_old")) {
      level = Evictor::EvictionLevel::OnlyOldest;
    }
    uint64_t pages =
        pmm_evictor().EvictOneShotSynchronous(target_bytes, level, Evictor::Output::Print);
    printf("Evicted %lu pages\n", pages);
  } else {
    printf("unknown command\n");
    goto usage;
  }

  return ZX_OK;
}

STATIC_COMMAND_START
#if LK_DEBUGLEVEL > 0
STATIC_COMMAND("scanner", "scanner commands", &cmd_scanner)
#endif
STATIC_COMMAND_END(scanner);
