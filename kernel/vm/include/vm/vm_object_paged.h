// Copyright 2016 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <assert.h>
#include <fbl/array.h>
#include <fbl/auto_lock.h>
#include <fbl/canary.h>
#include <fbl/intrusive_double_list.h>
#include <fbl/macros.h>
#include <fbl/ref_counted.h>
#include <fbl/ref_ptr.h>
#include <kernel/mutex.h>
#include <lib/user_copy/user_ptr.h>
#include <list.h>
#include <stdint.h>
#include <vm/pmm.h>
#include <vm/vm.h>
#include <vm/vm_aspace.h>
#include <vm/vm_object.h>
#include <vm/vm_page_list.h>
#include <vm/vm_page_or_marker.h>
#include <vm/page_source.h>
#include <zircon/thread_annotations.h>
#include <zircon/types.h>

// the main VM object type, holding a list of pages
class VmObjectPaged final : public VmObject {
public:
    static zx_status_t Create(uint32_t pmm_alloc_flags, uint64_t size, fbl::RefPtr<VmObject>* vmo);

    // Create a VMO backed by a contiguous range of physical memory.  The
    // returned vmo has all of its pages committed, and does not allow
    // decommitting them.
    static zx_status_t CreateContiguous(uint32_t pmm_alloc_flags, uint64_t size,
                                        uint8_t alignment_log2, fbl::RefPtr<VmObject>* vmo);

    static zx_status_t CreateExternal(fbl::RefPtr<PageSource> src, uint32_t options, uint64_t size,
                                      fbl::RefPtr<VmObjectPaged>* vmo);

    static zx_status_t CreateFromROData(const void* data, size_t size, fbl::RefPtr<VmObject>* vmo);

    zx_status_t Resize(uint64_t size) override;
    zx_status_t ResizeLocked(uint64_t size) override TA_REQ(lock_);
    uint64_t size() const override
        // TODO: Figure out whether it's safe to lock here without causing
        // any deadlocks.
        TA_NO_THREAD_SAFETY_ANALYSIS { return size_; }
    bool is_paged() const override { return true; }
    bool is_contiguous() const override { return is_contiguous_; }
    bool is_pager_backed() const override
        TA_NO_THREAD_SAFETY_ANALYSIS {
#if WITH_USER_PAGER
        // A detached VMO keeps its page source, so it stays pager-backed, as upstream's does.
        return page_source_ || (parent_ && parent_->is_pager_backed());
#else
        // Only the pager gives a VMO a page source, so nothing is pager-backed without it, and a
        // fault need not walk up the clone chain to learn that at every level.
        return false;
#endif
    }

    size_t AllocatedPagesInRange(uint64_t offset, uint64_t len) const override;

    zx_status_t CommitRange(uint64_t offset, uint64_t len, uint64_t* committed) override;
    zx_status_t DecommitRange(uint64_t offset, uint64_t len, uint64_t* decommitted) override;
    zx_status_t HintRange(uint64_t offset, uint64_t len, EvictionHint hint) override;

    zx_status_t Pin(uint64_t offset, uint64_t len) override;
    zx_status_t CommitRangePinned(uint64_t offset, uint64_t len, bool write) override;
    void Unpin(uint64_t offset, uint64_t len) override;

    zx_status_t Read(void* ptr, uint64_t offset, size_t len) override;
    zx_status_t Write(const void* ptr, uint64_t offset, size_t len) override;
    zx_status_t Lookup(uint64_t offset, uint64_t len, uint pf_flags,
                       vmo_lookup_fn_t lookup_fn, void* context) override;

    zx_status_t ReadUser(user_out_ptr<void> ptr, uint64_t offset, size_t len) override;
    zx_status_t WriteUser(user_in_ptr<const void> ptr, uint64_t offset, size_t len) override;

    zx_status_t LookupUser(uint64_t offset, uint64_t len, user_inout_ptr<paddr_t> buffer,
                           size_t buffer_size) override;

    void Dump(uint depth, bool verbose) override;

    zx_status_t InvalidateCache(const uint64_t offset, const uint64_t len) override;
    zx_status_t CleanCache(const uint64_t offset, const uint64_t len) override;
    zx_status_t CleanInvalidateCache(const uint64_t offset, const uint64_t len) override;
    zx_status_t SyncCache(const uint64_t offset, const uint64_t len) override;

    zx_status_t GetPageLocked(uint64_t offset, uint pf_flags, DirtyTrackingAction mark_dirty,
                              list_node* free_list, LazyPageRequest* page_request,
                              vm_page_t**, paddr_t*) override
        // Calls a Locked method of the parent, which confuses analysis.
        TA_NO_THREAD_SAFETY_ANALYSIS;

    zx_status_t CloneCOW(uint64_t offset, uint64_t size, bool copy_name,
                         fbl::RefPtr<VmObject>* clone_vmo) override
        // Calls a Locked method of the child, which confuses analysis.
        TA_NO_THREAD_SAFETY_ANALYSIS;

    void RangeChangeUpdateFromParentLocked(uint64_t offset, uint64_t len) override
        // Called under the parent's lock, which confuses analysis.
        TA_NO_THREAD_SAFETY_ANALYSIS;

    zx_status_t GetMappingCachePolicy(uint32_t* cache_policy) override;
    zx_status_t SetMappingCachePolicy(const uint32_t cache_policy) override;

    // Pager support implementation.
    zx_status_t SupplyPages(uint64_t offset, uint64_t len, VmPageSpliceList* pages) override;
    zx_status_t FailPageRequests(uint64_t offset, uint64_t len, zx_status_t error_status) override;
    zx_status_t DirtyPages(uint64_t offset, uint64_t len) override;
    zx_status_t EnumerateDirtyRanges(uint64_t offset, uint64_t len,
                                     DirtyRangeEnumerateFunction&& dirty_range_fn) override;
    zx_status_t WritebackBegin(uint64_t offset, uint64_t len) override;
    zx_status_t WritebackEnd(uint64_t offset, uint64_t len) override;
    void DetachSource() override;

    zx_status_t TakePages(uint64_t offset, uint64_t len, VmPageSpliceList* pages) override;

    // Whether an eviction request should honor the sticky always_need hint on a page.
    enum class EvictionHintAction : uint8_t {
        Follow,
        Ignore,
    };

    // Attempts to evict |page|, expected to be resident at |offset|. Returns true only if the page
    // was from this VMO and was evicted, in which case the caller takes ownership of the page.
    // Eviction fails (returns false) if the page is no longer here, is pinned or dirty, or carries
    // the always_need hint while |hint_action| is Follow. The page is unmapped and removed from the
    // page list and its page queue; the caller is responsible for freeing it.
    bool RemovePageForEviction(vm_page_t* page, uint64_t offset, EvictionHintAction hint_action);

    uint32_t ScanForZeroPages(bool reclaim) override;

    // Attempts to dedup |page|, expected to be resident at |offset|, back to a zero
    // page marker. Returns true only if the page was from this VMO, still held nothing
    // but zeroes and was replaced by a marker, in which case the page has already been
    // freed. This is the single-page form the scanner drives from the unswappable zero
    // fork queue; ScanForZeroPages is the whole-VMO form.
    bool DedupZeroPage(vm_page_t* page, uint64_t offset);

    // maximum size of a VMO is one page less than the full 64bit range
    static const uint64_t MAX_SIZE = ROUNDDOWN(UINT64_MAX, PAGE_SIZE);

private:
    // private constructor (use Create())
    VmObjectPaged(uint32_t pmm_alloc_flags, uint64_t size, fbl::RefPtr<VmObject> parent,
                  bool is_contiguous, fbl::RefPtr<PageSource> page_source = nullptr,
                  bool resizable = true);

    // private destructor, only called from refptr
    ~VmObjectPaged() override;
    friend fbl::RefPtr<VmObjectPaged>;

    DISALLOW_COPY_ASSIGN_AND_MOVE(VmObjectPaged);

    // Clip this clone's view of its parent when the parent is resized smaller.
    void OnParentResizeLocked(uint64_t parent_new_size) override
        TA_NO_THREAD_SAFETY_ANALYSIS;

    // perform a cache maintenance operation against the vmo.
    enum class CacheOpType { Invalidate,
                             Clean,
                             CleanInvalidate,
                             Sync };
    zx_status_t CacheOp(const uint64_t offset, const uint64_t len, const CacheOpType type);

    // add a page to the object
    zx_status_t AddPage(vm_page_t* p, uint64_t offset);
    // |zero_fork| says the page is a private copy the fault path has just made of
    // content that was all zeroes, making it a candidate for the scanner to dedup
    // back to a marker. See AddPageToPageQueuesLocked.
    zx_status_t AddPageLocked(vm_page_t* p, uint64_t offset, bool zero_fork = false) TA_REQ(lock_);

    // Overload accepting a VmPageOrMarker, so a zero page marker can be stored as
    // well as a page. On success |p| is left empty, the slot having taken what it
    // held. |overwrite| says which existing content may be displaced: None refuses
    // any, Zero additionally allows a marker to be replaced (which is how a zero
    // page is promoted to a real one), and NonZero allows a page as well. A
    // displaced page is handed back through |released_page| for the caller to free
    // once the lock is dropped, so a caller passing NonZero must supply it.
    zx_status_t AddPageLocked(VmPageOrMarker* p, uint64_t offset, CanOverwriteContent overwrite,
                              vm_page_t** released_page, bool do_range_update) TA_REQ(lock_);

    // Classifies a page that has just become resident in this VMO's page_list_ into
    // the appropriate page queue. This is the single Set choke point: every path that
    // inserts a real (VM_PAGE_STATE_OBJECT) page into page_list_ calls this exactly
    // once after a successful add. Pages directly owned by a pager-backed VMO (this
    // object has its own page_source_) are placed in the pager-backed queue with a
    // backlink; all other resident pages (anonymous VMOs and local COW copies) are
    // placed in the unswappable queue. Non-OBJECT pages (e.g. wired pages inserted by
    // CreateFromROData) are skipped, matching the page-queue invariant that only
    // object pages are classified.
    // A |zero_fork| page goes instead into the unswappable zero fork queue, which is
    // where the scanner looks for pages it can dedup back to a marker. The queue is a
    // hint only: the page is unswappable either way, and the scanner revalidates the
    // contents under the VMO lock before deduping.
    void AddPageToPageQueuesLocked(vm_page_t* p, uint64_t offset, bool zero_fork = false)
        TA_REQ(lock_);

    // Whether zero pages in this VMO may be deduped at all. False for VMOs the scan
    // cannot read efficiently or cannot safely unmap, independent of any one page.
    bool CanDedupZeroPagesLocked() TA_REQ(lock_);

    // Moves resident pages in the range into the DontNeed page queue so they are
    // reclaimed ahead of other pager-backed pages. Best effort: only applies to
    // pages owned by the VMO with the page source, this one or, through a clone, its
    // parent, that are neither pinned nor dirty.
    void PromoteRangeForReclamationLocked(uint64_t offset, uint64_t len) TA_REQ(lock_);

    // Faults the pages in the range in for reading, waiting on the pager with the lock
    // dropped, then sets the sticky always_need hint on each so the evictor skips it, and
    // marks it accessed. Best effort: only applies to pages owned by the VMO with the page
    // source, this one or, through a clone, its parent; errors skip the page.
    void ProtectRangeFromReclamationLocked(uint64_t offset, uint64_t len) TA_REQ(lock_);

    // internal page list routine
    void AddPageToArray(size_t index, vm_page_t* p);

    zx_status_t PinLocked(uint64_t offset, uint64_t len) TA_REQ(lock_);
    // CommitRangePinned's path for a pin for writing of a VMO with a page source.
    zx_status_t CommitRangePinnedForWrite(uint64_t offset, uint64_t end) TA_EXCL(lock_);
    void UnpinLocked(uint64_t offset, uint64_t len) TA_REQ(lock_);

    // internal check if any pages in a range are pinned
    bool AnyPagesPinnedLocked(uint64_t offset, size_t len) TA_REQ(lock_);

    // internal read/write routine that takes a templated copy function to help share some code
    template <typename T>
    zx_status_t ReadWriteInternal(uint64_t offset, size_t len, bool write, T copyfunc);

    // Asks the page source to dirty the run of committed clean pages that starts at |offset|,
    // before a write copies into them. Mirrors VmCowPages::PrepareForWriteLocked in upstream.
    zx_status_t PrepareForWriteLocked(uint64_t offset, uint64_t len,
                                      LazyPageRequest* page_request) TA_REQ(lock_);

    // Moves supply_zero_offset_ forward over any pages committed immediately after it, within
    // [start_offset, end_offset). Mirrors VmCowPages::TryAdvanceSupplyZeroOffsetLocked in
    // upstream: those pages hold content the kernel no longer has to supply as zeroes, and
    // moving the boundary past them lets them join the dirty range that ends at the boundary
    // rather than being reported as a separate one. The range bounds cap the work to what the
    // caller is walking anyway.
    void TryAdvanceSupplyZeroOffsetLocked(uint64_t start_offset, uint64_t end_offset) TA_REQ(lock_);

    // Materializes a zero page at |offset|, which must currently have no page. Used to replace
    // the zeroes the kernel supplies beyond supply_zero_offset_ with a real page once the pager
    // has taken responsibility for the range. With |do_range_update| false the caller drops any
    // stale translation of |offset| itself, so that a loop can do it once for its whole range.
    zx_status_t AddZeroPageLocked(uint64_t offset, bool do_range_update = true,
                                  list_node* free_list = nullptr) TA_REQ(lock_);

    // Records an access to |page|, which this VMO owns, for page aging. Ported from
    // VmCowPages::UpdateOnAccessLocked (upstream): only a page that can be evicted is tracked,
    // and a hardware fault is left to the page table accessed bits.
    void UpdateOnAccessLocked(vm_page_t* page, uint pf_flags) TA_REQ(lock_);

    // Marks |p|, this VMO's page at |offset|, dirty, taking it out of any writeback in flight, and,
    // if it is one of the pager's pages, moves it to the Dirty queue, where the evictor does not
    // look. The Dirty case of upstream's VmCowPages::UpdateDirtyStateLocked.
    void MarkPageDirtyLocked(vm_page_t* p, uint64_t offset) TA_REQ(lock_);
    // Marks |p|, this VMO's page at |offset|, clean, and, if it is one of the pager's pages, moves
    // it back to the newest pager backed queue. The Clean case of upstream's
    // VmCowPages::UpdateDirtyStateLocked.
    void MarkPageCleanLocked(vm_page_t* p, uint64_t offset) TA_REQ(lock_);

    // Move |p|, this VMO's page at |offset|, into the Wired queue as it is first pinned, and back
    // out of it as it is last unpinned. While a page is pinned its dirty and clean transitions
    // leave it in the Wired queue, as in later upstream releases.
    void MoveToWiredLocked(vm_page_t* p, uint64_t offset) TA_REQ(lock_);
    void MoveToNotWiredLocked(vm_page_t* p, uint64_t offset) TA_REQ(lock_);

    // Upstream's has_pager_backlinks_locked(): whether this VMO's own pages are the pager's, which
    // upstream keeps out of zero page de-duplication. A detached VMO keeps its source and still
    // counts. A clone of a pager-backed VMO holds no source and does not; its pages are its own.
    bool has_pager_backlinks_locked() const TA_REQ(lock_) {
        return is_source_preserving_page_content();
    }

    // Upstream's is_source_preserving_page_content(). A content-preserving source (the user
    // pager) owns the VMO's content, which is what makes the kernel-supplied zeroes beyond
    // supply_zero_offset_, and dirty tracking over them, meaningful.
    bool is_source_preserving_page_content() const {
        return page_source_ && page_source_->properties().is_preserving_page_content;
    }

    // set our offset within our parent
    zx_status_t SetParentOffsetLocked(uint64_t o) TA_REQ(lock_);

    // Returns the page source of the root of this clone hierarchy (the only VMO
    // that can own one), or null if none. Mirrors VmCowPages::GetRootPageSourceLocked
    // in upstream. The clone hierarchy shares a single lock, so walking parents is
    // safe under lock_.
    fbl::RefPtr<PageSource> GetRootPageSourceLocked() const TA_REQ(lock_);

    // The pager operations act on the page source, so a VMO without one answers them with
    // ZX_ERR_BAD_STATE. A detached VMO keeps its source, as upstream's does, so that writeback and
    // dirty range queries still work on the pages a detach leaves behind; the operations that need
    // the pager itself check CheckPageSourceAttachedLocked instead.
    zx_status_t CheckPageSourceLocked() const TA_REQ(lock_) {
        return page_source_ ? ZX_OK : ZX_ERR_BAD_STATE;
    }

    // Supplying, dirtying and failing a range need a pager to act for, so as upstream they answer
    // ZX_ERR_BAD_STATE once the VMO has been detached, as well as on a VMO without a page source.
    zx_status_t CheckPageSourceAttachedLocked() const TA_REQ(lock_) {
        return page_source_ && !page_source_->is_detached() ? ZX_OK : ZX_ERR_BAD_STATE;
    }

    // members
    uint64_t size_ TA_GUARDED(lock_) = 0;
    uint64_t parent_offset_ TA_GUARDED(lock_) = 0;
    // For a COW clone, the offset (in this object's space) below which pages may
    // still be sourced from the parent: the window the clone was made with, so
    // growing the clone does not show it more of the parent. For a pager-backed
    // clone it is also clipped to what the parent shows at creation, and
    // reduced when the parent shrinks (never raised), so a re-grown parent does
    // not resurrect the window. An anonymous clone's is never reduced: within its
    // window it follows the parent. Unused (0) for objects without a parent.
    uint64_t parent_limit_ TA_GUARDED(lock_) = 0;
    uint32_t pmm_alloc_flags_ TA_GUARDED(lock_) = PMM_ALLOC_FLAG_ANY;
    uint32_t cache_policy_ TA_GUARDED(lock_) = ARCH_MMU_FLAG_CACHED;
    const bool is_contiguous_;
    // Whether zx_vmo_set_size() is permitted. User VMOs created without
    // ZX_VMO_RESIZABLE are fixed-size; kernel-internal VMOs default to resizable.
    const bool resizable_;

    // a tree of pages
    VmPageList page_list_ TA_GUARDED(lock_);

    // Pager members.
    fbl::RefPtr<PageSource> page_source_;
    // For a content-preserving source, the offset from which the kernel supplies zeroes instead
    // of asking the pager. It starts at the size, so nothing is implicitly zero to begin with,
    // and is clipped down when the VMO shrinks. A grow deliberately leaves it behind: the range
    // the grow opens up has no pager content behind it, so the kernel owns it, and the pager has
    // to be told about all of it -- gaps included -- as dirty. UINT64_MAX for every other VMO,
    // which keeps all of them before the boundary and so unaffected.
    uint64_t supply_zero_offset_ TA_GUARDED(lock_) = UINT64_MAX;
};
