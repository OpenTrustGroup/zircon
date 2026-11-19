// SPDX-License-Identifier: MIT

// Copyright 2020 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include "test_helper.h"

#include <fbl/alloc_checker.h>
#include <vm/scanner.h>
#include <vm/vm_page_list.h>

namespace vm_unittest {

zx_status_t make_uncommitted_pager_vmo(size_t num_pages, bool trap_dirty, bool resizable,
                                       fbl::RefPtr<VmObjectPaged>* out_vmo) {
  fbl::AllocChecker ac;
  fbl::RefPtr<StubPageProvider> pager =
      fbl::MakeRefCountedChecked<StubPageProvider>(&ac, trap_dirty);
  if (!ac.check()) {
    return ZX_ERR_NO_MEMORY;
  }

  fbl::RefPtr<PageSource> src = fbl::MakeRefCountedChecked<PageSource>(&ac, fbl::move(pager));
  if (!ac.check()) {
    return ZX_ERR_NO_MEMORY;
  }

  // Upstream passes its VmObjectPaged::kResizable; this tree's CreateExternal takes the syscall's
  // option bits instead.
  fbl::RefPtr<VmObjectPaged> vmo;
  zx_status_t status = VmObjectPaged::CreateExternal(
      fbl::move(src), resizable ? ZX_VMO_RESIZABLE : 0, num_pages * PAGE_SIZE, &vmo);
  if (status != ZX_OK) {
    return status;
  }

  *out_vmo = fbl::move(vmo);
  return ZX_OK;
}

zx_status_t make_committed_pager_vmo(size_t num_pages, bool trap_dirty, bool resizable,
                                     vm_page_t** out_pages, fbl::RefPtr<VmObjectPaged>* out_vmo) {
  // Disable the scanner so we can safely submit our aux vmo and query pages without eviction
  // happening.
  AutoVmScannerDisable scanner_disable;

  // Create a pager backed VMO and jump through some hoops to pre-fill pages for it so we do not
  // actually take any page faults.
  fbl::RefPtr<VmObjectPaged> vmo;
  zx_status_t status = make_uncommitted_pager_vmo(num_pages, trap_dirty, resizable, &vmo);
  if (status != ZX_OK) {
    return status;
  }

  fbl::RefPtr<VmObject> aux_vmo;
  status = VmObjectPaged::Create(0, num_pages * PAGE_SIZE, &aux_vmo);
  if (status != ZX_OK) {
    return status;
  }

  status = aux_vmo->CommitRange(0, num_pages * PAGE_SIZE, nullptr);
  if (status != ZX_OK) {
    return status;
  }

  // [PORT-BLOCKED] The 2018 pmm has no loaned pages, so there is nothing to stack-own between
  // taking the pages and supplying them.
  /*
  __UNINITIALIZED StackOwnedLoanedPagesInterval raii_interval;
  */

  VmPageSpliceList splice_list;
  status = aux_vmo->TakePages(0, num_pages * PAGE_SIZE, &splice_list);
  if (status != ZX_OK) {
    return status;
  }

  status = vmo->SupplyPages(0, num_pages * PAGE_SIZE, &splice_list);
  if (status != ZX_OK) {
    return status;
  }

  // Upstream fetches each page with VmObjectPaged::GetPage, which this tree does not have. Lookup
  // reports the physical address of each committed page instead, with no fault flags, so it only
  // finds what was supplied above.
  auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) {
    static_cast<vm_page_t**>(context)[index] = paddr_to_vm_page(pa);
    return ZX_OK;
  };
  status = vmo->Lookup(0, num_pages * PAGE_SIZE, 0, lookup_fn, out_pages);
  if (status != ZX_OK) {
    return status;
  }

  *out_vmo = fbl::move(vmo);
  return ZX_OK;
}

}  // namespace vm_unittest
