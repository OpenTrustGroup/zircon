// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ZIRCON_KERNEL_INCLUDE_LIB_BOOT_OPTIONS_BOOT_OPTIONS_H_
#define ZIRCON_KERNEL_INCLUDE_LIB_BOOT_OPTIONS_BOOT_OPTIONS_H_

#include <stdint.h>

// A minimal 2018 stand-in for upstream's boot-options library, carrying the
// knobs the ported pager and page scanner read. There is no option parser
// behind it: each owner fills its own fields from the kernel command line at
// boot, using the upstream option names (see pager_proxy.cpp and scanner.cpp).
// The initializers below are therefore the defaults.
struct BootOptions {
    // Consumed by PagerProxy::WaitOnEvent. Defaults match upstream: warn after
    // 20s, abort after 300s.
    uint64_t userpager_overtime_wait_seconds = 20;
    uint64_t userpager_overtime_timeout_seconds = 300;

    // Consumed by the page scanner.
    bool page_scanner_start_at_boot = true;
    bool page_scanner_enable_eviction = true;
    uint64_t page_scanner_zero_page_scans_per_second = 20000;
    uint32_t page_scanner_eviction_interval_seconds = 10;

    // Upstream defaults this to 20, but discardable VMOs do not exist in this
    // tree and Evictor::EvictDiscardable always returns zero, so a non-zero
    // percentage would only subtract from what eviction actually reclaims.
    uint32_t page_scanner_discardable_evictions_percent = 0;

    // Upstream defaults these to 2, 15 and 2 respectively. This tree has aged
    // the queues at a fixed five second interval with the active ratio check
    // disabled since the page queues were ported, and the pager tests are timed
    // against that, so the scanner keeps those values rather than changing
    // reclamation behavior as a side effect of importing the scanner.
    uint32_t page_scanner_min_aging_interval = 5;
    uint32_t page_scanner_max_aging_interval = 5;
    uint32_t page_scanner_active_ratio_multiplier = 0;
};

// Upstream exposes each option's name as a constant alongside the option so
// diagnostics can quote it. Only the one the scanner prints is provided, and as
// a plain string rather than a ktl::string_view, which this tree lacks.
constexpr const char kPageScannerEnableEvictionName[] = "kernel.page-scanner.enable-eviction";

extern BootOptions* gBootOptions;

#endif  // ZIRCON_KERNEL_INCLUDE_LIB_BOOT_OPTIONS_BOOT_OPTIONS_H_
