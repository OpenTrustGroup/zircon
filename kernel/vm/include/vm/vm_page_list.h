// Copyright 2016 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <err.h>
#include <fbl/canary.h>
#include <fbl/intrusive_double_list.h>
#include <fbl/intrusive_wavl_tree.h>
#include <fbl/macros.h>
#include <fbl/unique_ptr.h>
#include <vm/vm.h>
#include <vm/vm_page_or_marker.h>
#include <zircon/types.h>

struct vm_page;
class VmPageList;

class VmPageListNode final : public fbl::WAVLTreeContainable<fbl::unique_ptr<VmPageListNode>> {
public:
    explicit VmPageListNode(uint64_t offset);
    ~VmPageListNode();

    DISALLOW_COPY_ASSIGN_AND_MOVE(VmPageListNode);

    static const size_t kPageFanOut = 16;

    // accessors
    uint64_t offset() const { return obj_offset_; }
    uint64_t GetKey() const { return obj_offset_; }

    // for every page or marker in the node call the passed in function
    template <typename T>
    zx_status_t ForEveryPage(T func, uint64_t start_offset, uint64_t end_offset) {
        return ForEveryPage(this, func, start_offset, end_offset);
    }

    // for every page or marker in the node call the passed in function
    template <typename T>
    zx_status_t ForEveryPage(T func, uint64_t start_offset, uint64_t end_offset) const {
        return ForEveryPage(this, func, start_offset, end_offset);
    }

    // Returns a reference to the slot at |index|, which may be empty, a page, or a marker.
    const VmPageOrMarker& Lookup(size_t index) const {
        canary_.Assert();
        DEBUG_ASSERT(index < kPageFanOut);
        return pages_[index];
    }

    VmPageOrMarker& Lookup(size_t index) {
        canary_.Assert();
        DEBUG_ASSERT(index < kPageFanOut);
        return pages_[index];
    }

    // A node is empty if it holds neither a page nor a marker. A node holding only markers is not
    // empty: dropping it would lose them.
    bool IsEmpty() const {
        for (const auto& p : pages_) {
            if (!p.IsEmpty()) {
                return false;
            }
        }
        return true;
    }

    // Returns true if there are still allocated vm_page_t's owned by this node.
    bool HasNoPages() const {
        for (const auto& p : pages_) {
            if (p.IsPage()) {
                return false;
            }
        }
        return true;
    }

private:
    // Shared by the const and non-const ForEveryPage, so that the slot the callback receives is
    // const exactly when the node is.
    template <typename S, typename T>
    static zx_status_t ForEveryPage(S self, T func, uint64_t start_offset, uint64_t end_offset) {
        DEBUG_ASSERT(IS_PAGE_ALIGNED(start_offset) && IS_PAGE_ALIGNED(end_offset));
        size_t start = 0;
        size_t end = kPageFanOut;
        if (start_offset > self->obj_offset_) {
            start = (start_offset - self->obj_offset_) / PAGE_SIZE;
        }
        if (end_offset < self->obj_offset_) {
            return ZX_ERR_NEXT;
        }
        if (end_offset < self->obj_offset_ + kPageFanOut * PAGE_SIZE) {
            end = (end_offset - self->obj_offset_) / PAGE_SIZE;
        }
        for (size_t i = start; i < end; i++) {
            if (!self->pages_[i].IsEmpty()) {
                zx_status_t status = func(&self->pages_[i], self->obj_offset_ + i * PAGE_SIZE);
                if (unlikely(status != ZX_ERR_NEXT)) {
                    return status;
                }
            }
        }
        return ZX_ERR_NEXT;
    }

    fbl::Canary<fbl::magic("PLST")> canary_;

    uint64_t obj_offset_ = 0;
    VmPageOrMarker pages_[kPageFanOut];
};

// The pre-marker upstream VmPageSpliceList (Fuchsia commit ef9c451ba83) ported to
// the 2018 tree: value-type head_/tail_ nodes plus a middle tree, rather than F7's
// Lookup()/list_skew_ arrangement. The slots hold a VmPageOrMarker as upstream's
// do, so a zero page marker survives being taken out of one VMO and supplied to
// another. See the note on VmPageList::TakePages in vm_page_list.cpp.
class VmPageSpliceList final {
public:
    VmPageSpliceList();
    VmPageSpliceList(VmPageSpliceList&& other);
    VmPageSpliceList& operator=(VmPageSpliceList&& other);
    ~VmPageSpliceList();

    // Pops the next page or marker off of the splice.
    VmPageOrMarker Pop();

    // Returns true after the whole collection has been processed by Pop.
    bool IsDone() const { return pos_ >= length_; }

    DISALLOW_COPY_AND_ASSIGN_ALLOW_MOVE(VmPageSpliceList);

private:
    VmPageSpliceList(uint64_t offset, uint64_t length);
    void FreeAllPages();

    uint64_t offset_;
    uint64_t length_;
    uint64_t pos_ = 0;

    // VmPageListNode is not movable, so head_/tail_ are value members (rather than
    // upstream's C++17 `= VmPageListNode(0)`, which relied on guaranteed copy
    // elision unavailable in the 2018 C++14 build); moves transfer node contents
    // via move_vm_page_list_node.
    VmPageListNode head_{0};
    fbl::WAVLTree<uint64_t, fbl::unique_ptr<VmPageListNode>> middle_;
    VmPageListNode tail_{0};

    friend class VmPageList;
};

class VmPageList final {
public:
    VmPageList();
    ~VmPageList();

    DISALLOW_COPY_ASSIGN_AND_MOVE(VmPageList);

    // The largest range a page list holds, as upstream's VmPageList::MAX_SIZE: one node short of
    // the full 64-bit range, so that the end of every node, one past its last page, still fits in
    // a uint64_t. The walks compute a node's end that way, and for a node at the very top of the
    // offset space it would wrap to 0.
    static constexpr uint64_t MAX_SIZE =
        ROUNDDOWN(UINT64_MAX, VmPageListNode::kPageFanOut * PAGE_SIZE);

    // walk the page tree, calling the passed in function on every tree node
    template <typename T>
    zx_status_t ForEveryPage(T per_page_func) {
        for (auto& pl : list_) {
            zx_status_t status = pl.ForEveryPage(per_page_func, pl.offset(),
                                                 pl.offset() + pl.kPageFanOut * PAGE_SIZE);
            if (unlikely(status != ZX_ERR_NEXT)) {
                if (status == ZX_ERR_STOP) {
                    break;
                }
                return status;
            }
        }
        return ZX_OK;
    }

    // walk the page tree, calling the passed in function on every tree node
    template <typename T>
    zx_status_t ForEveryPage(T per_page_func) const {
        for (auto& pl : list_) {
            zx_status_t status = pl.ForEveryPage(per_page_func, pl.offset(),
                                                 pl.offset() + pl.kPageFanOut * PAGE_SIZE);
            if (unlikely(status != ZX_ERR_NEXT)) {
                if (status == ZX_ERR_STOP) {
                    break;
                }
                return status;
            }
        }
        return ZX_OK;
    }

    // walk the page tree, calling the passed in function on every tree node
    template <typename T>
    zx_status_t ForEveryPageInRange(T per_page_func, uint64_t start_offset, uint64_t end_offset) {
        DEBUG_ASSERT(IS_PAGE_ALIGNED(start_offset) && IS_PAGE_ALIGNED(end_offset));
        // Find the first node with a start after start_offset; if start_offset
        // is in a node, it'll be in the one before it.
        auto start = --list_.upper_bound(start_offset);
        if (!start.IsValid()) {
            start = list_.begin();
        }
        const auto end = list_.lower_bound(end_offset);
        for (auto itr = start; itr != end; ++itr) {
            auto& pl = *itr;
            zx_status_t status = pl.ForEveryPage(per_page_func, start_offset, end_offset);
            if (unlikely(status != ZX_ERR_NEXT)) {
                if (status == ZX_ERR_STOP) {
                    break;
                }
                return status;
            }
        }
        return ZX_OK;
    }

    template <typename T>
    zx_status_t ForEveryPageInRange(T per_page_func, uint64_t start_offset,
                                    uint64_t end_offset) const {
        DEBUG_ASSERT(IS_PAGE_ALIGNED(start_offset) && IS_PAGE_ALIGNED(end_offset));
        // Find the first node with a start after start_offset; if start_offset
        // is in a node, it'll be in the one before it.
        auto start = --list_.upper_bound(start_offset);
        if (!start.IsValid()) {
            start = list_.begin();
        }
        const auto end = list_.lower_bound(end_offset);
        for (auto itr = start; itr != end; ++itr) {
            auto& pl = *itr;
            zx_status_t status = pl.ForEveryPage(per_page_func, start_offset, end_offset);
            if (unlikely(status != ZX_ERR_NEXT)) {
                if (status == ZX_ERR_STOP) {
                    break;
                }
                return status;
            }
        }
        return ZX_OK;
    }

    // Walk the range [start_offset, end_offset), calling |per_page_func| on every
    // slot that holds a page or a marker and |per_gap_func| once per maximal run of
    // offsets whose slot is empty. Both callbacks follow the enumeration protocol:
    // ZX_ERR_NEXT to carry on, ZX_ERR_STOP to end the walk, any other value to abort
    // it. A gap is reported as a half-open [start, end) offset range.
    //
    // The walk is layered on ForEveryPageInRange rather than on VmPageListNode,
    // because a run of empty offsets can span nodes that are themselves absent from
    // the tree, which a per-node walk cannot see.
    template <typename PAGE_FUNC, typename GAP_FUNC>
    zx_status_t ForEveryPageAndGapInRange(PAGE_FUNC per_page_func, GAP_FUNC per_gap_func,
                                          uint64_t start_offset, uint64_t end_offset) {
        DEBUG_ASSERT(IS_PAGE_ALIGNED(start_offset) && IS_PAGE_ALIGNED(end_offset));
        uint64_t expected_off = start_offset;
        bool stopped = false;
        zx_status_t status = ForEveryPageInRange(
            [&](VmPageOrMarker* p, uint64_t off) {
                if (off > expected_off) {
                    zx_status_t st = per_gap_func(expected_off, off);
                    if (unlikely(st != ZX_ERR_NEXT)) {
                        stopped = true;
                        return st;
                    }
                }
                expected_off = off + PAGE_SIZE;
                zx_status_t st = per_page_func(p, off);
                if (unlikely(st != ZX_ERR_NEXT)) {
                    stopped = true;
                }
                return st;
            },
            start_offset, end_offset);
        // A callback that ended the walk has already had its say, and an error has to
        // reach the caller unchanged; either way the trailing gap is not reported.
        if (status != ZX_OK || stopped) {
            return status;
        }
        if (expected_off < end_offset) {
            zx_status_t st = per_gap_func(expected_off, end_offset);
            if (unlikely(st != ZX_ERR_NEXT && st != ZX_ERR_STOP)) {
                return st;
            }
        }
        return ZX_OK;
    }

    zx_status_t AddPage(vm_page*, uint64_t offset);
    // Returns the page at |offset|, or nullptr if the slot is empty or holds a
    // marker. Callers that have to tell those two apart use Lookup instead.
    vm_page* GetPage(uint64_t offset);

    // Returns the slot at |offset|, or nullptr if no node is allocated for it. A
    // returned slot may still be empty. The pointer is valid until the list is
    // destroyed or a page is added to or removed from it.
    const VmPageOrMarker* Lookup(uint64_t offset) const;
    VmPageOrMarker* Lookup(uint64_t offset);

    // As Lookup, but allocates the node if there is none. Returns nullptr only if
    // the allocation fails.
    VmPageOrMarker* LookupOrAllocate(uint64_t offset);

    // Empties the slot at |offset|, freeing the node if that leaves it empty. A page
    // is returned to the caller, which takes ownership; a marker is simply dropped.
    VmPageOrMarker RemoveContent(uint64_t offset);

    // Removes the page at |offset| from the list, returning it via |page_out|.
    // Returns true if a page was present. Used by TakePages.
    bool RemovePage(uint64_t offset, vm_page** page_out);
    zx_status_t FreePage(uint64_t offset);
    size_t FreeAllPages();
    bool IsEmpty();

    // Pager support.
    VmPageSpliceList TakePages(uint64_t offset, uint64_t length);

private:
    fbl::WAVLTree<uint64_t, fbl::unique_ptr<VmPageListNode>> list_;
};
