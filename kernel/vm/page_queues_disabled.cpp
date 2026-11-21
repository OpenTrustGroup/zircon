// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// Holds the PageQueues object when the kernel is built without WITH_USER_PAGER,
// in place of page_queues.cpp; the methods are inline in vm/page_queues.h.
//
// The page queues exist to age and reclaim pager-backed pages. Without a user
// pager no page is ever pager-backed, so every queue is permanently empty and
// the classification work on the page insert/remove path is pure overhead. The
// PageQueues type stays, so vm_page_list.cpp and vm_object_paged.cpp compile
// with no #ifdef in them, but the methods they call are empty inline functions
// in vm/page_queues.h, which the optimizer removes from the callers. This file
// keeps only the object, with its constructor and destructor.
//
// page_queues.cpp, evictor.cpp and scanner.cpp all leave the build together
// (see rules.mk): the evictor reclaims only what the queues classify, and the
// scanner enables the evictor and dedups zero pages it pops from the zero fork
// queue, which stays empty without them. Zero page de-duplication is not specific
// to the pager, so a kernel built without it does without that too.

#include <vm/page_queues.h>

// The members are never read, so nothing here needs initializing. fbl::Mutex
// and the atomics still run their own constructors.
PageQueues::PageQueues() {}

PageQueues::~PageQueues() {}

// The methods the VM calls are empty inline functions in vm/page_queues.h, and
// pmm_page_queues() is inline in vm/pmm.h. Only the object it returns lives
// here. Unlike page_queues.cpp's, it has external linkage, since the inline
// accessor in pmm.h names it; being a global rather than a function-local
// static keeps the accessor a plain load, with no guard variable.
PageQueues g_page_queues_disabled;
