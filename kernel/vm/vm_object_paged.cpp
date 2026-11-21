// Copyright 2016 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include "vm/vm_object_paged.h"

#include "vm_priv.h"

#include <arch/ops.h>
#include <assert.h>
#include <err.h>
#include <fbl/alloc_checker.h>
#include <fbl/auto_call.h>
#include <fbl/auto_lock.h>
#include <inttypes.h>
#include <ktl/move.h>
#include <lib/console.h>
#include <stdlib.h>
#include <string.h>
#include <trace.h>
#include <vm/fault.h>
#include <vm/page_queues.h>
#include <vm/physmap.h>
#include <vm/vm.h>
#include <vm/vm_address_region.h>
#include <zircon/types.h>

using fbl::AutoLock;

#define LOCAL_TRACE MAX(VM_GLOBAL_TRACE, 0)

namespace {

void ZeroPage(paddr_t pa) {
    void* ptr = paddr_to_physmap(pa);
    DEBUG_ASSERT(ptr);

    arch_zero_page(ptr);
}

void ZeroPage(vm_page_t* p) {
    paddr_t pa = p->paddr();
    ZeroPage(pa);
}

void InitializeVmPage(vm_page_t* p) {
    DEBUG_ASSERT(p->state == VM_PAGE_STATE_ALLOC);
    p->state = VM_PAGE_STATE_OBJECT;
    p->flags = 0;
    p->object.pin_count = 0;
    p->object.always_need = 0;
    // Not yet owned by a VMO or tracked by the page queues.
    p->object.clear_object();
    // page_queue_priv is now a ktl::atomic (see vm/page.h); assign via store().
    p->object.page_queue_priv.store(0);
}

// round up the size to the next page size boundary and make sure we dont wrap
zx_status_t RoundSize(uint64_t size, uint64_t* out_size) {
    *out_size = ROUNDUP_PAGE_SIZE(size);
    if (*out_size < size)
        return ZX_ERR_OUT_OF_RANGE;

    // there's a max size to keep indexes within range
    if (*out_size > VmObjectPaged::MAX_SIZE)
        return ZX_ERR_OUT_OF_RANGE;

    return ZX_OK;
}

} // namespace

VmObjectPaged::VmObjectPaged(uint32_t pmm_alloc_flags, uint64_t size, fbl::RefPtr<VmObject> parent,
                             bool is_contiguous, fbl::RefPtr<PageSource> page_source, bool resizable)
    : VmObject(fbl::move(parent)), size_(size), pmm_alloc_flags_(pmm_alloc_flags),
      is_contiguous_(is_contiguous), resizable_(resizable), page_source_(fbl::move(page_source)) {
    LTRACEF("%p\n", this);

    DEBUG_ASSERT(IS_PAGE_ALIGNED(size_));
}

VmObjectPaged::~VmObjectPaged() {
    canary_.Assert();

    LTRACEF("%p\n", this);

    // Avoid empty page-list teardown on deep COW clone destruction in 2018.
    if (!page_list_.IsEmpty()) {
        page_list_.ForEveryPage(
            [this](const VmPageOrMarker* p, uint64_t off) {
                if (!p->IsPage()) {
                    return ZX_ERR_NEXT;
                }
                if (this->is_contiguous()) {
                    p->Page()->object.pin_count--;
                }
                ASSERT(p->Page()->object.pin_count == 0);
                return ZX_ERR_NEXT;
            });

        // free all of the pages attached to us
        page_list_.FreeAllPages();
    }

    // As upstream's VmCowPages does, close the page source only now that the VMO is going away,
    // rather than when its last handle closes: a mapping or a clone can keep the VMO alive past
    // that, and faults through it still need the pager. The pager is told the VMO is complete
    // here, unless a detach has told it already. Close after freeing the pages, as upstream does.
    // A detached source is closed here too, as upstream's is.
    if (page_source_) {
        page_source_->Close();
    }
}

zx_status_t VmObjectPaged::Create(uint32_t pmm_alloc_flags, uint64_t size, fbl::RefPtr<VmObject>* obj) {
    // make sure size is page aligned
    zx_status_t status = RoundSize(size, &size);
    if (status != ZX_OK)
        return status;

    fbl::AllocChecker ac;
    auto vmo = fbl::AdoptRef<VmObject>(new (&ac) VmObjectPaged(pmm_alloc_flags, size, nullptr,
                                                               false /* is_contiguous */));
    if (!ac.check())
        return ZX_ERR_NO_MEMORY;

    *obj = fbl::move(vmo);

    return ZX_OK;
}

zx_status_t VmObjectPaged::CreateContiguous(uint32_t pmm_alloc_flags, uint64_t size,
                                            uint8_t alignment_log2, fbl::RefPtr<VmObject>* obj) {
    DEBUG_ASSERT(alignment_log2 < sizeof(uint64_t) * 8);
    // make sure size is page aligned
    zx_status_t status = RoundSize(size, &size);
    if (status != ZX_OK) {
        return status;
    }

    fbl::AllocChecker ac;
    auto vmo = fbl::AdoptRef<VmObject>(new (&ac) VmObjectPaged(pmm_alloc_flags, size, nullptr,
                                                               true /* is_contiguous */));
    if (!ac.check()) {
        return ZX_ERR_NO_MEMORY;
    }

    if (size == 0) {
        *obj = fbl::move(vmo);
        return ZX_OK;
    }

    // allocate the pages
    list_node page_list;
    list_initialize(&page_list);

    size_t num_pages = size / PAGE_SIZE;
    size_t allocated = pmm_alloc_contiguous(num_pages, pmm_alloc_flags, alignment_log2, nullptr, &page_list);
    if (allocated != num_pages) {
        LTRACEF("failed to allocate enough pages (asked for %zu, got %zu)\n", num_pages, allocated);
        pmm_free(&page_list);
        return ZX_ERR_NO_MEMORY;
    }
    auto cleanup_phys_pages = fbl::MakeAutoCall([&page_list]() {
        pmm_free(&page_list);
    });

    DEBUG_ASSERT(list_length(&page_list) == allocated);

    // add them to the appropriate range of the object
    VmObjectPaged* vmop = static_cast<VmObjectPaged*>(vmo.get());
    for (uint64_t off = 0; off < size; off += PAGE_SIZE) {
        vm_page_t* p = list_remove_head_type(&page_list, vm_page_t, queue_node);
        ASSERT(p);

        InitializeVmPage(p);

        // TODO: remove once pmm returns zeroed pages
        ZeroPage(p);

        // We don't need thread-safety analysis here, since this VMO has not
        // been shared anywhere yet.
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS {
            status = vmop->page_list_.AddPage(p, off);
        }();
        if (status != ZX_OK) {
            return status;
        }

        // The page is now resident in this contiguous VMO's page_list_. This VMO is
        // anonymous (no page_source_), so classify it into the unswappable queue. The
        // pin below does not change queue membership; the page stays in the queue
        // until it is freed in the destructor.
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS {
            vmop->AddPageToPageQueuesLocked(p, off);
        }();

        // Mark the pages as pinned, so they can't be physically rearranged
        // underneath us.
        p->object.pin_count++;
    }

    cleanup_phys_pages.cancel();
    *obj = fbl::move(vmo);
    return ZX_OK;
}

// Adapted from upstream VmObjectPaged::CreateExternal. The 2018 tree has no
// VmCowPages, so this builds the page-source-backed VMO directly. Only
// ZX_VMO_RESIZABLE is an option of the VMO itself; ZX_VMO_TRAP_DIRTY is taken by
// the page source, which the dirty tracking below asks through
// ShouldTrapDirtyTransitions().
zx_status_t VmObjectPaged::CreateExternal(fbl::RefPtr<PageSource> src, uint32_t options, uint64_t size,
                                          fbl::RefPtr<VmObjectPaged>* obj) {
    // 2018 supports the resizable opt-in for pager-backed VMOs; other option
    // bits (e.g. ZX_VMO_TRAP_DIRTY) remain unhandled here.
    if (options & ~(ZX_VMO_RESIZABLE | ZX_VMO_TRAP_DIRTY))
        return ZX_ERR_INVALID_ARGS;
    const bool resizable = (options & ZX_VMO_RESIZABLE) != 0;

    // make sure size is page aligned
    zx_status_t status = RoundSize(size, &size);
    if (status != ZX_OK)
        return status;

    fbl::AllocChecker ac;
    auto vmo = fbl::AdoptRef<VmObjectPaged>(new (&ac) VmObjectPaged(
        PMM_ALLOC_FLAG_ANY, size, nullptr, false /* is_contiguous */, fbl::move(src), resizable));
    if (!ac.check())
        return ZX_ERR_NO_MEMORY;

    // Start the kernel-supplied zero range empty: every offset in the VMO is the pager's to
    // supply. Only growing the VMO opens a range up, since the boundary does not follow the
    // size upwards.
    if (vmo->is_source_preserving_page_content()) {
        AutoLock a(&vmo->lock_);
        vmo->supply_zero_offset_ = size;
    }

    *obj = fbl::move(vmo);

    return ZX_OK;
}

// Adapted from VmCowPages::TakePagesLocked (upstream). Operates on this VMO's own
// page_list_ and omits the loaned-page and page-queue handling of upstream.
zx_status_t VmObjectPaged::TakePages(uint64_t offset, uint64_t len, VmPageSpliceList* pages) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    AutoLock al(&lock_);

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    if (parent_ || page_source_ || !children_list_.is_empty()) {
        return ZX_ERR_BAD_STATE;
    }

    if (AnyPagesPinnedLocked(offset, len)) {
        return ZX_ERR_BAD_STATE;
    }

    *pages = page_list_.TakePages(offset, len);

    // unmap all of the pages in this range on all the mapping regions
    RangeChangeUpdateLocked(offset, len);

    return ZX_OK;
}

// The supply loop is ported near-verbatim from VmCowPages::SupplyPagesLocked
// (upstream). Dirty-state tracking and loaned-page borrowing are absent in 2018
// (see the [PORT-BLOCKED] note in the loop).
zx_status_t VmObjectPaged::SupplyPages(uint64_t offset, uint64_t len, VmPageSpliceList* pages) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    fbl::AutoLock guard(&lock_);

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    if (zx_status_t status = CheckPageSourceAttachedLocked()) {
        return status;
    }

    uint64_t end = offset + len;

    list_node freed_list;
    list_initialize(&freed_list);

    // [new_pages_start, new_pages_start + new_pages_len) tracks the current run of
    // consecutive new pages added to this vmo.
    uint64_t new_pages_start = offset;
    uint64_t new_pages_len = 0;
    zx_status_t status = ZX_OK;
    while (!pages->IsDone()) {
        VmPageOrMarker src_page = pages->Pop();

        // The pager API does not allow the source VMO of supply pages to have a page source, so we
        // can assume that any empty pages are zeroes and insert explicit markers here. We need to
        // insert explicit markers to actually resolve the pager fault.
        if (src_page.IsEmpty()) {
            src_page = VmPageOrMarker::Marker();
        }

        // [PORT-BLOCKED] Dirty-state tracking (UpdateDirtyStateLocked / DirtyState::Clean) and
        // loaned-page borrowing (can_borrow_locked, pmm page borrowing) are absent in 2018, so the
        // page is added as supplied.

        // Dirty state does exist now, kept in the page flags, and a page coming from the aux VMO
        // can carry it: a write that finds a page already there marks it dirty, pager-backed or
        // not. Upstream supplies every page Clean, so drop that state rather than handing the
        // pager a page it would never be asked to dirty.
        if (src_page.IsPage()) {
            vm_page_t* page = src_page.Page();
            page->flags = static_cast<uint8_t>(page->flags &
                                               ~(VM_PAGE_PAGER_DIRTY | VM_PAGE_PAGER_CLEANING));
        }

        // We only want to populate offsets that have true absence of content, so do not overwrite
        // anything in the page list.
        status = AddPageLocked(&src_page, offset, CanOverwriteContent::None, nullptr,
                               /*do_range_update=*/false);

        if (status == ZX_OK) {
            new_pages_len += PAGE_SIZE;
        } else {
            if (src_page.IsPage()) {
                vm_page_t* page = src_page.ReleasePage();
                DEBUG_ASSERT(!list_in_list(&page->queue_node));
                list_add_tail(&freed_list, &page->queue_node);
            }

            if (likely(status == ZX_ERR_ALREADY_EXISTS)) {
                status = ZX_OK;

                // We hit the end of a run of absent pages, so notify the page source
                // of any new pages that were added and reset the tracking variables.
                if (new_pages_len) {
                    RangeChangeUpdateLocked(new_pages_start, new_pages_len);
                    page_source_->OnPagesSupplied(new_pages_start, new_pages_len);
                }
                new_pages_start = offset + PAGE_SIZE;
                new_pages_len = 0;
            } else {
                break;
            }
        }
        offset += PAGE_SIZE;

        DEBUG_ASSERT(new_pages_start + new_pages_len <= end);
    }
    if (new_pages_len) {
        RangeChangeUpdateLocked(new_pages_start, new_pages_len);
        page_source_->OnPagesSupplied(new_pages_start, new_pages_len);
    }

    if (!list_is_empty(&freed_list)) {
        pmm_free(&freed_list);
    }

    return status;
}

// Adapted from VmCowPages::FailPageRequestsLocked (upstream): forwards the range
// failure to the page source. The error-status validation upstream does at higher
// layers is handled by the caller in 2018.
zx_status_t VmObjectPaged::FailPageRequests(uint64_t offset, uint64_t len, zx_status_t error_status) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    fbl::AutoLock guard(&lock_);

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    if (!page_source_) {
        return ZX_ERR_NOT_SUPPORTED;
    }
    // As upstream, a detached VMO has no requests left to fail.
    if (page_source_->is_detached()) {
        return ZX_ERR_BAD_STATE;
    }

    page_source_->OnPagesFailed(offset, len, error_status);
    return ZX_OK;
}

// Adapted from VmCowPages::DirtyPagesLocked (upstream). 2018 has no VmPageOrMarker
// gap iteration or DirtyState machine, so it marks resident pages with the
// VM_PAGE_PAGER_DIRTY flag and tracks the supplied boundary via supply_zero_offset_.
zx_status_t VmObjectPaged::DirtyPages(uint64_t offset, uint64_t len) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    fbl::AutoLock guard(&lock_);

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    if (zx_status_t status = CheckPageSourceAttachedLocked()) {
        return status;
    }

    if (!page_source_->ShouldTrapDirtyTransitions()) {
        return ZX_ERR_NOT_SUPPORTED;
    }

    // The page list has since gained VmPageOrMarker slots and gap iteration. The live walk after
    // the block still differs from it: it turns markers into pages for the write to land in, and
    // the range beyond supply_zero_offset_ is filled with dirty pages rather than skipped.
    // [PORT-BLOCKED] VmPageOrMarker and gap iteration missing in 2018.
    /*
    uint64_t new_dirty_start = offset;
    uint64_t new_dirty_len = 0;
    page_list_.ForEveryPageAndGapInRange(
        [&new_dirty_start, &new_dirty_len, this](const VmPageOrMarker* p, uint64_t off) {
            // This is a clean page which is transitioning to dirty.
            if (p->IsPage() && !p->Page()->object.dirty) {
                p->Page()->object.dirty = 1;
                new_dirty_len += PAGE_SIZE;
                return ZX_ERR_NEXT;
            }
            // This is a marker or a page that is already dirty. End the run of new dirty pages (if
            // any), and signal the page source. Reset the range trackers.
            if (new_dirty_len > 0) {
                page_source_->OnPagesDirtied(new_dirty_start, new_dirty_len);
            }
            new_dirty_start = off + PAGE_SIZE;
            new_dirty_len = 0;
            return ZX_ERR_NEXT;
        },
        [&new_dirty_start, &new_dirty_len, this](uint64_t start, uint64_t end) {
            // End the run of new dirty pages (if any), and signal the page source. Reset the range
            // trackers.
            if (new_dirty_len > 0) {
                page_source_->OnPagesDirtied(new_dirty_start, new_dirty_len);
            }
            new_dirty_start = end;
            new_dirty_len = 0;
            return ZX_ERR_NEXT;
        },
        offset, offset + len);

    // Signal the last run of new dirty pages, if any.
    if (new_dirty_len > 0) {
        page_source_->OnPagesDirtied(new_dirty_start, new_dirty_len);
    }
    */

    uint64_t end = offset + len;

    // A marker is a zero page the pager supplied and still owns as zeroes. The pager has now
    // taken the range on for writing, so give it a real page for the write to land in; the loop
    // below then marks that page dirty along with everything else.
    if (offset < supply_zero_offset_) {
        const uint64_t marker_end = fbl::min(end, supply_zero_offset_);
        bool added = false;
        zx_status_t status = ZX_OK;
        for (uint64_t off = offset; off < marker_end && status == ZX_OK; off += PAGE_SIZE) {
            const VmPageOrMarker* slot = page_list_.Lookup(off);
            if (!slot || !slot->IsMarker()) {
                continue;
            }
            status = AddZeroPageLocked(off, false);
            added |= status == ZX_OK;
        }
        // As below, drop stale translations once for the range rather than once per page.
        if (added) {
            RangeChangeUpdateLocked(offset, marker_end - offset);
        }
        if (status != ZX_OK) {
            return status;
        }
    }

    // A gap at or beyond supply_zero_offset_ is a range the kernel would supply as zeroes. The
    // pager has now taken it on, so give it a real page, which the loop below then marks dirty
    // along with everything else. Without this the write that raised the request would find a
    // gap again and trap a second time, and the range would go on being reported as implicitly
    // zero after the pager had already been told it was dirty.
    if (supply_zero_offset_ < end) {
        // Drop stale translations once for the whole range rather than once per page, which
        // would walk every mapping for each page added.
        const uint64_t fill_start = fbl::max(offset, supply_zero_offset_);
        bool added = false;
        for (uint64_t off = fill_start; off < end; off += PAGE_SIZE) {
            if (page_list_.GetPage(off)) {
                continue;
            }
            zx_status_t status = AddZeroPageLocked(off, false);
            if (status != ZX_OK) {
                if (added) {
                    RangeChangeUpdateLocked(fill_start, off - fill_start);
                }
                // The loop below, which is what marks these pages dirty, no longer runs. A
                // committed clean page beyond the boundary would break the rule the enumeration
                // relies on, and TryAdvanceSupplyZeroOffsetLocked would then move the boundary
                // over it and stop reporting it at all.
                for (uint64_t done = fill_start; done < off; done += PAGE_SIZE) {
                    vm_page_t* dirty_page = page_list_.GetPage(done);
                    if (dirty_page) {
                        MarkPageDirtyLocked(dirty_page, done);
                    }
                }
                // Tell the source, as the loop below would have. A retry finds these pages
                // already dirty and does not report them again, so a DIRTY request waiting on
                // them would otherwise never be resolved.
                if (off > fill_start) {
                    page_source_->OnPagesDirtied(fill_start, off - fill_start);
                }
                return status;
            }
            added = true;
        }
        if (added) {
            RangeChangeUpdateLocked(fill_start, end - fill_start);
        }
    }

    // Mark all existing pages in the range as dirty. The markers have been turned into pages
    // above, so a slot that is still empty is unsupplied.
    uint64_t new_dirty_start = offset;
    uint64_t new_dirty_len = 0;
    auto flush_new_dirty = [&new_dirty_start, &new_dirty_len, this]() {
        if (new_dirty_len > 0) {
            page_source_->OnPagesDirtied(new_dirty_start, new_dirty_len);
            new_dirty_len = 0;
        }
    };
    page_list_.ForEveryPageInRange(
        [&new_dirty_start, &new_dirty_len, &flush_new_dirty, this](VmPageOrMarker* slot,
                                                                   uint64_t off)
            TA_NO_THREAD_SAFETY_ANALYSIS {
            if (off != new_dirty_start + new_dirty_len) {
                flush_new_dirty();
                new_dirty_start = off;
            }

            vm_page_t* p = slot->IsPage() ? slot->Page() : nullptr;
            if (!p || vm_page_is_dirty(p)) {
                flush_new_dirty();
                new_dirty_start = off + PAGE_SIZE;
                return ZX_ERR_NEXT;
            }

            // A page in AwaitingClean falls through to here and becomes Dirty again,
            // because clearing VM_PAGE_PAGER_CLEANING below takes it out of the
            // writeback in flight. Otherwise the matching WritebackEnd would clean it
            // and the write that raised this dirty request would be lost.
            MarkPageDirtyLocked(p, off);
            new_dirty_len += PAGE_SIZE;
            return ZX_ERR_NEXT;
        },
        offset, end);
    flush_new_dirty();
    return ZX_OK;
}

zx_status_t VmObjectPaged::AddZeroPageLocked(uint64_t offset, bool do_range_update,
                                             list_node* free_list) {
    DEBUG_ASSERT(lock_.IsHeld());
    DEBUG_ASSERT(!page_list_.GetPage(offset));

    // Take the page from |free_list| when the caller has allocated ahead, as a commit does,
    // so that a marker costs one page rather than the preallocated one plus another.
    paddr_t pa;
    vm_page_t* p = nullptr;
    if (free_list) {
        p = list_remove_head_type(free_list, vm_page_t, queue_node);
        if (p) {
            pa = p->paddr();
        }
    }
    if (!p) {
        p = pmm_alloc_page(pmm_alloc_flags_, &pa);
    }
    if (!p) {
        return ZX_ERR_NO_MEMORY;
    }

    InitializeVmPage(p);
    ZeroPage(pa);

    // if ARM and not fully cached, clean/invalidate the page after zeroing it
#if ARCH_ARM64
    if (cache_policy_ != ARCH_MMU_FLAG_CACHED) {
        arch_clean_invalidate_cache_range((addr_t)paddr_to_physmap(pa), PAGE_SIZE);
    }
#endif

    // Zero permits displacing a marker, the zero content this real page now stands in for, as
    // well as filling an empty slot.
    VmPageOrMarker content = VmPageOrMarker::Page(p);
    zx_status_t status = AddPageLocked(&content, offset, CanOverwriteContent::Zero, nullptr,
                                       /*do_range_update=*/false);
    if (status != ZX_OK) {
        content.ReleasePage();
        pmm_free_page(p);
        return status;
    }

    // A mapping may already cover this offset with the shared zero page from an earlier read
    // fault, so drop the old translation and let the next access fault on the new page.
    if (do_range_update) {
        RangeChangeUpdateLocked(offset, PAGE_SIZE);
    }
    return ZX_OK;
}

void VmObjectPaged::TryAdvanceSupplyZeroOffsetLocked(uint64_t start_offset, uint64_t end_offset) {
    DEBUG_ASSERT(lock_.IsHeld());
    DEBUG_ASSERT(IS_PAGE_ALIGNED(start_offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(end_offset));

    if (supply_zero_offset_ < start_offset || supply_zero_offset_ >= end_offset) {
        return;
    }

    uint64_t new_zero_offset = supply_zero_offset_;
    page_list_.ForEveryPageAndGapInRange(
        [&new_zero_offset](auto*, uint64_t) {
            new_zero_offset += PAGE_SIZE;
            return ZX_ERR_NEXT;
        },
        [](uint64_t, uint64_t) {
            // The first gap is where the kernel-supplied zeroes resume. Stop there.
            return ZX_ERR_STOP;
        },
        supply_zero_offset_, end_offset);

    supply_zero_offset_ = new_zero_offset;
}

// Adapted from VmCowPages::EnumerateDirtyRangesLocked (upstream). Below
// supply_zero_offset_ only a page marked dirty is dirty, a marker being clean
// zeroes; the range beyond it is the kernel's zeroes and implicitly dirty.
zx_status_t VmObjectPaged::EnumerateDirtyRanges(uint64_t offset, uint64_t len,
                                                DirtyRangeEnumerateFunction&& dirty_range_fn) {
    canary_.Assert();
    fbl::AutoLock guard(&lock_);

    if (zx_status_t status = CheckPageSourceLocked()) {
        return status;
    }
    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    const uint64_t start_offset = ROUNDDOWN(offset, PAGE_SIZE);
    const uint64_t end_offset = ROUNDUP(offset + len, PAGE_SIZE);

    // Enumerate the dirty pages up to supply_zero_offset_ and treat the rest as implicitly dirty.

    // Pull the boundary forward over anything committed right after it first. That lets a page
    // written beyond the boundary join the dirty range that ends at it, which is what the caller
    // expects to see -- one range, not one on each side of an invisible internal boundary.
    TryAdvanceSupplyZeroOffsetLocked(start_offset, end_offset);

    uint64_t dirty_start = 0;
    uint64_t dirty_len = 0;
    bool in_dirty_range = false;

    // |dirty_range_fn| follows the enumeration protocol: it returns ZX_ERR_NEXT to ask for the
    // next range, ZX_ERR_STOP to end enumeration successfully, and any other error to abort.
    // |flush_range| translates that into a plain status so the protocol codes are not mistaken
    // for failures, and records an early stop in |stopped| for the callers below.
    bool stopped = false;
    auto flush_range = [&](uint64_t off, uint64_t r_len, bool is_zero) -> zx_status_t {
        if (r_len == 0 || stopped) {
            return ZX_OK;
        }
        zx_status_t status = dirty_range_fn(off, r_len, is_zero);
        if (status == ZX_ERR_STOP) {
            stopped = true;
            return ZX_OK;
        }
        if (status == ZX_ERR_NEXT) {
            return ZX_OK;
        }
        return status;
    };

    uint64_t current = start_offset;
    if (current < supply_zero_offset_) {
        uint64_t range_end = (supply_zero_offset_ < end_offset) ? supply_zero_offset_ : end_offset;
        zx_status_t status = page_list_.ForEveryPageInRange(
            [&](VmPageOrMarker* slot, uint64_t off) {
                // Before supply_zero_offset_ a marker stands for content the pager already
                // holds as zero, so it is clean and does not join a dirty range.
                bool is_dirty = slot->IsPage() && (slot->Page()->flags & VM_PAGE_PAGER_DIRTY) != 0;
                if (is_dirty) {
                    if (in_dirty_range) {
                        if (off == dirty_start + dirty_len) {
                            dirty_len += PAGE_SIZE;
                        } else {
                            zx_status_t st = flush_range(dirty_start, dirty_len, false);
                            if (st != ZX_OK) return st;
                            if (stopped) return ZX_ERR_STOP;
                            dirty_start = off;
                            dirty_len = PAGE_SIZE;
                        }
                    } else {
                        in_dirty_range = true;
                        dirty_start = off;
                        dirty_len = PAGE_SIZE;
                    }
                } else {
                    if (in_dirty_range) {
                        zx_status_t st = flush_range(dirty_start, dirty_len, false);
                        if (st != ZX_OK) return st;
                        if (stopped) return ZX_ERR_STOP;
                        in_dirty_range = false;
                        dirty_len = 0;
                    }
                }
                return ZX_ERR_NEXT;
            },
            current, range_end);

        if (status != ZX_OK) return status;
        current = range_end;
    }

    if (in_dirty_range) {
        zx_status_t st = flush_range(dirty_start, dirty_len, false);
        if (st != ZX_OK) return st;
        in_dirty_range = false;
        dirty_len = 0;
    }

    // The callback asked to stop, so there is no point walking the range past the boundary.
    if (stopped) {
        return ZX_OK;
    }

    if (current < end_offset) {
        // At and beyond supply_zero_offset_ the pager has to be told about everything, because
        // the kernel put it there rather than the pager: a committed page holds content the
        // pager has never stored, and a gap is a run of zeroes it still has to write back.
        // Report the gaps as zero so writeback can take a cheaper path over them.
        uint64_t committed_start = current;
        uint64_t committed_len = 0;
        zx_status_t status = page_list_.ForEveryPageAndGapInRange(
            [&](auto*, uint64_t off) {
                if (committed_len == 0) {
                    committed_start = off;
                }
                committed_len += PAGE_SIZE;
                return ZX_ERR_NEXT;
            },
            [&](uint64_t gap_start, uint64_t gap_end) -> zx_status_t {
                // The run of committed pages ends here, so report it before the gap itself.
                zx_status_t st = flush_range(committed_start, committed_len, false);
                if (st != ZX_OK) {
                    return st;
                }
                committed_len = 0;
                if (!stopped) {
                    st = flush_range(gap_start, gap_end - gap_start, true);
                    if (st != ZX_OK) {
                        return st;
                    }
                }
                return stopped ? ZX_ERR_STOP : ZX_ERR_NEXT;
            },
            current, end_offset);
        if (status != ZX_OK) {
            return status;
        }
        // Report a trailing run of committed pages, which no gap followed.
        return flush_range(committed_start, committed_len, false);
    }

    return ZX_OK;
}

// Upstream VmCowPages::WritebackBeginLocked. Writeback, and the dirty/clean state
// machine it drives, are unimplemented in 2018.
zx_status_t VmObjectPaged::WritebackBegin(uint64_t offset, uint64_t len) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    fbl::AutoLock guard(&lock_);

    if (zx_status_t status = CheckPageSourceLocked()) {
        return status;
    }

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    if (!page_source_->properties().is_preserving_page_content) {
        return ZX_ERR_NOT_SUPPORTED;
    }

    // Nothing at or beyond supply_zero_offset_ can be cleaned. The kernel, not the pager, is
    // what supplies that range, so the pager has to keep being told it is dirty; cleaning a
    // page there without moving the boundary past it would hide it from the next writeback.
    // TODO(OT-293): clean beyond the boundary by advancing it over each page cleaned.
    if (offset >= supply_zero_offset_) {
        return ZX_OK;
    }
    uint64_t end = fbl::min(offset + len, supply_zero_offset_);

    // Transition pages from Dirty to CLEANING. As upstream does, a pinned page stays Dirty for as
    // long as it is pinned: whoever pinned it may still be writing to it, so a writeback begun now
    // could not tell the pager that the page is clean. The pinned page stays in the Wired queue,
    // and is written back once it has been unpinned.
    page_list_.ForEveryPageInRange(
        [](VmPageOrMarker* slot, uint64_t off) {
            if (slot->IsPage() && (slot->Page()->flags & VM_PAGE_PAGER_DIRTY) &&
                slot->Page()->object.pin_count == 0) {
                // AwaitingClean stays in the Dirty queue, as upstream asserts.
                DEBUG_ASSERT(pmm_page_queues().DebugPageIsPagerBackedDirty(slot->Page()));
                slot->Page()->flags |= VM_PAGE_PAGER_CLEANING;
            }
            return ZX_ERR_NEXT;
        },
        offset, end);

    // Unmap the range to force re-faults, which will trigger the dirty trap
    // if a write happens while we're cleaning.
    RangeChangeUpdateLocked(offset, end - offset);

    return ZX_OK;
}

// Upstream VmCowPages::WritebackEndLocked. Unimplemented in 2018 (see
// WritebackBegin).
zx_status_t VmObjectPaged::WritebackEnd(uint64_t offset, uint64_t len) {
    canary_.Assert();

    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    fbl::AutoLock guard(&lock_);

    if (zx_status_t status = CheckPageSourceLocked()) {
        return status;
    }

    if (!InRange(offset, len, size_)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    // Match the range WritebackBegin was willing to start on; see the comment there.
    if (offset >= supply_zero_offset_) {
        return ZX_OK;
    }
    uint64_t end = fbl::min(offset + len, supply_zero_offset_);

    // Transition pages from CLEANING to Clean.
    page_list_.ForEveryPageInRange(
        [this](VmPageOrMarker* slot, uint64_t off) TA_NO_THREAD_SAFETY_ANALYSIS {
            if (slot->IsPage() && (slot->Page()->flags & VM_PAGE_PAGER_CLEANING)) {
                MarkPageCleanLocked(slot->Page(), off);
            }
            return ZX_ERR_NEXT;
        },
        offset, end);

    // Unmap to force re-faults and re-apply RO protection to the Clean pages.
    RangeChangeUpdateLocked(offset, end - offset);

    return ZX_OK;
}

// Adapted from VmCowPages::DetachSourceLocked (upstream): detaches the page source, which stays
// with the VMO, as upstream's does, until the destructor closes it, and removes the pages the
// pager does not still have to write back.
void VmObjectPaged::DetachSource() {
    canary_.Assert();

    fbl::AutoLock guard(&lock_);

    if (page_source_) {
        // A detached source fails every request for a missing page, so a later fault fails too.
        page_source_->Detach();
        if (size_ > 0) {
            // As upstream, remove the pages so that later faults on this VMO and its clones fail,
            // except the ones that are dirty or awaiting clean: the pager still has to write those
            // back, and can find them by querying the dirty ranges. A page of a source that does
            // not preserve content is never dirty tracked, so all of its pages go.
            //
            // Upstream asserts that nothing is pinned here, and a release build frees a pinned page
            // anyway. A pinned page belongs to whoever pinned it, a BTI or a CommitRangePinned
            // waiting on this pager, until it is unpinned. Freeing it would hand memory a device
            // may still use back to the pmm, and the unpin would then find no page and assert. Keep
            // the pinned pages as well; the unpin leaves them in the VMO, and the VMO's destructor
            // frees them.
            //
            // Unmap the whole range at once, even though some pages stay.
            RangeChangeUpdateLocked(0, size_);
            const bool dirty_tracked = is_source_preserving_page_content();
            list_node freed;
            list_initialize(&freed);
            page_list_.ForEveryPage([&freed, dirty_tracked](VmPageOrMarker* p, uint64_t off) {
                // A marker is a clean zero page. Replace it with an empty slot.
                if (p->IsMarker()) {
                    p->ReleaseMarker();
                    return ZX_ERR_NEXT;
                }
                DEBUG_ASSERT(p->IsPage());
                if (dirty_tracked && (p->Page()->flags & VM_PAGE_PAGER_DIRTY)) {
                    return ZX_ERR_NEXT;
                }
                if (p->Page()->object.pin_count != 0) {
                    return ZX_ERR_NEXT;
                }
                vm_page_t* page = p->ReleasePage();
                pmm_page_queues().RemoveIfQueued(page);
                list_add_tail(&freed, &page->queue_node);
                return ZX_ERR_NEXT;
            });
            pmm_free(&freed);
        }
    }
}

// The ancestors hold the same lock as this VMO, which clang's analysis
// cannot see through the parent pointers.
fbl::RefPtr<PageSource> VmObjectPaged::GetRootPageSourceLocked() const
    TA_NO_THREAD_SAFETY_ANALYSIS {
    auto vmo = this;
    while (vmo->parent_) {
        vmo = static_cast<const VmObjectPaged*>(vmo->parent_.get());
    }
    return vmo->page_source_;
}

zx_status_t VmObjectPaged::CloneCOW(uint64_t offset, uint64_t size, bool copy_name, fbl::RefPtr<VmObject>* clone_vmo) {
    LTRACEF("vmo %p offset %#" PRIx64 " size %#" PRIx64 "\n", this, offset, size);

    canary_.Assert();

    // make sure size is page aligned
    zx_status_t status = RoundSize(size, &size);
    if (status != ZX_OK)
        return status;

    fbl::AllocChecker ac;
    auto vmo = fbl::AdoptRef<VmObjectPaged>(new (&ac) VmObjectPaged(pmm_alloc_flags_, size, fbl::WrapRefPtr(this),
                                                                    false /* is_contiguous */));
    if (!ac.check())
        return ZX_ERR_NO_MEMORY;

    AutoLock a(&lock_);

    // The clone hangs off |this|, as it did before the pager port. Upstream lets a pager-backed
    // clone (its private pager copy, at least on write) skip ancestors with nothing of their own
    // in the range, but only in its hidden tree of pages; the clone stays |this|'s child. This
    // tree has no such tree, and moving the clone itself would leave |this| without the child,
    // so it does not skip any.

    // add the new VMO as a child before we do anything, since its
    // dtor expects to find it in its parent's child list
    AddChildLocked(vmo.get());

    // check that we're not uncached in some way
    if (cache_policy_ != ARCH_MMU_FLAG_CACHED) {
        return ZX_ERR_BAD_STATE;
    }

    // set the offset with the parent
    status = vmo->SetParentOffsetLocked(offset);
    if (status != ZX_OK)
        return status;

    // The clone sources pages from the parent only within the window it was cloned with, so that
    // growing the clone does not show more of |this| than the clone was given. Within it, an
    // anonymous clone follows |this| wherever its size goes, as ZX_VMO_CLONE_COPY_ON_WRITE
    // promises. A pager-backed clone has upstream's at-least-on-write guarantee instead: it sees
    // no more of |this| than |this| shows now, and a shrink of |this| cuts the window for good
    // (see OnParentResizeLocked).
    vmo->parent_limit_ = size;
    if (is_pager_backed()) {
        vmo->parent_limit_ = offset >= size_ ? 0 : fbl::min(size, size_ - offset);
    }

    if (copy_name)
        vmo->name_ = name_;

    *clone_vmo = fbl::move(vmo);

    return ZX_OK;
}

void VmObjectPaged::Dump(uint depth, bool verbose) {
    canary_.Assert();

    // This can grab our lock.
    uint64_t parent_id = parent_user_id();

    AutoLock a(&lock_);

    size_t count = 0;
    page_list_.ForEveryPage([&count](const VmPageOrMarker* p, uint64_t) {
        if (p->IsPage()) {
            count++;
        }
        return ZX_ERR_NEXT;
    });

    for (uint i = 0; i < depth; ++i) {
        printf("  ");
    }
    printf("vmo %p/k%" PRIu64 " size %#" PRIx64
           " pages %zu ref %d parent k%" PRIu64 "\n",
           this, user_id_, size_, count, ref_count_debug(), parent_id);

    if (verbose) {
        auto f = [depth](const VmPageOrMarker* p, uint64_t offset) {
            for (uint i = 0; i < depth + 1; ++i) {
                printf("  ");
            }
            if (p->IsMarker()) {
                printf("offset %#" PRIx64 " zero page marker\n", offset);
            } else {
                printf("offset %#" PRIx64 " page %p paddr %#" PRIxPTR "\n", offset, p->Page(),
                       p->Page()->paddr());
            }
            return ZX_ERR_NEXT;
        };
        page_list_.ForEveryPage(f);
    }
}

size_t VmObjectPaged::AllocatedPagesInRange(uint64_t offset, uint64_t len) const {
    canary_.Assert();
    AutoLock a(&lock_);
    uint64_t new_len;
    if (!TrimRange(offset, len, size_, &new_len)) {
        return 0;
    }
    size_t count = 0;
    // TODO: Figure out what to do with our parent's pages. If we're a clone,
    // page_list_ only contains pages that we've made copies of.
    page_list_.ForEveryPage(
        [&count, offset, new_len](const VmPageOrMarker* p, uint64_t off) {
            // A marker occupies a slot but owns no page, so it is not committed.
            if (p->IsPage() && off >= offset && off < offset + new_len) {
                count++;
            }
            return ZX_ERR_NEXT;
        });
    return count;
}

void VmObjectPaged::AddPageToPageQueuesLocked(vm_page_t* p, uint64_t offset, bool zero_fork) {
    // Only real object pages participate in the page queues. CreateFromROData jams
    // wired kernel pages directly into a VMO; those keep VM_PAGE_STATE_WIRED and must
    // not be classified (SetQueueBacklinkLocked asserts the page is an object page).
    if (p->state != VM_PAGE_STATE_OBJECT) {
        return;
    }
    // A page directly owned by a pager-backed VMO (this object holds the page_source_)
    // is evictable and gets a backlink so the evictor can find it. Pages in anonymous
    // VMOs, and local copy-on-write copies made from a pager-backed parent, are not
    // themselves pager-backed and go into the unswappable queue.
    if (page_source_) {
        pmm_page_queues().SetPagerBacked(p, this, offset);
    } else if (zero_fork && !is_contiguous_ && !has_pager_backlinks_locked()) {
        // The zero fork queue is a hint for the scanner and nothing else: the page is
        // unswappable either way, and the scanner revalidates the contents under this
        // VMO's lock before it dedups. A VMO the scanner refuses for good, contiguous or
        // holding the pager's own pages, keeps its pages out of the queue, as upstream
        // does; a clone of a pager-backed VMO owns its forks and queues them, as upstream's
        // does. Whether a VMO is mapped into the kernel can change, so that is left to the
        // scanner's check.
        pmm_page_queues().SetUnswappableZeroFork(p, this, offset);
    } else {
        pmm_page_queues().SetUnswappable(p);
    }
}

zx_status_t VmObjectPaged::HintRange(uint64_t offset, uint64_t len, EvictionHint hint) {
    canary_.Assert();

    uint64_t end_offset;
    if (add_overflow(offset, len, &end_offset)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    AutoLock a(&lock_);

    // Validate the range for all VMO types first, so an out-of-range hint returns
    // ZX_ERR_OUT_OF_RANGE regardless of whether the VMO is pager-backed. This preserves the
    // range-checking contract the dispatcher previously enforced for DONT_NEED.
    if (end_offset > size_) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    // Hints only apply to pager-backed VMOs. For other VMO types silently succeed,
    // since hints are advisory and the kernel is free to ignore them. A clone of one is
    // pager-backed too, and a hint through it applies to the pages it sees in the parent.
    if (!is_pager_backed()) {
        return ZX_OK;
    }

    switch (hint) {
        case EvictionHint::DontNeed:
            PromoteRangeForReclamationLocked(offset, len);
            break;
        case EvictionHint::AlwaysNeed:
            ProtectRangeFromReclamationLocked(offset, len);
            break;
    }

    return ZX_OK;
}

void VmObjectPaged::PromoteRangeForReclamationLocked(uint64_t offset, uint64_t len) {
    // The sole caller (HintRange) has already verified this VMO is pager-backed, so no
    // page_source_ check is repeated here.
    const uint64_t start_offset = ROUNDDOWN(offset, PAGE_SIZE);
    const uint64_t end_offset = ROUNDUP(offset + len, PAGE_SIZE);

    // As upstream does, look each page up through this VMO with no fault flags, which finds
    // only an existing page, here or, through a clone, in the parent. The hint applies to a page
    // owned by the VMO with the page source, not one forked into a clone; 2018 shares one lock
    // across the clone hierarchy, so it is held for the owner too. Move each such page that is
    // neither pinned nor dirty into the DontNeed queue. The always_need bit, if set, is sticky
    // and left untouched.
    for (uint64_t off = start_offset; off < end_offset; off += PAGE_SIZE) {
        vm_page_t* page = nullptr;
        if (GetPageLocked(off, 0, DirtyTrackingAction::None, nullptr, nullptr, &page, nullptr) !=
            ZX_OK) {
            continue;
        }
        VmObjectPaged* owner = page->object.get_object();
        if (owner && owner->page_source_ && page->object.pin_count == 0 &&
            (page->flags & VM_PAGE_PAGER_DIRTY) == 0) {
            pmm_page_queues().MoveToPagerBackedDontNeed(page);
        }
    }
}

void VmObjectPaged::ProtectRangeFromReclamationLocked(uint64_t offset, uint64_t len) {
    // The sole caller (HintRange) has already verified this VMO is pager-backed.
    uint64_t cur_offset = ROUNDDOWN(offset, PAGE_SIZE);
    uint64_t end_offset = ROUNDUP(offset + len, PAGE_SIZE);

    LazyPageRequest page_request;
    for (; cur_offset < end_offset; cur_offset += PAGE_SIZE) {
        // Simulate a read fault, as upstream does. That brings in what the pager has to supply
        // without forking the page into a clone, and leaves zero content -- a marker, or the gap
        // past supply_zero_offset_ -- as it is rather than committing it as dirty.
        vm_page_t* page = nullptr;
        zx_status_t status = GetPageLocked(cur_offset, VMM_PF_FLAG_SW_FAULT,
                                           DirtyTrackingAction::None, nullptr, &page_request,
                                           &page, nullptr);

        // Wait for the page to be supplied, dropping the lock meanwhile.
        if (status == ZX_ERR_SHOULD_WAIT) {
            lock_.Release();
            status = page_request->Wait();
            lock_.Acquire();

            // The waiting thread is being killed or suspended. Stop rather than send a request
            // for every page left that would be cancelled at once.
            if (status == ZX_ERR_INTERNAL_INTR_KILLED || status == ZX_ERR_INTERNAL_INTR_RETRY) {
                return;
            }

            // The size might have changed while the lock was dropped. Hint what is left of the
            // range; the pages before it have already been hinted.
            if (cur_offset >= size_) {
                return;
            }
            if (end_offset > size_) {
                end_offset = size_;
            }
            // On success the page is there now, so look at the same offset again. On failure
            // move on, as hints are best effort.
            if (status == ZX_OK) {
                cur_offset -= PAGE_SIZE;
            }
            continue;
        }

        // Nothing to hint on an error, or on zero content, which is not a page. Move on.
        if (status != ZX_OK || page == vm_get_zero_page()) {
            continue;
        }

        // The hint applies to a page owned by the VMO with the page source, whether the pager
        // supplied it or the kernel put it there, and not to one forked into a clone. Through a
        // clone that is the page in the parent; 2018 shares one lock across the clone hierarchy,
        // so it is held for the owner too. Set the sticky always_need bit, which
        // RemovePageForEviction honors, and mark the page accessed so a page previously hinted
        // DONT_NEED is no longer a prime eviction candidate.
        VmObjectPaged* owner = page->object.get_object();
        if (owner && owner->page_source_) {
            page->object.always_need = 1;
            pmm_page_queues().MarkAccessed(page);
        }
    }
}

bool VmObjectPaged::RemovePageForEviction(vm_page_t* page, uint64_t offset,
                                          EvictionHintAction hint_action) {
    canary_.Assert();

    AutoLock a(&lock_);

    // Without a page source there is no way to bring the page back in, so it cannot be evicted.
    if (!page_source_) {
        // Only a VMO with a page source puts its pages in the pager-backed queues, and it keeps the
        // source until it is destroyed, a detached one included, so a backlink to a VMO without one
        // is stale. Leaving it in the pager-backed queue would make the evictor peek it forever
        // without progress, so remove it and let the eviction loop move on.
        // Only dequeue while the page still backlinks to this VMO, so a page racily reassigned to
        // another VMO between the peek and here is never wrongly removed from its new owner's queue.
        if (page->object.get_object() == this) {
            pmm_page_queues().RemoveIfQueued(page);
        }
        return false;
    }

    // Check the page is still resident in this VMO at the expected offset. A mismatch means the
    // page's pager-backed queue backlink is stale (the page has left this VMO's page list but was
    // not dequeued). Drop the stale queue entry so the evictor makes progress instead of repeatedly
    // reconsidering the same page. As above, only act while the backlink still names this VMO.
    if (page_list_.GetPage(offset) != page) {
        if (page->object.get_object() == this) {
            pmm_page_queues().RemoveIfQueued(page);
        }
        return false;
    }

    // Pinned pages may be in use by DMA, so they cannot be safely evicted. A pinned page sits in
    // the Wired queue, which the evictor does not peek, so as upstream this only turns away a
    // caller that names a pinned page directly.
    if (page->object.pin_count != 0) {
        return false;
    }

    // A dirty page cannot be evicted; it must be written back first. A page moves to the Dirty
    // queue, which the evictor does not peek, as it is dirtied, so the evictor finds one here only
    // if it was dirtied between the peek and this VMO's lock. Marking it accessed does nothing to
    // a page in the Dirty queue, but would still move the eviction loop on should a dirty page
    // ever be left in the queues it peeks.
    if (page->flags & VM_PAGE_PAGER_DIRTY) {
        DEBUG_ASSERT(pmm_page_queues().DebugPageIsPagerBackedDirty(page));
        pmm_page_queues().MarkAccessed(page);
        return false;
    }

    // Honor a sticky always_need hint unless the caller tells us to ignore it.
    if (page->object.always_need == 1 && hint_action == EvictionHintAction::Follow) {
        // Simulate an access so the page moves off the tail of the LRU queue, letting the eviction
        // loop make progress past it instead of repeatedly reconsidering the same page.
        pmm_page_queues().MarkAccessed(page);
        return false;
    }

    // Unmap the page from all address spaces before removing it.
    RangeChangeUpdateLocked(offset, PAGE_SIZE);

    // Remove the page from the live page list. In the 2018 VM this removal path also takes the page
    // out of its page queue (VmPageList::RemovePage calls PageQueues::RemoveIfQueued), so there is
    // no separate PageQueues::Remove call as there is upstream.
    vm_page_t* removed = nullptr;
    bool found = page_list_.RemovePage(offset, &removed);
    DEBUG_ASSERT(found && removed == page);

    // |page| is now owned by the caller.
    return true;
}

// Returns whether |p| holds nothing but zeroes.
static bool IsZeroPage(vm_page_t* p) {
    uint64_t* base = reinterpret_cast<uint64_t*>(paddr_to_physmap(p->paddr()));
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++) {
        if (base[i] != 0) {
            return false;
        }
    }
    return true;
}

bool VmObjectPaged::CanDedupZeroPagesLocked() {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());

    // Skip uncached VMOs as we cannot efficiently scan them.
    if ((cache_policy_ & ZX_CACHE_POLICY_MASK) != ZX_CACHE_POLICY_CACHED) {
        return false;
    }

    // A contiguous VMO's pages have to stay at the physical addresses they were
    // allocated at, so replacing one with a marker is not an option however zero it is.
    if (is_contiguous_) {
        return false;
    }

    // In a VMO that holds the pager's pages a marker means content the pager supplied as
    // zeroes and holds clean, so a page there may only become one through the pager. Upstream
    // never queues such a page as a zero fork, so its scanner never reaches one; this check
    // also keeps the whole-VMO scan off them. A clone of a pager-backed VMO is deduped as any
    // other VMO, as upstream's is: its pages are private copies, and a marker in a clone reads
    // as zero ahead of the parent.
    if (has_pager_backlinks_locked()) {
        return false;
    }

    // Skip any VMOs that have non user mappings as we cannot safely unmap them, and it
    // indicates this VMO is actually in use by the kernel and we probably would not want
    // to perform zero page de-duplication on it even if we could.
    for (auto& m : mapping_list_) {
        if (!m.aspace()->is_user()) {
            return false;
        }
    }

    // Okay to dedup from this VMO.
    return true;
}

bool VmObjectPaged::DedupZeroPage(vm_page_t* page, uint64_t offset) {
    canary_.Assert();

    AutoLock a(&lock_);

    if (!CanDedupZeroPagesLocked()) {
        return false;
    }

    // The queue backlink is a hint taken without this lock, so the page may since have
    // left the VMO, moved offset, or been pinned.
    VmPageOrMarker* slot = page_list_.Lookup(offset);
    if (!slot || !slot->IsPage() || slot->Page() != page || page->object.pin_count > 0) {
        return false;
    }

    // Upstream drops write permission, re-reads the page and only then unmaps it, so a
    // page that turns out not to be zero keeps its read mappings. 2018's
    // RangeChangeUpdateLocked has no RemoveWrite form -- it always unmaps -- so take a
    // cheap racy look first and only unmap a page that still looks like a candidate.
    // After the unmap no mapping can reach the page and every other path into the VMO
    // needs this lock, so the second check is the authoritative one.
    if (!IsZeroPage(page)) {
        return false;
    }

    RangeChangeUpdateLocked(offset, PAGE_SIZE);

    if (!IsZeroPage(page)) {
        return false;
    }

    // Replace the page with a marker, which reads back as the zeroes it held.
    vm_page_t* released_page = slot->ReleasePage();
    pmm_page_queues().Remove(released_page);
    DEBUG_ASSERT(!list_in_list(&released_page->queue_node));
    pmm_free_page(released_page);
    *slot = VmPageOrMarker::Marker();

    return true;
}

uint32_t VmObjectPaged::ScanForZeroPages(bool reclaim) {
    canary_.Assert();

    AutoLock a(&lock_);

    if (!CanDedupZeroPagesLocked()) {
        return 0;
    }

    // Reclaiming unmaps the whole VMO up front rather than per page: a page can only be
    // replaced once nothing can be writing to it. Upstream only removes write permission
    // to count, but 2018's RangeChangeUpdateLocked always unmaps, and dropping every read
    // mapping of the VMO just to count is not worth it, so a count leaves the mappings
    // alone and is as racy as any count of a VMO in use.
    if (reclaim) {
        RangeChangeUpdateLocked(0, size_);
    }

    uint32_t count = 0;
    page_list_.ForEveryPage([&count, reclaim](VmPageOrMarker* p, uint64_t off) {
        // Pinned pages cannot be reclaimed, so do not consider them, and neither can pages
        // the VMO does not own as ordinary object pages, such as the wired pages of
        // CreateFromROData.
        if (p->IsPage() && p->Page()->state == VM_PAGE_STATE_OBJECT &&
            p->Page()->object.pin_count == 0 && IsZeroPage(p->Page())) {
            count++;
            if (reclaim) {
                vm_page_t* page = p->ReleasePage();
                pmm_page_queues().RemoveIfQueued(page);
                DEBUG_ASSERT(!list_in_list(&page->queue_node));
                pmm_free_page(page);
                *p = VmPageOrMarker::Marker();
            }
        }
        return ZX_ERR_NEXT;
    });

    return count;
}

zx_status_t VmObjectPaged::AddPage(vm_page_t* p, uint64_t offset) {
    AutoLock a(&lock_);

    return AddPageLocked(p, offset);
}

zx_status_t VmObjectPaged::AddPageLocked(vm_page_t* p, uint64_t offset, bool zero_fork) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());

    LTRACEF("vmo %p, offset %#" PRIx64 ", page %p (%#" PRIxPTR ")\n", this, offset, p, p->paddr());

    DEBUG_ASSERT(p);

    if (offset >= size_)
        return ZX_ERR_OUT_OF_RANGE;

    zx_status_t err = page_list_.AddPage(p, offset);
    if (err != ZX_OK)
        return err;

    // The page is now resident in the live page_list_; classify it into a page queue.
    AddPageToPageQueuesLocked(p, offset, zero_fork);

    // other mappings may have covered this offset into the vmo, so unmap those ranges
    RangeChangeUpdateLocked(offset, PAGE_SIZE);

    return ZX_OK;
}

zx_status_t VmObjectPaged::AddPageLocked(VmPageOrMarker* p, uint64_t offset,
                                         CanOverwriteContent overwrite, vm_page_t** released_page,
                                         bool do_range_update) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());
    DEBUG_ASSERT(p);
    DEBUG_ASSERT(!p->IsEmpty());

    if (released_page) {
        *released_page = nullptr;
    }

    if (offset >= size_) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    // An empty slot is absence of content only up to supply_zero_offset_. Past it the kernel
    // supplies the zeroes itself rather than asking the pager, so the offset already has content
    // and a supply over the same range has nothing to add.
    if (overwrite == CanOverwriteContent::None && is_source_preserving_page_content() &&
        offset >= supply_zero_offset_) {
        return ZX_ERR_ALREADY_EXISTS;
    }

    VmPageOrMarker* slot = page_list_.LookupOrAllocate(offset);
    if (!slot) {
        return ZX_ERR_NO_MEMORY;
    }

    if (!slot->IsEmpty()) {
        // A marker is zero content, a page is not, so Zero permits only the former.
        if (overwrite == CanOverwriteContent::None ||
            (overwrite == CanOverwriteContent::Zero && !slot->IsMarker())) {
            return ZX_ERR_ALREADY_EXISTS;
        }
        if (slot->IsPage()) {
            // The displaced page cannot be freed here with the lock held, so hand it back.
            DEBUG_ASSERT(released_page);
            vm_page_t* old_page = slot->ReleasePage();
            pmm_page_queues().RemoveIfQueued(old_page);
            old_page->object.clear_object();
            *released_page = old_page;
        } else {
            slot->ReleaseMarker();
        }
    }

    *slot = ktl::move(*p);

    if (slot->IsPage()) {
        // The page is now resident in the live page_list_; classify it into a page queue.
        AddPageToPageQueuesLocked(slot->Page(), offset);
    }

    if (do_range_update) {
        // other mappings may have covered this offset into the vmo, so unmap those ranges
        RangeChangeUpdateLocked(offset, PAGE_SIZE);
    }

    return ZX_OK;
}

zx_status_t VmObjectPaged::CreateFromROData(const void* data, size_t size, fbl::RefPtr<VmObject>* obj) {
    LTRACEF("data %p, size %zu\n", data, size);

    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = Create(PMM_ALLOC_FLAG_ANY, size, &vmo);
    if (status != ZX_OK)
        return status;

    if (size > 0) {
        ASSERT(IS_PAGE_ALIGNED(size));
        ASSERT(IS_PAGE_ALIGNED(reinterpret_cast<uintptr_t>(data)));

        // Do a direct lookup of the physical pages backing the range of
        // the kernel that these addresses belong to and jam them directly
        // into the VMO.
        //
        // NOTE: This relies on the kernel not otherwise owning the pages.
        // If the setup of the kernel's address space changes so that the
        // pages are attached to a kernel VMO, this will need to change.

        paddr_t start_paddr = vaddr_to_paddr(data);
        ASSERT(start_paddr != 0);

        for (size_t count = 0; count < size / PAGE_SIZE; count++) {
            paddr_t pa = start_paddr + count * PAGE_SIZE;
            vm_page_t* page = paddr_to_vm_page(pa);
            ASSERT(page);

            if (page->state == VM_PAGE_STATE_WIRED) {
                // it's wired to the kernel, so we can just use it directly
            } else if (page->state == VM_PAGE_STATE_FREE) {
                ASSERT(pmm_alloc_range(pa, 1, nullptr) == 1);
                page->state = VM_PAGE_STATE_WIRED;
            } else {
                panic("page used to back static vmo in unusable state: paddr %#" PRIxPTR " state %u\n", pa,
                      page->state);
            }

            // XXX hack to work around the ref pointer to the base class
            auto vmo2 = static_cast<VmObjectPaged*>(vmo.get());
            vmo2->AddPage(page, count * PAGE_SIZE);
        }
    }

    *obj = fbl::move(vmo);

    return ZX_OK;
}

void VmObjectPaged::UpdateOnAccessLocked(vm_page_t* page, uint pf_flags) {
    // We only care about updating on access if we can evict pages.  We can skip if eviction isn't
    // possible.
    if (!is_source_preserving_page_content()) {
        return;
    }

    // Don't make the page accessed for hardware faults. These accesses, if any actually end up
    // happening, will be detected by the accessed bits in the page tables.
    // For non hardware faults, the kernel might use the page directly through the physmap, which
    // will not cause accessed information to be updated and so we consider it accessed at this
    // point.
    //
    // TODO(OT-241): this tree does not harvest the accessed bits yet, so an access through a
    // mapping goes unseen until it does.
    if (pf_flags & VMM_PF_FLAG_HW_FAULT) {
        return;
    }

    pmm_page_queues().MarkAccessed(page);
}

void VmObjectPaged::MarkPageDirtyLocked(vm_page_t* p, uint64_t offset) {
    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    const bool was_dirty = (p->flags & VM_PAGE_PAGER_DIRTY) != 0;
    p->flags |= VM_PAGE_PAGER_DIRTY;
    p->flags = static_cast<uint8_t>(p->flags & ~VM_PAGE_PAGER_CLEANING);
    // Only the pager's own pages are queued by dirty state. A page of an anonymous VMO or of a
    // clone gets the flag too when it is written, but stays in the queue it is in. A page that was
    // dirty already, AwaitingClean included, is in the Dirty queue already. A pinned page stays in
    // the Wired queue, as in later upstream releases, and moves to the Dirty queue when it is last
    // unpinned.
    if (!was_dirty && is_source_preserving_page_content() &&
        p->state == VM_PAGE_STATE_OBJECT && p->object.pin_count == 0) {
        pmm_page_queues().MoveToPagerBackedDirty(p, this, offset);
    }
}

void VmObjectPaged::MarkPageCleanLocked(vm_page_t* p, uint64_t offset) {
    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    p->flags = static_cast<uint8_t>(p->flags & ~(VM_PAGE_PAGER_DIRTY | VM_PAGE_PAGER_CLEANING));
    // As upstream does, a page that has just been written back goes to the newest queue rather
    // than back to the age it had before it was dirtied. A pinned page, which a read pin taken
    // after the writeback began can leave here, stays in the Wired queue until it is unpinned.
    if (is_source_preserving_page_content() && p->state == VM_PAGE_STATE_OBJECT &&
        p->object.pin_count == 0) {
        pmm_page_queues().MoveToPagerBacked(p, this, offset);
    }
}

// Ported from VmCowPages::MoveToWiredLocked (upstream F7): a pinned page leaves the queues the
// evictor and the scanner look at. One of the pager's pages keeps its backlink, which upstream
// retains so that the page can still be found from its queue entry; this tree's MoveToWired
// without an object would clear it.
void VmObjectPaged::MoveToWiredLocked(vm_page_t* p, uint64_t offset) {
    // A page the kernel wired into a VMO directly, as CreateFromROData does, is in no queue.
    if (p->state != VM_PAGE_STATE_OBJECT) {
        return;
    }
    if (page_source_) {
        pmm_page_queues().MoveToWired(p, this, offset);
    } else {
        pmm_page_queues().MoveToWired(p);
    }
}

// Ported from VmCowPages::MoveToNotWiredLocked (upstream F7): an unpinned page of the pager goes
// back to the Dirty queue if it is dirty or awaiting clean, and to the newest pager-backed queue if
// it is clean; any other page goes back to the unswappable queue.
void VmObjectPaged::MoveToNotWiredLocked(vm_page_t* p, uint64_t offset) {
    if (p->state != VM_PAGE_STATE_OBJECT) {
        return;
    }
    if (page_source_) {
        if (is_source_preserving_page_content() && (p->flags & VM_PAGE_PAGER_DIRTY)) {
            pmm_page_queues().MoveToPagerBackedDirty(p, this, offset);
        } else {
            pmm_page_queues().MoveToPagerBacked(p, this, offset);
        }
    } else {
        pmm_page_queues().MoveToUnswappable(p);
    }
}

// Looks up the page at the requested offset, faulting it in if requested and necessary.  If
// this VMO has a parent and the requested page isn't found, the parent will be searched.
//
// |free_list|, if not NULL, is a list of allocated but unused vm_page_t that
// this function may allocate from.  This function will need at most one entry,
// and will not fail if |free_list| is a non-empty list, faulting in was requested,
// and offset is in range.

zx_status_t VmObjectPaged::GetPageLocked(uint64_t offset, uint pf_flags,
                                         DirtyTrackingAction mark_dirty, list_node* free_list,
                                         LazyPageRequest* page_request,
                                         vm_page_t** const page_out, paddr_t* const pa_out) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());

    if (offset >= size_)
        return ZX_ERR_OUT_OF_RANGE;

    vm_page_t* p;
    paddr_t pa;

    // see if we already have a page or a marker at that offset
    const VmPageOrMarker* slot = page_list_.Lookup(offset);
    p = (slot && slot->IsPage()) ? slot->Page() : nullptr;
    if (p) {
        if ((pf_flags & VMM_PF_FLAG_WRITE) &&
            mark_dirty == DirtyTrackingAction::DirtyAllPagesOnWrite) {
            if (page_source_ && !vm_page_is_dirty(p) &&
                page_source_->ShouldTrapDirtyTransitions()) {
                // if we're writing to a clean page provided by a pager, trap it
                DEBUG_ASSERT(page_request);
                VmoDebugInfo vmo_debug_info = {
                    .vmo_ptr = reinterpret_cast<uintptr_t>(this), .vmo_id = 0};
                zx_status_t status = page_source_->RequestDirtyTransition(page_request->get(),
                                                                          offset, PAGE_SIZE,
                                                                          vmo_debug_info);
                if (status != ZX_OK) {
                    return status;
                }
                // Transition was synchronous (not expected for pager but supported by API)
                MarkPageDirtyLocked(p, offset);
            } else {
                // not a pager page or pager doesn't care, mark it dirty
                MarkPageDirtyLocked(p, offset);
            }
        }

        // This is where upstream's LookupPagesLocked finds a page in this VMO, or, through the
        // recursion below, in the parent that owns it, and marks it accessed. 2018's CacheOp()
        // comes through here for every page it touches, and Lookup() for the parent pages it
        // reaches, so they mark those too, where upstream's LookupLocked and
        // LookupReadableLocked do not; that only makes the pages look newer to the evictor.
        UpdateOnAccessLocked(p, pf_flags);

        if (page_out)
            *page_out = p;
        if (pa_out)
            *pa_out = p->paddr();
        return ZX_OK;
    }

    // A marker is content the pager supplied as zeroes and still holds as Clean, so the kernel
    // can serve it without asking for it again.
    if (slot && slot->IsMarker()) {
        // A marker is not a committed page, so a lookup that is not a fault finds nothing here,
        // as upstream has it, rather than handing out the shared zero page as if it were one.
        if ((pf_flags & VMM_PF_FLAG_FAULT_MASK) == 0) {
            return ZX_ERR_NOT_FOUND;
        }
        if ((pf_flags & VMM_PF_FLAG_WRITE) == 0) {
            if (page_out)
                *page_out = vm_get_zero_page();
            if (pa_out)
                *pa_out = vm_get_zero_page_paddr();
            return ZX_OK;
        }

        // A write needs a real page to land in, and replacing the marker makes the content
        // differ from the zeroes the pager holds, so the page starts out Dirty. A source that
        // traps dirty transitions has to approve that first, whatever |mark_dirty| says, as
        // upstream does: forking the zero page always dirties it.
        if (page_source_ && page_source_->ShouldTrapDirtyTransitions()) {
            if (!page_request) {
                // The caller cannot wait for the pager, as when populating a mapping. Keep the
                // marker for a fault that can ask the pager.
                return ZX_ERR_NOT_FOUND;
            }
            VmoDebugInfo vmo_debug_info = {
                .vmo_ptr = reinterpret_cast<uintptr_t>(this), .vmo_id = 0};
            zx_status_t status = page_source_->RequestDirtyTransition(page_request->get(), offset,
                                                                      PAGE_SIZE, vmo_debug_info);
            if (status != ZX_OK) {
                return status;
            }
            // The transition was synchronous, which the page source API allows but a user pager
            // never does, so fall through and replace the marker now.
        }

        // The only caller that allocates ahead is the commit of a VMO without a pager, and it
        // drops the translations of its whole range before filling it, so there is nothing to
        // update here. Another caller passing a free list must do the same.
        zx_status_t status = AddZeroPageLocked(offset, free_list == nullptr, free_list);
        if (status != ZX_OK) {
            return status;
        }
        p = page_list_.GetPage(offset);
        DEBUG_ASSERT(p);
        if (is_source_preserving_page_content()) {
            MarkPageDirtyLocked(p, offset);
        } else if (!page_source_ && (pf_flags & VMM_PF_FLAG_SW_FAULT) == 0 &&
                   !is_contiguous_ && !has_pager_backlinks_locked()) {
            // Like a fork of the zero page below, a page that replaces a marker on a hardware
            // fault holds zeroes until the write lands, so it is a zero fork again, and the
            // scanner may return it to a marker as often as it is left zero.
            pmm_page_queues().MoveToUnswappableZeroFork(p, this, offset);
        }

        if (page_out)
            *page_out = p;
        if (pa_out)
            *pa_out = p->paddr();
        return ZX_OK;
    }

    __UNUSED char pf_string[5];
    LTRACEF("vmo %p, offset %#" PRIx64 ", pf_flags %#x (%s)\n", this, offset, pf_flags,
            vmm_pf_flags_to_string(pf_flags, pf_string));

    // if we have a parent see if they have a page for us, but only within the
    // window the clone was made with, which a pager-backed parent's shrink may
    // have severed (parent_limit_).
    if (parent_ && offset < parent_limit_) {
        uint64_t parent_offset;
        bool overflowed = add_overflow(parent_offset_, offset, &parent_offset);
        ASSERT(!overflowed);

        // Allow pager-backed parents to request missing pages for clones. A write to this VMO
        // copies the parent's page rather than writing it, so a pager-backed parent is only ever
        // read: asking it to write would make it commit a page of its own over its zero content.
        uint parent_pf_flags = parent_->is_pager_backed() ? pf_flags & ~VMM_PF_FLAG_WRITE
                                                          : pf_flags & ~(VMM_PF_FLAG_FAULT_MASK);

        // A write to this VMO copies the parent's page rather than modifying it, so the parent is
        // only ever read here and must not be asked to dirty the page.
        zx_status_t status = parent_->GetPageLocked(parent_offset, parent_pf_flags,
                                                    DirtyTrackingAction::None,
                                                    nullptr, page_request, &p, &pa);
        // Propagate pager-backed parent wait/failure status to clones.
        if (parent_->is_pager_backed() &&
            (status == ZX_ERR_NEXT || status == ZX_ERR_SHOULD_WAIT ||
             status == ZX_ERR_BAD_STATE)) {
            return status;
        }
        if (status == ZX_OK) {
            if ((pf_flags & VMM_PF_FLAG_WRITE) == 0) {
                if (page_out)
                    *page_out = p;
                if (pa_out)
                    *pa_out = pa;

                LTRACEF("read only faulting in page %p, pa %#" PRIxPTR " from parent\n", p, pa);

                return ZX_OK;
            }

            if ((pf_flags & VMM_PF_FLAG_NO_FORK) && (pf_flags & VMM_PF_FLAG_FAULT_MASK) == 0) {
                return ZX_ERR_NOT_FOUND;
            }

            // if we're write faulting, we need to clone it and return the new page
            paddr_t pa_clone;
            vm_page_t* p_clone = nullptr;
            if (free_list) {
                p_clone = list_remove_head_type(free_list, vm_page_t, queue_node);
                if (p_clone) {
                    pa_clone = p_clone->paddr();
                }
            }
            if (!p_clone) {
                p_clone = pmm_alloc_page(pmm_alloc_flags_, &pa_clone);
            }
            if (!p_clone) {
                return ZX_ERR_NO_MEMORY;
            }

            InitializeVmPage(p_clone);

            // do a direct copy of the two pages
            const void* src = paddr_to_physmap(pa);
            void* dst = paddr_to_physmap(pa_clone);

            DEBUG_ASSERT(src && dst);

            memcpy(dst, src, PAGE_SIZE);

            // add the new page and return it. A copy of the shared zero page is a zero
            // fork: the clone holds a private page whose contents are identical to the
            // marker it would otherwise have, so the scanner can collapse it again if
            // the write never lands. Only a pager-backed parent hands out the zero page, so
            // this is a clone of a pager-backed VMO, whose forks are its own.
            status = AddPageLocked(p_clone, offset,
                                   p == vm_get_zero_page() &&
                                       (pf_flags & VMM_PF_FLAG_SW_FAULT) == 0);
            DEBUG_ASSERT(status == ZX_OK);

            LTRACEF("copy-on-write faulted in page %p, pa %#" PRIxPTR " copied from %p, pa %#" PRIxPTR "\n",
                    p, pa, p_clone, pa_clone);

            if (page_out)
                *page_out = p_clone;
            if (pa_out)
                *pa_out = pa_clone;

            return ZX_OK;
        }
    }

    // if we're not being asked to sw or hw fault in the page, return not found
    if ((pf_flags & VMM_PF_FLAG_FAULT_MASK) == 0)
        return ZX_ERR_NOT_FOUND;

    if (page_source_ && offset < supply_zero_offset_) {
        if (!page_request) {
            // The caller cannot wait for the pager: a lookup, as the hypervisor's walk of guest
            // memory does, or a mapping committed up front. Upstream always faults with a request
            // to fill. Answer as if the pager had been asked: ZX_ERR_NOT_FOUND would make a clone
            // reading through this VMO take the page for zeroes.
            return ZX_ERR_SHOULD_WAIT;
        }
        VmoDebugInfo vmo_debug_info = {
            .vmo_ptr = reinterpret_cast<uintptr_t>(this), .vmo_id = 0};
        zx_status_t status = page_source_->GetPage(offset, page_request->get(),
                                                   vmo_debug_info, &p, &pa);
        // Pager page sources will never synchronously return a page.
        DEBUG_ASSERT(status != ZX_OK);

        return status;
    }

    // if we're read faulting, we don't already have a page, and the parent doesn't have it,
    // return the single global zero page
    if ((pf_flags & VMM_PF_FLAG_WRITE) == 0) {
        LTRACEF("returning the zero page\n");
        if (page_out)
            *page_out = vm_get_zero_page();
        if (pa_out)
            *pa_out = vm_get_zero_page_paddr();
        return ZX_OK;
    }

    // A page materialized at or beyond supply_zero_offset_ turns kernel-supplied zeroes into
    // content the pager will own, and it starts out dirty, so it is a clean to dirty transition
    // like any other and the pager may want to trap it. That holds whoever commits the page: a
    // write, but also a commit or a pin, as upstream asks for all of them. ReadWriteInternal has
    // already asked through PrepareForWriteLocked, but the other paths arrive here directly.
    if (is_source_preserving_page_content() && offset >= supply_zero_offset_ &&
        page_source_->ShouldTrapDirtyTransitions()) {
        if (!page_request) {
            // The caller cannot wait for the pager, as when populating a mapping, and a page here
            // may not be left clean without breaking the rule the dirty range enumeration relies
            // on. Leave the gap for a fault that can ask the pager.
            return ZX_ERR_NOT_FOUND;
        }
        VmoDebugInfo vmo_debug_info = {
            .vmo_ptr = reinterpret_cast<uintptr_t>(this), .vmo_id = 0};
        zx_status_t status = page_source_->RequestDirtyTransition(page_request->get(), offset,
                                                                  PAGE_SIZE, vmo_debug_info);
        if (status != ZX_OK) {
            return status;
        }
        // The transition was synchronous, which a pager never does but the API supports. Fall
        // through and allocate the page, which is marked dirty below.
    }

    // allocate a page
    if (free_list) {
        p = list_remove_head_type(free_list, vm_page_t, queue_node);
        if (p) {
            pa = p->paddr();
        }
    }
    if (!p) {
        p = pmm_alloc_page(pmm_alloc_flags_, &pa);
    }
    if (!p) {
        return ZX_ERR_NO_MEMORY;
    }

    InitializeVmPage(p);

    // TODO: remove once pmm returns zeroed pages
    ZeroPage(pa);

    // if ARM and not fully cached, clean/invalidate the page after zeroing it
#if ARCH_ARM64
    if (cache_policy_ != ARCH_MMU_FLAG_CACHED) {
        arch_clean_invalidate_cache_range((addr_t)paddr_to_physmap(pa), PAGE_SIZE);
    }
#endif

    // The page the kernel just allocated and zeroed holds nothing the VMO did not
    // already read as zero, so it is a zero fork until something writes to it. A
    // software fault is an explicit request for a real page, so take it as a desire
    // to keep one and leave those out of the dedup queue.
    zx_status_t status = AddPageLocked(p, offset, (pf_flags & VMM_PF_FLAG_SW_FAULT) == 0);
    DEBUG_ASSERT(status == ZX_OK);

    // A page the kernel just materialized at or beyond supply_zero_offset_ holds content the
    // pager has never seen, so it starts out dirty. Leaving it clean would also break the rule
    // the dirty range enumeration relies on, that nothing beyond the boundary is clean. A pager
    // that traps dirty transitions has already allowed this one above.
    if (is_source_preserving_page_content() && offset >= supply_zero_offset_) {
        MarkPageDirtyLocked(p, offset);
    }

    // other mappings may have covered this offset into the vmo, so unmap those ranges
    RangeChangeUpdateLocked(offset, PAGE_SIZE);

    LTRACEF("faulted in page %p, pa %#" PRIxPTR "\n", p, pa);

    if (page_out)
        *page_out = p;
    if (pa_out)
        *pa_out = pa;

    return ZX_OK;
}


zx_status_t VmObjectPaged::CommitRange(uint64_t offset, uint64_t len, uint64_t* committed) {
    canary_.Assert();
    LTRACEF("vmo %p, offset %#" PRIx64 ", len %#" PRIx64 "\n", this, offset, len);

    if (committed)
        *committed = 0;

    zx_status_t status = ZX_OK;
    // Commit faults batch consecutive pager requests.
    LazyPageRequest page_request(true);
    uint64_t o = offset;

    while (true) {
        AutoLock a(&lock_);

        // A clone has no page source of its own: committing it pulls pages from
        // a (pager-backed) parent. Pager faults for those pages are satisfied by
        // supplying into the parent, so after waiting we must rewind and fork
        // them into this clone rather than treating the range as done.
        const bool clone_commit = (page_source_ == nullptr && parent_ != nullptr);

        // trim the size
        uint64_t new_len;
        if (!TrimRange(o, len - (o - offset), size_, &new_len)) {
            // The VMO may have been resized smaller than our commit cursor while
            // we were blocked waiting on a pager fault. Any pages we already
            // walked are committed; the now-out-of-bounds tail no longer exists,
            // so treat this as success rather than a fatal out-of-range error.
            if (o > offset && o >= size_) {
                return ZX_OK;
            }
            return ZX_ERR_OUT_OF_RANGE;
        }

        if (new_len == 0)
            return ZX_OK;

        uint64_t end = ROUNDUP_PAGE_SIZE(o + new_len);
        o = ROUNDDOWN(o, PAGE_SIZE);

        if (page_source_ == nullptr) {
            // Use the original 2018 pre-allocation path for non-pager VMOs.
            size_t count = 0;
            uint64_t expected_next_off = o;
            page_list_.ForEveryPageInRange(
                [&count, &expected_next_off](const auto p, uint64_t off) {
                    count += (off - expected_next_off) / PAGE_SIZE;
                    // A marker reads as zeroes but holds no page, so it still needs one.
                    if (!p->IsPage()) {
                        count++;
                    }
                    expected_next_off = off + PAGE_SIZE;
                    return ZX_ERR_NEXT;
                },
                expected_next_off, end);

            DEBUG_ASSERT(end >= expected_next_off);
            count += (end - expected_next_off) / PAGE_SIZE;
            if (count == 0)
                return ZX_OK;

            list_node page_list;
            list_initialize(&page_list);

            size_t allocated = pmm_alloc_pages(count, pmm_alloc_flags_, &page_list);
            if (allocated < count) {
                LTRACEF("failed to allocate enough pages (asked for %zu, got %zu)\n", count, allocated);
                pmm_free(&page_list);
                return ZX_ERR_NO_MEMORY;
            }

            // GetPageLocked relies on this when it fills a marker from page_list.
            RangeChangeUpdateLocked(o, end - o);

            // ZX_ERR_NEXT only appends to the batch; nothing is sent until the
            // batch is finalized or a non-contiguous page displaces it.
            bool batch_pending = false;

            for (; o < end; o += PAGE_SIZE) {
                vm_page_t* p = page_list_.GetPage(o);
                if (p) continue;

                paddr_t pa;
                const uint flags = VMM_PF_FLAG_SW_FAULT | VMM_PF_FLAG_WRITE;
                status = GetPageLocked(o, flags, DirtyTrackingAction::None, &page_list,
                                       &page_request, &p, &pa);
                if (status == ZX_ERR_NEXT) {
                    batch_pending = true;
                    continue;
                }
                if (status != ZX_OK) {
                    // Any other failure already sent whatever was batched.
                    batch_pending = false;
                    break;
                }

                if (committed)
                    *committed += PAGE_SIZE;
            }
            if (!list_is_empty(&page_list)) {
                pmm_free(&page_list);
            }
            // A page that was already present returns ZX_OK without touching the
            // batch, so the loop can end on ZX_OK with pages still batched. Those
            // pages are only requested once the batch is finalized.
            if (batch_pending) {
                status = GetRootPageSourceLocked()->FinalizeRequest(page_request.get());
            }
        } else {
            // Pager path: No pre-allocation, use retry loop.
            RangeChangeUpdateLocked(o, end - o);

            bool batch_pending = false;

            for (; o < end; o += PAGE_SIZE) {
                vm_page_t* p;
                paddr_t pa;
                // A marker, or a page at or beyond supply_zero_offset_, may need a dirty request,
                // which cannot share the request with a pending batch of reads. Send the reads
                // first; the retry after they are answered picks up from here.
                if (batch_pending) {
                    const VmPageOrMarker* slot = page_list_.Lookup(o);
                    if (o >= supply_zero_offset_ || (slot && slot->IsMarker())) {
                        break;
                    }
                }
                // Committing a range does not dirty the pages already there, so the pager is only
                // asked to read the missing ones in. A page that replaces a marker, or that the
                // kernel materializes past supply_zero_offset_, starts out dirty, though, so it
                // asks for a dirty transition where the source traps them.
                status = GetPageLocked(o, VMM_PF_FLAG_SW_FAULT | VMM_PF_FLAG_WRITE,
                                       DirtyTrackingAction::None, nullptr, &page_request, &p, &pa);
                if (status == ZX_ERR_NEXT) {
                    batch_pending = true;
                    continue;
                }
                if (status != ZX_OK) {
                    batch_pending = false;
                    break;
                }

                if (committed)
                    *committed += PAGE_SIZE;
            }
            if (batch_pending) {
                status = GetRootPageSourceLocked()->FinalizeRequest(page_request.get());
            }
        }

        if (status == ZX_ERR_SHOULD_WAIT) {
            a.release();
            zx_status_t st = page_request->Wait();
            if (st != ZX_OK) return st;
            // The just-supplied pages landed in the parent; rewind so the retry
            // forks them into this clone. Pages already forked are skipped by the
            // GetPage() check in the loop, so the committed count is not inflated.
            if (clone_commit) {
                o = offset;
            }
            continue;
        } else {
            return status;
        }
    }
}

zx_status_t VmObjectPaged::DecommitRange(uint64_t offset, uint64_t len, uint64_t* decommitted) {
    canary_.Assert();
    LTRACEF("offset %#" PRIx64 ", len %#" PRIx64 "\n", offset, len);

    if (decommitted)
        *decommitted = 0;

    if (is_contiguous_) {
        return ZX_ERR_NOT_SUPPORTED;
    }

    AutoLock a(&lock_);

    // Pager-backed VMOs and their clones do not support explicit decommit.
    if (is_pager_backed()) {
        return ZX_ERR_NOT_SUPPORTED;
    }
    if (parent_ && parent_->is_pager_backed()) {
        return ZX_ERR_NOT_SUPPORTED;
    }

    // trim the size
    uint64_t new_len;
    if (!TrimRange(offset, len, size_, &new_len))
        return ZX_ERR_OUT_OF_RANGE;

    // was in range, just zero length
    if (new_len == 0)
        return ZX_OK;

    // figure the starting and ending page offset
    uint64_t start = ROUNDDOWN(offset, PAGE_SIZE);
    uint64_t end = ROUNDUP_PAGE_SIZE(offset + new_len);
    DEBUG_ASSERT(end > offset);
    DEBUG_ASSERT(end > start);
    uint64_t page_aligned_len = end - start;

    LTRACEF("start offset %#" PRIx64 ", end %#" PRIx64 ", page_aliged_len %#" PRIx64 "\n", start, end,
            page_aligned_len);

    // TODO(teisenbe): Allow decommitting of pages pinned by
    // CommitRangeContiguous

    if (AnyPagesPinnedLocked(start, page_aligned_len)) {
        return ZX_ERR_BAD_STATE;
    }

    // unmap all of the pages in this range on all the mapping regions
    RangeChangeUpdateLocked(start, page_aligned_len);

    // iterate through the pages, freeing them
    // TODO: use page_list iterator, move pages to list, free at once
    while (start < end) {
        // A marker reads as zeroes like a decommitted page but holds no memory, so freeing
        // one decommits nothing.
        auto slot = page_list_.Lookup(start);
        const bool is_page = slot && slot->IsPage();
        auto status = page_list_.FreePage(start);
        if (status == ZX_OK && is_page && decommitted) {
            *decommitted += PAGE_SIZE;
        }
        start += PAGE_SIZE;
    }

    return ZX_OK;
}

zx_status_t VmObjectPaged::Pin(uint64_t offset, uint64_t len) {
    canary_.Assert();

    AutoLock a(&lock_);
    return PinLocked(offset, len);
}

// Adapted from upstream's CommitRangePinned, which commits and pins each committed chunk under
// the same hold of the VMO lock, so that nothing can take a page between its commit and its pin
// and every wait for a pager leaves the pinned prefix behind. Here the range is first committed
// as CommitRange does, batching pager requests, unless the pin is for writing the pager's own
// pages, which CommitRangePinnedForWrite handles; then each page is committed again if
// something has taken it since -- the scanner returning a zero page to a marker, or the evictor
// reclaiming a pager page -- and pinned under the same hold of the lock. The pinned prefix only
// grows, so the loop ends even under eviction pressure.
zx_status_t VmObjectPaged::CommitRangePinned(uint64_t offset, uint64_t len, bool write) {
    canary_.Assert();

    if (!IS_PAGE_ALIGNED(offset) || !IS_PAGE_ALIGNED(len)) {
        return ZX_ERR_INVALID_ARGS;
    }
    uint64_t end;
    if (add_overflow(offset, len, &end)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    // A pin for writing of the pager's own pages has to dirty them, and goes run by run instead,
    // as upstream's does. The page source is set when the VMO is created and kept until it is
    // destroyed.
    if (write && page_source_) {
        return CommitRangePinnedForWrite(offset, end);
    }

    // Committing the whole range first batches the reads a missing range needs.
    zx_status_t status = CommitRange(offset, len, nullptr);
    if (status != ZX_OK) {
        return status;
    }

    LazyPageRequest page_request;
    // The pages from |offset| to |pinned_end| are pinned. A wait for the pager leaves the pages
    // already pinned pinned, so none of them can go away meanwhile, and the loop goes on from where
    // it left off.
    uint64_t pinned_end = offset;
    lock_.Acquire();
    while (pinned_end < end) {
        if (end > size_) {
            status = ZX_ERR_OUT_OF_RANGE;
            break;
        }
        status = GetPageLocked(pinned_end, VMM_PF_FLAG_SW_FAULT | VMM_PF_FLAG_WRITE,
                               DirtyTrackingAction::None, nullptr, &page_request, nullptr,
                               nullptr);
        if (status == ZX_ERR_SHOULD_WAIT) {
            lock_.Release();
            status = page_request->Wait();
            lock_.Acquire();
            if (status != ZX_OK) {
                break;
            }
            continue;
        }
        if (status != ZX_OK) {
            break;
        }
        status = PinLocked(pinned_end, PAGE_SIZE);
        if (status != ZX_OK) {
            break;
        }
        pinned_end += PAGE_SIZE;
    }
    if (status != ZX_OK && pinned_end > offset) {
        UnpinLocked(offset, pinned_end - offset);
    }
    lock_.Release();
    return status;
}

// Commits, pins and dirties [offset, end) for a pin for writing, as upstream's
// CommitRangeInternal does from F8 on. The run of pages already there from where the pin has got
// to is pinned and dirtied as a whole, with one DIRTY request where the source traps dirty
// transitions; only then are the missing pages after it read in, with one batched READ request
// for the whole missing run, and the loop goes on with them. So the pager is asked to dirty the
// pages already there before it is asked to read in the ones after them, rather than after a read
// it has not answered yet, and a range it has not supplied costs a round trip per run rather than
// per page.
//
// Whoever pinned the pages may write to them without a fault the kernel would see, so the pager has
// to be told, and has to keep them, before the pin returns. A wait for the pager leaves the pages
// already pinned pinned, so none of them can go away meanwhile.
zx_status_t VmObjectPaged::CommitRangePinnedForWrite(uint64_t offset, uint64_t end) {
    canary_.Assert();
    DEBUG_ASSERT(page_source_);

    // Reads of consecutive missing pages are batched into one request, as CommitRange batches
    // them. The dirty request for a pinned run goes through a request of its own, as a write's
    // does. A dirty transition that committing a marker, or a page at or beyond
    // supply_zero_offset_, asks for goes through |read_request| when no batch is pending, as in
    // CommitRange.
    LazyPageRequest read_request(true);
    LazyPageRequest dirty_request;
    zx_status_t status = ZX_OK;
    // The pages from |offset| to |pinned_end| are pinned, and dirtied where the source preserves
    // page content.
    uint64_t pinned_end = offset;
    lock_.Acquire();
    while (pinned_end < end) {
        if (end > size_) {
            status = ZX_ERR_OUT_OF_RANGE;
            break;
        }

        // The run of pages already there. A marker is not a page: committing it for a write
        // replaces it with one, which needs a dirty transition of its own.
        uint64_t run_end = pinned_end;
        while (run_end < end && page_list_.GetPage(run_end)) {
            run_end += PAGE_SIZE;
        }

        if (run_end == pinned_end) {
            // The next page is missing. Commit it, and batch the reads of the missing pages after
            // it, up to the next page that is there. A marker, or a page at or beyond
            // supply_zero_offset_, may need a dirty request, which cannot share the request with
            // a pending batch of reads, so the batch stops there, as in CommitRange.
            bool batch_pending = false;
            for (uint64_t o = pinned_end; o < end; o += PAGE_SIZE) {
                const VmPageOrMarker* slot = page_list_.Lookup(o);
                if (slot && slot->IsPage()) {
                    break;
                }
                if (batch_pending && (o >= supply_zero_offset_ || (slot && slot->IsMarker()))) {
                    break;
                }
                status = GetPageLocked(o, VMM_PF_FLAG_SW_FAULT | VMM_PF_FLAG_WRITE,
                                       DirtyTrackingAction::None, nullptr, &read_request,
                                       nullptr, nullptr);
                if (status == ZX_ERR_NEXT) {
                    batch_pending = true;
                    continue;
                }
                // The page is there now, or the pager has to be asked for it, or it failed; any
                // failure already sent whatever was batched.
                batch_pending = false;
                break;
            }
            if (batch_pending) {
                status = GetRootPageSourceLocked()->FinalizeRequest(read_request.get());
            }
            if (status == ZX_ERR_SHOULD_WAIT) {
                lock_.Release();
                status = read_request->Wait();
                lock_.Acquire();
            } else if (status == ZX_OK && !page_list_.GetPage(pinned_end)) {
                // A commit that succeeded without asking the pager left a page there. Fail
                // rather than go round again if it did not.
                DEBUG_ASSERT(false);
                status = ZX_ERR_BAD_STATE;
            }
            if (status != ZX_OK) {
                break;
            }
            continue;
        }

        status = PinLocked(pinned_end, run_end - pinned_end);
        if (status != ZX_OK) {
            break;
        }
        if (is_source_preserving_page_content()) {
            // A source that traps dirty transitions is asked first, as a write would ask it, for
            // each run of clean pages in the pinned run; once it has dirtied them all there is
            // nothing left to ask. The pages are pinned, so they are still there afterwards and
            // stay in the Wired queue.
            while ((status = PrepareForWriteLocked(pinned_end, run_end - pinned_end,
                                                   &dirty_request)) == ZX_ERR_SHOULD_WAIT) {
                lock_.Release();
                status = dirty_request->Wait();
                lock_.Acquire();
                if (status != ZX_OK) {
                    break;
                }
            }
            if (status != ZX_OK) {
                UnpinLocked(pinned_end, run_end - pinned_end);
                break;
            }
            for (uint64_t o = pinned_end; o < run_end; o += PAGE_SIZE) {
                vm_page_t* p = page_list_.GetPage(o);
                DEBUG_ASSERT(p);
                if (!vm_page_is_dirty(p)) {
                    MarkPageDirtyLocked(p, o);
                }
            }
        }
        pinned_end = run_end;
    }
    if (status != ZX_OK && pinned_end > offset) {
        UnpinLocked(offset, pinned_end - offset);
    }
    lock_.Release();
    return status;
}

zx_status_t VmObjectPaged::PinLocked(uint64_t offset, uint64_t len) {
    canary_.Assert();

    // verify that the range is within the object
    if (unlikely(!InRange(offset, len, size_)))
        return ZX_ERR_OUT_OF_RANGE;

    if (unlikely(len == 0))
        return ZX_OK;

    const uint64_t start_page_offset = ROUNDDOWN(offset, PAGE_SIZE);
    const uint64_t end_page_offset = ROUNDUP(offset + len, PAGE_SIZE);

    uint64_t expected_next_off = start_page_offset;
    zx_status_t status = page_list_.ForEveryPageInRange(
        [this, &expected_next_off](const VmPageOrMarker* slot, uint64_t off)
            TA_NO_THREAD_SAFETY_ANALYSIS {
            // A marker has no page to pin, so the range is not fully committed.
            if (off != expected_next_off || !slot->IsPage()) {
                return ZX_ERR_NOT_FOUND;
            }

            vm_page_t* p = slot->Page();
            DEBUG_ASSERT(p->state == VM_PAGE_STATE_OBJECT);
            if (p->object.pin_count == VM_PAGE_OBJECT_MAX_PIN_COUNT) {
                return ZX_ERR_UNAVAILABLE;
            }

            p->object.pin_count++;
            if (p->object.pin_count == 1) {
                MoveToWiredLocked(p, off);
            }
            expected_next_off = off + PAGE_SIZE;
            return ZX_ERR_NEXT;
        },
        start_page_offset, end_page_offset);

    if (status == ZX_OK && expected_next_off != end_page_offset) {
        status = ZX_ERR_NOT_FOUND;
    }
    if (status != ZX_OK) {
        UnpinLocked(start_page_offset, expected_next_off - start_page_offset);
        return status;
    }

    return ZX_OK;
}

void VmObjectPaged::Unpin(uint64_t offset, uint64_t len) {
    AutoLock a(&lock_);
    UnpinLocked(offset, len);
}

void VmObjectPaged::UnpinLocked(uint64_t offset, uint64_t len) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());

    // verify that the range is within the object
    ASSERT(InRange(offset, len, size_));

    if (unlikely(len == 0))
        return;

    const uint64_t start_page_offset = ROUNDDOWN(offset, PAGE_SIZE);
    const uint64_t end_page_offset = ROUNDUP(offset + len, PAGE_SIZE);

    uint64_t expected_next_off = start_page_offset;
    zx_status_t status = page_list_.ForEveryPageInRange(
        [this, &expected_next_off](const VmPageOrMarker* slot, uint64_t off)
            TA_NO_THREAD_SAFETY_ANALYSIS {
            if (off != expected_next_off || !slot->IsPage()) {
                return ZX_ERR_NOT_FOUND;
            }

            vm_page_t* p = slot->Page();
            DEBUG_ASSERT(p->state == VM_PAGE_STATE_OBJECT);
            ASSERT(p->object.pin_count > 0);
            p->object.pin_count--;
            if (p->object.pin_count == 0) {
                MoveToNotWiredLocked(p, off);
            }
            expected_next_off = off + PAGE_SIZE;
            return ZX_ERR_NEXT;
        },
        start_page_offset, end_page_offset);
    ASSERT_MSG(status == ZX_OK && expected_next_off == end_page_offset,
               "Tried to unpin an uncommitted page");
    return;
}

bool VmObjectPaged::AnyPagesPinnedLocked(uint64_t offset, size_t len) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());
    DEBUG_ASSERT(IS_PAGE_ALIGNED(offset));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(len));

    const uint64_t start_page_offset = offset;
    const uint64_t end_page_offset = offset + len;

    bool found_pinned = false;
    page_list_.ForEveryPageInRange(
        [&found_pinned, start_page_offset, end_page_offset](const VmPageOrMarker* p, uint64_t off) {
            DEBUG_ASSERT(off >= start_page_offset && off < end_page_offset);
            if (p->IsPage() && p->Page()->object.pin_count > 0) {
                found_pinned = true;
                return ZX_ERR_STOP;
            }
            return ZX_ERR_NEXT;
        },
        start_page_offset, end_page_offset);

    return found_pinned;
}

void VmObjectPaged::OnParentResizeLocked(uint64_t parent_new_size) {
    // Runs under the shared parent/child lock. An anonymous clone keeps its
    // window and follows the parent through the shrink and any regrowth, as
    // ZX_VMO_CLONE_COPY_ON_WRITE promises: what the parent holds after growing
    // back is what it reads. Its mappings of the parent's freed pages went with
    // the parent's RangeChangeUpdateLocked, which reaches every clone through
    // RangeChangeUpdateFromParentLocked.
    if (!is_pager_backed()) {
        return;
    }
    // A pager-backed clone has upstream's at-least-on-write guarantee, and the
    // pager supplies the regrown range anew: reduce how far this clone may
    // still see into the parent. This only ever shrinks parent_limit_, so a
    // later grow of the parent does not resurrect the severed window.
    const uint64_t visible =
        (parent_new_size > parent_offset_) ? (parent_new_size - parent_offset_) : 0;
    if (visible < parent_limit_) {
        const uint64_t severed_start = visible;
        const uint64_t severed_len = parent_limit_ - visible;
        parent_limit_ = visible;
        // Drop any stale mappings of the now-owned (zero-fill) range so future
        // reads re-fault and see zero instead of the parent's freed or regrown
        // pages.
        RangeChangeUpdateLocked(severed_start, severed_len);
    }
}

zx_status_t VmObjectPaged::ResizeLocked(uint64_t s) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());

    LTRACEF("vmo %p, size %" PRIu64 "\n", this, s);

    // round up the size to the next page size boundary and make sure we dont wrap
    zx_status_t status = RoundSize(s, &s);
    if (status != ZX_OK)
        return status;

    // make sure everything is aligned before we get started
    DEBUG_ASSERT(IS_PAGE_ALIGNED(size_));
    DEBUG_ASSERT(IS_PAGE_ALIGNED(s));

    // see if we're shrinking or expanding the vmo
    if (s < size_) {
        // shrinking
        uint64_t start = s;
        uint64_t end = size_;
        uint64_t len = end - start;

        // bail if there are any pinned pages in the range we're trimming
        if (AnyPagesPinnedLocked(start, len)) {
            return ZX_ERR_BAD_STATE;
        }

        // The kernel supplies zeroes from supply_zero_offset_ to the end of the VMO, so the
        // boundary has to come down with the size. Growing back later does not restore it: the
        // re-grown range holds no pager content either.
        if (is_source_preserving_page_content() && s < supply_zero_offset_) {
            supply_zero_offset_ = s;
        }

        // unmap all of the pages in this range on all the mapping regions
        RangeChangeUpdateLocked(start, len);

        // Let each clone clip its view of this parent to the new size, if it does: a clone in a
        // pager-backed hierarchy does, for good (see OnParentResizeLocked).
        for (auto& child : children_list_) {
            child.OnParentResizeLocked(s);
        }

        // For pager-backed VMOs, tell the page source that the non-resident
        // pages now being trimmed away were "supplied", so any reads blocked
        // waiting for those out-of-bounds pages are woken instead of hanging
        // forever. The gaps in [start, end) are the non-resident ranges:
        // iterate the resident pages in order and report the holes between them
        // (and the tail after the last resident page).
        if (page_source_) {
            uint64_t gap_start = start;
            page_list_.ForEveryPageInRange(
                [this, &gap_start](auto*, uint64_t off) {
                    if (off > gap_start) {
                        page_source_->OnPagesSupplied(gap_start, off - gap_start);
                    }
                    gap_start = off + PAGE_SIZE;
                    return ZX_ERR_NEXT;
                },
                start, end);
            if (gap_start < end) {
                page_source_->OnPagesSupplied(gap_start, end - gap_start);
            }

            // Do the same for writes blocked on a DIRTY request, which only a source that traps
            // dirty transitions can have outstanding. Resolving the whole trimmed range at once
            // is enough: nothing is actually marked dirty, and an offset that could not have a
            // request outstanding simply has none to resolve.
            if (is_source_preserving_page_content() &&
                page_source_->ShouldTrapDirtyTransitions()) {
                page_source_->OnPagesDirtied(start, end - start);
            }
        }

        // iterate through the pages, freeing them
        // TODO: use page_list iterator, move pages to list, free at once
        while (start < end) {
            page_list_.FreePage(start);
            start += PAGE_SIZE;
        }
    } else if (s > size_) {
        // expanding
        // figure the starting and ending page offset that is affected
        uint64_t start = size_;
        uint64_t end = s;
        uint64_t len = end - start;

        // inform all our children or mapping that there's new bits
        RangeChangeUpdateLocked(start, len);
    }

    // save bytewise size
    size_ = s;

    return ZX_OK;
}

zx_status_t VmObjectPaged::Resize(uint64_t s) {
    AutoLock a(&lock_);

    // Only VMOs created resizable (ZX_VMO_RESIZABLE) may be resized. Matches
    // upstream, which returns ZX_ERR_UNAVAILABLE for fixed-size VMOs.
    if (!resizable_) {
        return ZX_ERR_UNAVAILABLE;
    }

    // Pager-backed VMOs are resizable, matching upstream. ResizeLocked notifies
    // the page source of the gaps in the trimmed range so reads blocked on
    // now-out-of-bounds pages are woken. This mirrors the F6 resize path, which
    // predates the zero-interval handling and so needs no extra machinery here.
    return ResizeLocked(s);
}

zx_status_t VmObjectPaged::SetParentOffsetLocked(uint64_t offset) {
    DEBUG_ASSERT(lock_.IsHeld());

    // offset must be page aligned
    if (!IS_PAGE_ALIGNED(offset))
        return ZX_ERR_INVALID_ARGS;

    // TODO: ZX-692 make sure that the accumulated offset of the entire parent chain doesn't wrap 64bit space

    // make sure the size + this offset are still valid
    uint64_t end;
    if (add_overflow(offset, size_, &end)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    parent_offset_ = offset;

    return ZX_OK;
}

// Raises a single DIRTY request covering the run of committed clean pages that the write starts
// on, so a write spanning several pages traps once instead of once per page. Returns
// ZX_ERR_SHOULD_WAIT with |page_request| initialized if the pager has to be asked, and ZX_OK if
// the write can proceed, in which case the per-page fault path supplies or dirties what remains.
zx_status_t VmObjectPaged::PrepareForWriteLocked(uint64_t offset, uint64_t len,
                                                 LazyPageRequest* page_request) {
    canary_.Assert();
    DEBUG_ASSERT(lock_.IsHeld());
    DEBUG_ASSERT(page_request);

    if (!page_source_ || !page_source_->ShouldTrapDirtyTransitions()) {
        return ZX_OK;
    }

    uint64_t end;
    if (add_overflow(offset, len, &end)) {
        return ZX_ERR_OUT_OF_RANGE;
    }
    const uint64_t start = ROUNDDOWN(offset, PAGE_SIZE);
    end = ROUNDUP(end, PAGE_SIZE);

    // Find the first run of pages in the range that need a dirty transition. Pages that are
    // already dirty need no request, so they are skipped over while the run is still empty. What
    // else needs a request depends on which side of supply_zero_offset_ the offset falls on:
    //
    //  - Before the boundary the pager owns the content, so a committed page that is not dirty
    //    needs one, as does a marker, which is a clean zero page the pager supplied. A missing
    //    page has to be read in before it can be dirtied at all, so the scan stops there and
    //    leaves the read to the per-page fault path.
    //
    //  - At and after the boundary the kernel supplies the content as zeroes, so a gap needs one
    //    too: the pager has to take the range on before a real page can replace those zeroes. A
    //    committed page there is always dirty already, since nothing beyond the boundary can be
    //    made clean.
    uint64_t dirty_start = start;
    uint64_t dirty_len = 0;
    for (uint64_t off = start; off < end; off += PAGE_SIZE) {
        const VmPageOrMarker* slot = page_list_.Lookup(off);
        const vm_page_t* p = (slot && slot->IsPage()) ? slot->Page() : nullptr;
        const bool is_marker = slot && slot->IsMarker();
        if (!p && !is_marker && off < supply_zero_offset_) {
            break;
        }
        if (p && vm_page_is_dirty(p)) {
            if (dirty_len > 0) {
                break;
            }
            dirty_start = off + PAGE_SIZE;
            continue;
        }
        dirty_len += PAGE_SIZE;
    }

    if (dirty_len == 0) {
        return ZX_OK;
    }

    VmoDebugInfo vmo_debug_info = {.vmo_ptr = reinterpret_cast<uintptr_t>(this), .vmo_id = 0};
    zx_status_t status = page_source_->RequestDirtyTransition(page_request->get(), dirty_start,
                                                              dirty_len, vmo_debug_info);
    if (status != ZX_OK) {
        return status;
    }

    // The transition was synchronous, which the page source API allows but a user pager never
    // does. Mark the pages dirty, as the per-page path does for its single page. A gap beyond
    // the boundary has no page to mark; the fault path allocates one and marks it dirty.
    for (uint64_t off = dirty_start; off < dirty_start + dirty_len; off += PAGE_SIZE) {
        vm_page_t* p = page_list_.GetPage(off);
        if (!p) {
            continue;
        }
        MarkPageDirtyLocked(p, off);
    }
    return ZX_OK;
}

// perform some sort of copy in/out on a range of the object using a passed in lambda
// for the copy routine

template <typename T>
zx_status_t VmObjectPaged::ReadWriteInternal(uint64_t offset, size_t len, bool write, T copyfunc) {
    canary_.Assert();

    uint64_t end_offset;
    if (add_overflow(offset, len, &end_offset)) {
        return ZX_ERR_OUT_OF_RANGE;
    }

    // The properties this copy requires: cached, and wholly within the VMO. They are checked
    // again after every wait, because waiting drops the lock and the VMO may be resized or have
    // its cache policy changed while it is not held.
    auto check = [this, end_offset]() -> zx_status_t {
        AutoLock a(&lock_);
        if (cache_policy_ != ARCH_MMU_FLAG_CACHED) {
            return ZX_ERR_BAD_STATE;
        }
        if (end_offset > size_) {
            return ZX_ERR_OUT_OF_RANGE;
        }
        return ZX_OK;
    };

    zx_status_t status = check();
    if (status != ZX_OK) {
        return status;
    }
    LazyPageRequest page_request;
    uint64_t src_offset = offset;
    size_t dest_offset = 0;

    while (len > 0) {
        {
            AutoLock a(&lock_);
            status = ZX_OK;
            // Trap the whole run of clean pages this write covers before copying into any of
            // them, so that the pager sees one request for the run rather than one per page.
            if (write) {
                status = PrepareForWriteLocked(src_offset, len, &page_request);
            }
            while (status == ZX_OK && len > 0) {
                size_t page_offset = src_offset % PAGE_SIZE;
                size_t tocopy = MIN(PAGE_SIZE - page_offset, len);

                // fault in the page
                // Look the page up by its own offset, as upstream does: what GetPageLocked records
                // about the page, its place in the page queues included, is per page.
                paddr_t pa;
                status = GetPageLocked(ROUNDDOWN(src_offset, PAGE_SIZE),
                                       VMM_PF_FLAG_SW_FAULT | (write ? VMM_PF_FLAG_WRITE : 0),
                                       write ? DirtyTrackingAction::DirtyAllPagesOnWrite
                                             : DirtyTrackingAction::None,
                                       nullptr, &page_request, nullptr, &pa);
                if (status != ZX_OK)
                    break;

                // compute the kernel mapping of this page
                uint8_t* page_ptr = reinterpret_cast<uint8_t*>(paddr_to_physmap(pa));

                // call the copy routine
                auto err = copyfunc(page_ptr + page_offset, dest_offset, tocopy);
                if (err < 0) {
                    status = err;
                    break;
                }

                src_offset += tocopy;
                dest_offset += tocopy;
                len -= tocopy;
            }
        }

        if (status == ZX_ERR_SHOULD_WAIT) {
            zx_status_t st = page_request->Wait();
            if (st != ZX_OK) {
                return st;
            }
            // A resize while the lock was dropped can have put the rest of the copy out of
            // bounds, which is how a thread waiting on a page that is trimmed away is told to
            // give up rather than ask for it again.
            st = check();
            if (st != ZX_OK) {
                return st;
            }
            continue;
        } else if (status != ZX_OK) {
            return status;
        }
    }

    return ZX_OK;
}

zx_status_t VmObjectPaged::Read(void* _ptr, uint64_t offset, size_t len) {
    canary_.Assert();
    // test to make sure this is a kernel pointer
    if (!is_kernel_address(reinterpret_cast<vaddr_t>(_ptr))) {
        DEBUG_ASSERT_MSG(0, "non kernel pointer passed\n");
        return ZX_ERR_INVALID_ARGS;
    }

    // read routine that just uses a memcpy
    uint8_t* ptr = reinterpret_cast<uint8_t*>(_ptr);
    auto read_routine = [ptr](const void* src, size_t offset, size_t len) -> zx_status_t {
        memcpy(ptr + offset, src, len);
        return ZX_OK;
    };

    return ReadWriteInternal(offset, len, false, read_routine);
}

zx_status_t VmObjectPaged::Write(const void* _ptr, uint64_t offset, size_t len) {
    canary_.Assert();
    // test to make sure this is a kernel pointer
    if (!is_kernel_address(reinterpret_cast<vaddr_t>(_ptr))) {
        DEBUG_ASSERT_MSG(0, "non kernel pointer passed\n");
        return ZX_ERR_INVALID_ARGS;
    }

    // write routine that just uses a memcpy
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(_ptr);
    auto write_routine = [ptr](void* dst, size_t offset, size_t len) -> zx_status_t {
        memcpy(dst, ptr + offset, len);
        return ZX_OK;
    };

    return ReadWriteInternal(offset, len, true, write_routine);
}

zx_status_t VmObjectPaged::Lookup(uint64_t offset, uint64_t len, uint pf_flags,
                                  vmo_lookup_fn_t lookup_fn, void* context) {
    canary_.Assert();
    if (unlikely(len == 0))
        return ZX_ERR_INVALID_ARGS;

    AutoLock a(&lock_);

    // verify that the range is within the object
    if (unlikely(!InRange(offset, len, size_)))
        return ZX_ERR_OUT_OF_RANGE;

    const uint64_t start_page_offset = ROUNDDOWN(offset, PAGE_SIZE);
    const uint64_t end_page_offset = ROUNDUP(offset + len, PAGE_SIZE);

    uint64_t expected_next_off = start_page_offset;
    zx_status_t status = page_list_.ForEveryPageInRange(
        [&expected_next_off, this, pf_flags, lookup_fn, context,
         start_page_offset](VmPageOrMarker* p, uint64_t off) {
            // A marker has no page to hand back, so skip it. The missing offsets are filled in
            // by GetPageLocked when the next page is reached, or after the walk if none is.
            if (!p->IsPage()) {
                return ZX_ERR_NEXT;
            }

            // If some page was missing from our list, run the more expensive
            // GetPageLocked to see if our parent has it.
            for (uint64_t missing_off = expected_next_off; missing_off < off;
                 missing_off += PAGE_SIZE) {

                paddr_t pa;
                zx_status_t status = this->GetPageLocked(missing_off, pf_flags,
                                                         DirtyTrackingAction::None, nullptr,
                                                         nullptr, nullptr, &pa);
                if (status != ZX_OK) {
                    return ZX_ERR_NO_MEMORY;
                }
                const size_t index = (missing_off - start_page_offset) / PAGE_SIZE;
                status = lookup_fn(context, missing_off, index, pa);
                if (status != ZX_OK) {
                    if (unlikely(status == ZX_ERR_NEXT || status == ZX_ERR_STOP)) {
                        status = ZX_ERR_INTERNAL;
                    }
                    return status;
                }
            }

            const size_t index = (off - start_page_offset) / PAGE_SIZE;
            paddr_t pa = p->Page()->paddr();
            zx_status_t status = lookup_fn(context, off, index, pa);
            if (status != ZX_OK) {
                if (unlikely(status == ZX_ERR_NEXT || status == ZX_ERR_STOP)) {
                    status = ZX_ERR_INTERNAL;
                }
                return status;
            }

            expected_next_off = off + PAGE_SIZE;
            return ZX_ERR_NEXT;
        },
        start_page_offset, end_page_offset);
    if (status != ZX_OK) {
        return status;
    }

    // If expected_next_off isn't at the end, there's a gap to process
    for (uint64_t off = expected_next_off; off < end_page_offset; off += PAGE_SIZE) {
        paddr_t pa;
        zx_status_t status = GetPageLocked(off, pf_flags, DirtyTrackingAction::None, nullptr,
                                           nullptr, nullptr, &pa);
        if (status != ZX_OK) {
            return ZX_ERR_NO_MEMORY;
        }
        const size_t index = (off - start_page_offset) / PAGE_SIZE;
        status = lookup_fn(context, off, index, pa);
        if (status != ZX_OK) {
            return status;
        }
    }

    return ZX_OK;
}

zx_status_t VmObjectPaged::ReadUser(user_out_ptr<void> ptr, uint64_t offset, size_t len) {
    canary_.Assert();

    // read routine that uses copy_to_user
    auto read_routine = [ptr](const void* src, size_t offset, size_t len) -> zx_status_t {
        return ptr.byte_offset(offset).copy_array_to_user(src, len);
    };

    return ReadWriteInternal(offset, len, false, read_routine);
}

zx_status_t VmObjectPaged::WriteUser(user_in_ptr<const void> ptr, uint64_t offset, size_t len) {
    canary_.Assert();

    // write routine that uses copy_from_user
    auto write_routine = [ptr](void* dst, size_t offset, size_t len) -> zx_status_t {
        return ptr.byte_offset(offset).copy_array_from_user(dst, len);
    };

    return ReadWriteInternal(offset, len, true, write_routine);
}

zx_status_t VmObjectPaged::LookupUser(uint64_t offset, uint64_t len, user_inout_ptr<paddr_t> buffer,
                                      size_t buffer_size) {
    canary_.Assert();

    uint64_t start_page_offset = ROUNDDOWN(offset, PAGE_SIZE);
    uint64_t end_page_offset = ROUNDUP(offset + len, PAGE_SIZE);
    // compute the size of the table we'll need and make sure it fits in the user buffer
    uint64_t table_size = ((end_page_offset - start_page_offset) / PAGE_SIZE) * sizeof(paddr_t);
    if (unlikely(table_size > buffer_size))
        return ZX_ERR_BUFFER_TOO_SMALL;

    auto copy_to_user = [](void* context, size_t offset, size_t index, paddr_t pa) -> zx_status_t {
        user_inout_ptr<paddr_t>* buffer = static_cast<user_inout_ptr<paddr_t>*>(context);
        return buffer->element_offset(index).copy_to_user(pa);
    };
    // only lookup pages that are already present
    return Lookup(offset, len, 0, copy_to_user, &buffer);
}

zx_status_t VmObjectPaged::InvalidateCache(const uint64_t offset, const uint64_t len) {
    return CacheOp(offset, len, CacheOpType::Invalidate);
}

zx_status_t VmObjectPaged::CleanCache(const uint64_t offset, const uint64_t len) {
    return CacheOp(offset, len, CacheOpType::Clean);
}

zx_status_t VmObjectPaged::CleanInvalidateCache(const uint64_t offset, const uint64_t len) {
    return CacheOp(offset, len, CacheOpType::CleanInvalidate);
}

zx_status_t VmObjectPaged::SyncCache(const uint64_t offset, const uint64_t len) {
    return CacheOp(offset, len, CacheOpType::Sync);
}

zx_status_t VmObjectPaged::CacheOp(const uint64_t start_offset, const uint64_t len,
                                   const CacheOpType type) {
    canary_.Assert();

    if (unlikely(len == 0))
        return ZX_ERR_INVALID_ARGS;

    AutoLock a(&lock_);

    if (unlikely(!InRange(start_offset, len, size_)))
        return ZX_ERR_OUT_OF_RANGE;

    const size_t end_offset = static_cast<size_t>(start_offset + len);
    size_t op_start_offset = static_cast<size_t>(start_offset);

    while (op_start_offset != end_offset) {
        // Offset at the end of the current page.
        const size_t page_end_offset = ROUNDUP(op_start_offset + 1, PAGE_SIZE);

        // This cache op will either terminate at the end of the current page or
        // at the end of the whole op range -- whichever comes first.
        const size_t op_end_offset = MIN(page_end_offset, end_offset);

        const size_t cache_op_len = op_end_offset - op_start_offset;

        const size_t page_offset = op_start_offset % PAGE_SIZE;

        // lookup the physical address of the page, careful not to fault in a new one
        paddr_t pa;
        auto status = GetPageLocked(op_start_offset, 0, DirtyTrackingAction::None, nullptr,
                                    nullptr, nullptr, &pa);

        if (likely(status == ZX_OK)) {
            // Convert the page address to a Kernel virtual address.
            const void* ptr = paddr_to_physmap(pa);
            const addr_t cache_op_addr = reinterpret_cast<addr_t>(ptr) + page_offset;

            LTRACEF("ptr %p op %d\n", ptr, (int)type);

            // Perform the necessary cache op against this page.
            switch (type) {
            case CacheOpType::Invalidate:
                arch_invalidate_cache_range(cache_op_addr, cache_op_len);
                break;
            case CacheOpType::Clean:
                arch_clean_cache_range(cache_op_addr, cache_op_len);
                break;
            case CacheOpType::CleanInvalidate:
                arch_clean_invalidate_cache_range(cache_op_addr, cache_op_len);
                break;
            case CacheOpType::Sync:
                arch_sync_cache_range(cache_op_addr, cache_op_len);
                break;
            }
        }

        op_start_offset += cache_op_len;
    }

    return ZX_OK;
}

zx_status_t VmObjectPaged::GetMappingCachePolicy(uint32_t* cache_policy) {
    AutoLock lock(&lock_);

    *cache_policy = cache_policy_;

    return ZX_OK;
}

zx_status_t VmObjectPaged::SetMappingCachePolicy(const uint32_t cache_policy) {
    // Is it a valid cache flag?
    if (cache_policy & ~ZX_CACHE_POLICY_MASK) {
        return ZX_ERR_INVALID_ARGS;
    }

    AutoLock lock(&lock_);

    // conditions for allowing the cache policy to be set:
    // 1) vmo has no pages committed currently
    // 2) vmo has no mappings
    // 3) vmo has no clones
    // 4) vmo is not a clone
    if (!page_list_.IsEmpty()) {
        return ZX_ERR_BAD_STATE;
    }
    if (!mapping_list_.is_empty()) {
        return ZX_ERR_BAD_STATE;
    }
    if (!children_list_.is_empty()) {
        return ZX_ERR_BAD_STATE;
    }
    if (parent_) {
        return ZX_ERR_BAD_STATE;
    }

    cache_policy_ = cache_policy;

    return ZX_OK;
}

void VmObjectPaged::RangeChangeUpdateFromParentLocked(const uint64_t offset, const uint64_t len) {
    canary_.Assert();

    LTRACEF("offset %#" PRIx64 " len %#" PRIx64 " p_offset %#" PRIx64 " size_ %#" PRIx64 "\n",
            offset, len, parent_offset_, size_);

    // our parent is notifying that a range of theirs changed, see where it intersects
    // with our window onto the parent and pass it on. The window, not size_: past it
    // this clone never sees the parent, and parent_offset_ + parent_limit_ cannot
    // wrap (CloneCOW checked it), where parent_offset_ + size_ can once the clone
    // has grown.
    uint64_t offset_new;
    uint64_t len_new;
    if (!GetIntersect(parent_offset_, fbl::min(size_, parent_limit_), offset, len,
                      &offset_new, &len_new))
        return;

    // if they intersect with us, then by definition the new offset must be >= parent_offset_
    DEBUG_ASSERT(offset_new >= parent_offset_);

    // subtract our offset
    offset_new -= parent_offset_;

    // verify that it's still within range of us
    DEBUG_ASSERT(offset_new + len_new <= size_);

    LTRACEF("new offset %#" PRIx64 " new len %#" PRIx64 "\n",
            offset_new, len_new);

    // pass it on
    // TODO: optimize by not passing on ranges that are completely covered by pages local to this vmo
    RangeChangeUpdateLocked(offset_new, len_new);
}
