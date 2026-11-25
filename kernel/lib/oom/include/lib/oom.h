// Copyright 2017 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <sys/types.h>

// Called when the system is low on memory, |shortfall_bytes| below the memory
// redline.
typedef void(oom_lowmem_callback_t)(size_t shortfall_bytes);

// Initializes the out-of-memory system. If |enable| is true, starts the
// memory-watcher thread. It sleeps until the PMM signals that free memory has
// gone more than |debounce_bytes| below |redline_bytes|, then evicts
// |eviction_delta_bytes| at a time while that frees something and free memory
// is not yet |debounce_bytes| above the redline; if it is still not, or a page
// could not be allocated and |trigger_on_alloc_failure| is true, it calls
// |lowmem_callback| and waits until free memory is |debounce_bytes| above the
// redline, or |debounce_bytes| below where it was.
//
// If |enable| is false, the thread can be started manually using 'k oom start'.
// TODO(dbort): Add a programmatic way to start/stop the thread.
void oom_init(bool enable, size_t redline_bytes, size_t debounce_bytes,
              size_t eviction_delta_bytes, bool trigger_on_alloc_failure,
              oom_lowmem_callback_t* lowmem_callback);
