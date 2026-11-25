// Copyright 2017 The Fuchsia Authors
// Copyright (c) 2014 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <sys/types.h>
#include <vm/page.h>
#include <zircon/compiler.h>
#include <zircon/types.h>

// physical allocator
typedef struct pmm_arena_info {
    char name[16];

    uint flags;
    uint priority;

    paddr_t base;
    size_t size;
} pmm_arena_info_t;

#define PMM_ARENA_FLAG_LO_MEM (0x1) // this arena is contained within architecturally-defined 'low memory'

// Add a pre-filled memory arena to the physical allocator.
// The arena data will be copied.
zx_status_t pmm_add_arena(const pmm_arena_info_t* arena);

// flags for allocation routines below
#define PMM_ALLOC_FLAG_ANY (0x0)    // no restrictions on which arena to allocate from
#define PMM_ALLOC_FLAG_LO_MEM (0x1) // allocate only from arenas marked LO_MEM

// Allocate count pages of physical memory, adding to the tail of the passed list.
// The list must be initialized.
// Returns count, or 0, allocating nothing, if fewer pages are free; that is not
// reported as an allocation failure.
size_t pmm_alloc_pages(size_t count, uint alloc_flags, list_node* list);

// Allocate a single page of physical memory.
vm_page_t* pmm_alloc_page(uint alloc_flags, paddr_t* pa);

// Allocate a specific range of physical pages, adding to the tail of the passed list.
// Returns the number of pages allocated.
size_t pmm_alloc_range(paddr_t address, size_t count, list_node* list);

// Allocate a run of contiguous pages, aligned on log2 byte boundary (0-31)
// If the optional physical address pointer is passed, return the address.
// If the optional list is passed, append the allocate page structures to the tail of the list.
size_t pmm_alloc_contiguous(size_t count, uint alloc_flags, uint8_t align_log2, paddr_t* pa,
                            list_node* list);

// Free a list of physical pages.
// Returns the number of pages freed.
size_t pmm_free(list_node* list);

// Free a single page.
size_t pmm_free_page(vm_page_t* page);

// Return count of unallocated physical pages in system.
uint64_t pmm_count_free_pages();

#ifdef __cplusplus
class Event;

// Sets |event| to be signaled once the number of free pages goes below
// |free_lower_bound| or above |free_upper_bound|, or on the first allocation
// that fails for want of free pages, whichever comes first. The event is
// signaled once and then forgotten; one event is set at a time, and setting
// another replaces it. Returns false, setting nothing, if the number of free
// pages is outside the bounds already: the caller should recalculate the bounds
// and try again. As upstream's pmm_set_free_memory_signal, without its delayed
// allocations.
bool pmm_set_free_memory_signal(uint64_t free_lower_bound, uint64_t free_upper_bound,
                                Event* event);

// True once an allocation has failed for want of free pages.
bool pmm_has_alloc_failed_no_mem();

// As pmm_has_alloc_failed_no_mem, but clears the failure, so that the next one
// is reported, and signals a set event, anew. Upstream keeps the failure for
// good: with its default OOM behavior, a reboot, nothing comes after it.
bool pmm_take_alloc_failed_no_mem();
#endif

// Return amount of physical memory in system, in bytes.
uint64_t pmm_count_total_bytes();

// Counts the number of pages in every state. For every page in every arena,
// increments the corresponding VM_PAGE_STATE_*-indexed entry of
// |state_count|. Does not zero out the entries first.
void pmm_count_total_states(size_t state_count[VM_PAGE_STATE_COUNT_]);

// virtual to physical
paddr_t vaddr_to_paddr(const void* va);

// paddr to vm_page_t
vm_page_t* paddr_to_vm_page(paddr_t addr);

// Forward declaration of the page queues; defined in vm/page_queues.h. The VM
// classifies pages by age for reclamation through the global PageQueues
// singleton, and its accessor is here (mirroring the pmm C accessors above), so
// that pmm.h consumers need not pull in the full page_queues.h.
class PageQueues;

// Returns the global page queues instance. Without the user pager it is
// inline, returning the object in page_queues_disabled.cpp, so that the calls
// through it compile away; the PageQueues methods are inline in
// vm/page_queues.h then too.
#if WITH_USER_PAGER
PageQueues& pmm_page_queues();
#else
extern PageQueues g_page_queues_disabled;
inline PageQueues& pmm_page_queues() { return g_page_queues_disabled; }
#endif
