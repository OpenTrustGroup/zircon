// Copyright 2016 The Fuchsia Authors
// Copyright (c) 2014 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <fbl/algorithm.h>
#include <ktl/atomic.h>
#include <list.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <zircon/compiler.h>

enum vm_page_state {
    VM_PAGE_STATE_FREE,
    VM_PAGE_STATE_ALLOC,
    VM_PAGE_STATE_OBJECT,
    VM_PAGE_STATE_WIRED,
    VM_PAGE_STATE_HEAP,
    VM_PAGE_STATE_MMU,   // allocated to serve arch-specific mmu purposes
    VM_PAGE_STATE_IOMMU, // allocated for platform-specific iommu structures

    VM_PAGE_STATE_COUNT_
};

#define VM_PAGE_STATE_BITS 3
static_assert((1u << VM_PAGE_STATE_BITS) >= VM_PAGE_STATE_COUNT_, "");

#define VM_PAGE_PAGER_DIRTY (1 << 0)
#define VM_PAGE_PAGER_CLEANING (1 << 1)

// Upstream tracks a pager-backed page's writeback state with a three-valued
// DirtyState enum. The 2018 port encodes the same three states in the two flag
// bits above: Clean is neither bit set, Dirty is VM_PAGE_PAGER_DIRTY alone, and
// AwaitingClean is both bits, meaning the page was dirty and a writeback over it
// is in flight. See vm_page_is_dirty() below for why the distinction matters.

// Forward declaration for the pager-backed page backlink. The 2018 VM has no
// VmCowPages, so a page's owner backlink is the VmObjectPaged directly (upstream
// stores a VmCowPages backlink here).
class VmObjectPaged;

// core per page structure allocated at pmm arena creation time
typedef struct vm_page {
    // The link comes first, outside the union, in either configuration; that is where it was
    // before the pager came. With the pager it also has to: a pager-backed page is queued and
    // object-owned at the same time, as the page queues thread a resident page onto an age or
    // eviction queue while it still carries the owner backlink below.
    struct list_node queue_node;
    paddr_t paddr_priv; // use paddr() accessor

    struct {
        uint32_t flags : 8;
        uint32_t state : VM_PAGE_STATE_BITS;
    };

    union {
        struct {
#define VM_PAGE_OBJECT_PIN_COUNT_BITS 5
#define VM_PAGE_OBJECT_MAX_PIN_COUNT ((1ul << VM_PAGE_OBJECT_PIN_COUNT_BITS) - 1)

            uint8_t pin_count : VM_PAGE_OBJECT_PIN_COUNT_BITS;
            // Sticky ZX_VMO_OP_ALWAYS_NEED hint: prefer to keep this page resident;
            // eviction skips it unless overridden under memory pressure.
            uint8_t always_need : 1;

            // Current PageQueues bucket (a PageQueue enum value). Updated as the page
            // ages / is hinted; read to select eviction candidates. Stored as an
            // atomic byte because the page queues update and read it both under the
            // page-queues lock and on a lockless path (MarkAccessedDeferredCount),
            // matching upstream which holds this in an atomic. 2018 lacks
            // std::atomic_ref, so this is a full ktl::atomic (== fbl::atomic) member;
            // it is 1 byte like the plain uint8_t it replaces, so the layout is
            // unchanged.
            ktl::atomic<uint8_t> page_queue_priv;

#if WITH_USER_PAGER
            // Backlink to the owning VmObjectPaged and the page's offset within it.
            // Set when the page is inserted into a pager-backed VMO's page list; the
            // page queues / evictor use it to locate and reclaim the page. Upstream
            // stores a VmCowPages backlink here; 2018 has no VmCowPages, so this is the
            // VmObjectPaged directly. Null for pages not owned by a paged VMO.
            VmObjectPaged* object_priv;
            uint64_t page_offset_priv;

            // Accessors mirroring upstream's vm_page.object surface.
            VmObjectPaged* get_object() const { return object_priv; }
            void set_object(VmObjectPaged* obj) { object_priv = obj; }
            void clear_object() {
                object_priv = nullptr;
                page_offset_priv = 0;
            }
            uint64_t get_page_offset() const { return page_offset_priv; }
            void set_page_offset(uint64_t offset) { page_offset_priv = offset; }
#else
            // Without the pager no page belongs to a pager-backed VMO and the page queues,
            // the backlink's only writer, are not built, so there is no owner to record.
            // The accessors stay so that their callers need no conditionals.
            VmObjectPaged* get_object() const { return nullptr; }
            void set_object(VmObjectPaged* obj) {}
            void clear_object() {}
            uint64_t get_page_offset() const { return 0; }
            void set_page_offset(uint64_t offset) {}
#endif
            // Returns a reference to the atomic queue index so callers can use the
            // full atomic surface (load/store/exchange/compare_exchange_weak). The
            // const overload returns a const reference; loads on it must use the
            // const load() overload.
            ktl::atomic<uint8_t>& get_page_queue_ref() { return page_queue_priv; }
            const ktl::atomic<uint8_t>& get_page_queue_ref() const { return page_queue_priv; }
        } object; // attached to a vm object
    };

    // helper routines
    bool is_free() const {
        return state == VM_PAGE_STATE_FREE;
    }

    void dump() const;

    // return the physical address
    // future plan to store in a compressed form
    paddr_t paddr() const { return paddr_priv; }
} vm_page_t;

// assert that the page structure isn't growing uncontrollably.
#if WITH_USER_PAGER
// Grown from 0x20 to hold the pager-backed backlink and offset the page queues need.
static_assert(sizeof(vm_page) == 0x38, "");
#else
// Without the pager the page keeps the size and field offsets it had before the pager came; the
// pin count is still the union's first byte, and the hint bit and queue byte fit in its padding.
static_assert(sizeof(vm_page) == 0x20, "");
static_assert(offsetof(vm_page, queue_node) == 0x0, "");
static_assert(offsetof(vm_page, paddr_priv) == 0x10, "");
static_assert(offsetof(vm_page, object) == 0x1c, "");
#endif

// helpers
const char* page_state_to_string(unsigned int state);

// Returns true if the page is Dirty, that is, it holds modifications the pager
// has not been asked to write back yet. A page in AwaitingClean is deliberately
// excluded: a writeback over it is already in flight, so a further write must
// trap and dirty the page again rather than be silently folded into the
// writeback in progress and lost when it ends. Callers that only need to know
// whether a page holds content the pager has not stored yet -- dirty range
// enumeration, eviction, the DONT_NEED hint -- should keep testing
// VM_PAGE_PAGER_DIRTY directly, since both states carry it.
inline bool vm_page_is_dirty(const vm_page_t* page) {
    return (page->flags & VM_PAGE_PAGER_DIRTY) && !(page->flags & VM_PAGE_PAGER_CLEANING);
}
