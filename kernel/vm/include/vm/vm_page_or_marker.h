// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ZIRCON_KERNEL_VM_INCLUDE_VM_VM_PAGE_OR_MARKER_H_
#define ZIRCON_KERNEL_VM_INCLUDE_VM_VM_PAGE_OR_MARKER_H_

#include <vm/page.h>

// RAII helper for representing owned pages in a page list node. This supports being in one of
// three states
//  * Empty - Contains nothing
//  * Page p - Contains a vm_page 'p'. This 'p' is considered owned by this wrapper and
//             `ReleasePage` must be called to give up ownership.
//  * Marker - Indicates that whilst not a page, it is also not empty. Markers can be used to
//             separate the distinction between "there's no page because we've deduped to the zero
//             page" and "there's no page because our parent contains the content".
//
// Upstream declares this alongside VmPageList; here it has its own header because the 2018
// vm_page_list.h is included far more widely and the type is also needed on its own by ported
// upstream signatures.
class VmPageOrMarker {
public:
    VmPageOrMarker() : page_(nullptr) {}
    ~VmPageOrMarker() { DEBUG_ASSERT(!IsPage()); }
    VmPageOrMarker(VmPageOrMarker&& other) : page_(other.Release()) {}
    VmPageOrMarker(const VmPageOrMarker&) = delete;
    VmPageOrMarker& operator=(const VmPageOrMarker&) = delete;

    // Returns a reference to the underlying vm_page*. Is only valid to call if `IsPage` is true.
    vm_page* Page() const {
        DEBUG_ASSERT(IsPage());
        return page_;
    }

    // If this is a page, moves the underlying vm_page* out and returns it. After this IsPage will
    // be false and IsEmpty will be true.
    vm_page* ReleasePage() {
        DEBUG_ASSERT(IsPage());
        return Release();
    }

    // Drops a marker, leaving the slot empty. Only valid to call if `IsMarker` is true.
    void ReleaseMarker() {
        DEBUG_ASSERT(IsMarker());
        page_ = nullptr;
    }

    bool IsPage() const { return !IsMarker() && !IsEmpty(); }

    bool IsMarker() const { return page_ == RawMarker(); }

    bool IsEmpty() const { return page_ == nullptr; }

    VmPageOrMarker& operator=(VmPageOrMarker&& other) {
        // Forbid overriding a page, as that would leak it.
        DEBUG_ASSERT(!IsPage());
        page_ = other.Release();
        return *this;
    }

    bool operator==(const VmPageOrMarker& other) const { return page_ == other.page_; }

    bool operator!=(const VmPageOrMarker& other) const { return page_ != other.page_; }

    static VmPageOrMarker Empty() { return VmPageOrMarker(nullptr); }

    static VmPageOrMarker Marker() { return VmPageOrMarker(RawMarker()); }

    static VmPageOrMarker Page(vm_page* p) {
        DEBUG_ASSERT(p);
        return VmPageOrMarker(p);
    }

private:
    explicit VmPageOrMarker(vm_page* p) : page_(p) {}

    static vm_page* RawMarker() { return reinterpret_cast<vm_page*>(1); }

    vm_page* Release() {
        vm_page* p = page_;
        page_ = nullptr;
        return p;
    }

    vm_page* page_;
};

// Upstream tags for AddPageLocked overwrite policy. None fills only an empty slot, Zero may also
// replace a marker, which is how a zero page is promoted to a real one, and NonZero may replace
// a page too, handing the displaced page back to the caller.
enum class CanOverwriteContent { None, Zero, NonZero };

#endif  // ZIRCON_KERNEL_VM_INCLUDE_VM_VM_PAGE_OR_MARKER_H_
