// SPDX-License-Identifier: BSD-3-Clause

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Pager tests written for this tree. pager.cpp and pager-writeback.cpp are kept close to
// upstream so that they re-diff cleanly, so tests of our own go here instead.

#include <string.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/object.h>

#include <fbl/array.h>
#include <fbl/atomic.h>
#include <fbl/auto_call.h>
#include <fbl/type_support.h>
#include <lib/zx/bti.h>
#include <lib/zx/pmt.h>
#include <lib/zx/port.h>
#include <lib/zx/vmar.h>
#include <lib/zx/vmo.h>
#include <zircon/syscalls/iommu.h>

#include "test_helper.h"
#include "test_thread.h"
#include "userpager.h"

__BEGIN_CDECLS
__WEAK extern zx_handle_t get_root_resource(void);
__END_CDECLS

namespace pager_tests {

static uint64_t CommittedBytes(const zx::vmo& vmo) {
  zx_info_vmo_t info;
  if (vmo.get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr) != ZX_OK) {
    return UINT64_MAX;
  }
  return info.committed_bytes;
}

// Tests that a write through a mapping to a gap beyond the resize boundary raises a dirty
// request, the same as that write through zx_vmo_write does. The fault path reaches the VMO
// directly, without going through the read/write path that raises the request for a syscall.
TEST(PagerLocal, ResizeDirtyRequestMapped) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY | ZX_VMO_RESIZABLE, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // Resize the VMO up, leaving pages 1 and 2 as gaps the kernel supplies zeroes for.
  ASSERT_TRUE(vmo->Resize(3));

  // Write to page 2 through the mapping.
  TestThread t([vmo]() -> bool {
    auto buf = reinterpret_cast<uint8_t*>(vmo->GetBaseAddr() + 2 * zx_system_get_page_size());
    *buf = 0xaa;
    return true;
  });
  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(t.WaitForBlocked());

  // No read requests seen, and a dirty request for page 2 only.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 2, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 2, 1));

  ASSERT_TRUE(t.Wait());

  // Verify the VMO contents. Page 1 is still an untouched gap, so it reads as zero.
  fbl::Array<uint8_t> expected(new uint8_t[3 * zx_system_get_page_size()](),
                               3 * zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  expected[2 * zx_system_get_page_size()] = 0xaa;
  ASSERT_TRUE(check_buffer_data(vmo, 0, 3, expected.get(), true));

  // Verify dirty ranges. Page 1 is a gap reported as zero, page 2 holds the written page.
  zx_vmo_dirty_range_t ranges[] = {{1, 1, ZX_VMO_DIRTY_RANGE_IS_ZERO}, {2, 1, 0}};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, ranges, sizeof(ranges) / sizeof(zx_vmo_dirty_range_t)));
}

// Tests that committing a gap beyond the resize boundary of a VMO that traps dirty transitions
// raises a dirty request, as upstream does, rather than failing: the committed page starts out
// dirty, so the pager has to approve it.
TEST(PagerLocal, ResizeCommitDirtyRequest) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY | ZX_VMO_RESIZABLE, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // Resize the VMO up, leaving pages 1 and 2 as gaps the kernel supplies zeroes for.
  ASSERT_TRUE(vmo->Resize(3));

  // Commit the whole VMO. Page 0 is already there; pages 1 and 2 need the pager's approval.
  TestThread t([vmo]() -> bool {
    return vmo->vmo().op_range(ZX_VMO_OP_COMMIT, 0, 3 * zx_system_get_page_size(), nullptr, 0) ==
           ZX_OK;
  });
  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(t.WaitForBlocked());

  // No read requests, and a dirty request for the first gap page.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 1, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 1, 2));

  ASSERT_TRUE(t.Wait());
  ASSERT_EQ(3 * zx_system_get_page_size(), CommittedBytes(vmo->vmo()));
}

// Tests that writing a clone over a gap beyond its parent's resize boundary copies the zeroes
// into the clone without committing a page in the parent, as a write to a clone only reads its
// parent.
TEST(PagerLocal, ResizeCloneWriteLeavesParentGap) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_RESIZABLE, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));
  ASSERT_TRUE(vmo->Resize(2));
  ASSERT_EQ(zx_system_get_page_size(), CommittedBytes(vmo->vmo()));

  auto clone = vmo->Clone();
  ASSERT_NOT_NULL(clone);
  uint64_t data = 0xdeadbeef;
  ASSERT_OK(clone->vmo().write(&data, zx_system_get_page_size(), sizeof(data)));

  // The clone holds the written page; the parent still holds only the page it was supplied.
  ASSERT_EQ(zx_system_get_page_size(), CommittedBytes(clone->vmo()));
  ASSERT_EQ(zx_system_get_page_size(), CommittedBytes(vmo->vmo()));
  uint64_t parent_data = 1;
  ASSERT_OK(vmo->vmo().read(&parent_data, zx_system_get_page_size(), sizeof(parent_data)));
  ASSERT_EQ(0u, parent_data);
}

// Tests that a clone of a pager-backed clone stays the child of the clone it was made from, even
// when that clone holds no page of its own: the middle clone has a child, the new clone names it
// as its parent, and shrinking the middle clone cuts the new clone's view of the pager's pages.
TEST(PagerLocal, CloneOfCloneStaysChild) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmo(2, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 2));
  const uint64_t page_size = zx_system_get_page_size();

  zx::vmo clone;
  ASSERT_OK(vmo->vmo().clone(ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * page_size, &clone));
  zx::vmo clone2;
  ASSERT_OK(clone.clone(ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * page_size, &clone2));

  zx_signals_t pending = 0;
  ASSERT_EQ(ZX_ERR_TIMED_OUT, clone.wait_one(ZX_VMO_ZERO_CHILDREN, zx::time(), &pending));
  ASSERT_EQ(0u, pending & ZX_VMO_ZERO_CHILDREN);

  zx_info_handle_basic_t clone_basic;
  ASSERT_OK(clone.get_info(ZX_INFO_HANDLE_BASIC, &clone_basic, sizeof(clone_basic), nullptr,
                           nullptr));
  zx_info_vmo_t clone2_info;
  ASSERT_OK(clone2.get_info(ZX_INFO_VMO, &clone2_info, sizeof(clone2_info), nullptr, nullptr));
  ASSERT_EQ(clone_basic.koid, clone2_info.parent_koid);

  uint64_t parent_data = 0;
  ASSERT_OK(vmo->vmo().read(&parent_data, page_size, sizeof(parent_data)));
  ASSERT_NE(0u, parent_data);
  ASSERT_OK(clone.set_size(page_size));
  ASSERT_OK(clone.set_size(2 * page_size));
  uint64_t data = 1;
  ASSERT_OK(clone2.read(&data, page_size, sizeof(data)));
  ASSERT_EQ(0u, data);

  clone2.reset();
  ASSERT_OK(clone.wait_one(ZX_VMO_ZERO_CHILDREN, zx::time(), &pending));
}

// Tests that populating a mapping over zero pages the pager supplied neither commits pages nor
// raises a request. Populating a mapping is not a write to the content, so the markers stay for a
// fault to resolve, and a read through the mapping sees zeroes. This holds whether or not the VMO
// traps dirty transitions; without the trap, nothing else would stop a marker being replaced.
static void MapRangeOverMarkers(uint32_t options) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  constexpr uint64_t kNumPages = 2;
  const uint64_t len = kNumPages * zx_system_get_page_size();
  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(kNumPages, options, &vmo));

  // Supply the pages from a VMO with nothing committed, which leaves markers behind.
  zx::vmo empty;
  ASSERT_OK(zx::vmo::create(len, 0, &empty));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, kNumPages, fbl::move(empty)));
  ASSERT_EQ(0u, CommittedBytes(vmo->vmo()));

  zx_vaddr_t ptr;
  ASSERT_OK(zx::vmar::root_self().map(
      0, vmo->vmo(), 0, len,
      ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE | ZX_VM_FLAG_MAP_RANGE, &ptr));

  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
  ASSERT_EQ(0u, CommittedBytes(vmo->vmo()));

  auto buf = reinterpret_cast<volatile uint64_t*>(ptr + zx_system_get_page_size());
  ASSERT_EQ(0u, *buf);
  ASSERT_EQ(0u, CommittedBytes(vmo->vmo()));

  ASSERT_OK(zx_vmar_unmap(zx_vmar_root_self(), ptr, len));
}

TEST(PagerLocal, MapRangeOverMarkers) { MapRangeOverMarkers(ZX_VMO_TRAP_DIRTY); }

TEST(PagerLocal, MapRangeOverMarkersNoTrap) { MapRangeOverMarkers(0); }

// Tests that writing a clone over a zero page its parent was supplied copies the zeroes into the
// clone and leaves the parent's marker alone, as a write to a clone only reads its parent.
TEST(PagerLocal, CloneWriteLeavesParentMarker) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmo(1, &vmo));
  zx::vmo empty;
  ASSERT_OK(zx::vmo::create(zx_system_get_page_size(), 0, &empty));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1, fbl::move(empty)));
  ASSERT_EQ(0u, CommittedBytes(vmo->vmo()));

  auto clone = vmo->Clone();
  ASSERT_NOT_NULL(clone);
  uint64_t data = 0xdeadbeef;
  ASSERT_OK(clone->vmo().write(&data, 0, sizeof(data)));

  ASSERT_EQ(zx_system_get_page_size(), CommittedBytes(clone->vmo()));
  ASSERT_EQ(0u, CommittedBytes(vmo->vmo()));
  uint64_t parent_data = 1;
  ASSERT_OK(vmo->vmo().read(&parent_data, 0, sizeof(parent_data)));
  ASSERT_EQ(0u, parent_data);
}

// Tests that committing a range in which a missing page comes before a zero page the pager
// supplied sends the read request on its own, and then a dirty request for the marker once the
// read is answered. The two cannot share a request.
TEST(PagerLocal, CommitGapThenMarker) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(2, ZX_VMO_TRAP_DIRTY, &vmo));

  // Page 0 is missing; page 1 is supplied as zeroes, which leaves a marker.
  zx::vmo empty;
  ASSERT_OK(zx::vmo::create(zx_system_get_page_size(), 0, &empty));
  ASSERT_TRUE(pager.SupplyPages(vmo, 1, 1, fbl::move(empty)));

  TestThread t([vmo]() -> bool {
    return vmo->vmo().op_range(ZX_VMO_OP_COMMIT, 0, 2 * zx_system_get_page_size(), nullptr, 0) ==
           ZX_OK;
  });
  ASSERT_TRUE(t.Start());

  // The read for page 0 comes first, and covers only that page.
  ASSERT_TRUE(pager.WaitForPageRead(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // Then the marker asks to be dirtied.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 1, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 1, 1));

  ASSERT_TRUE(t.Wait());
  ASSERT_EQ(2 * zx_system_get_page_size(), CommittedBytes(vmo->vmo()));
}

// Tests that a page the pager supplies starts out clean even when writing it into the aux VMO left
// it marked dirty there, so it is not reported dirty and a write to it still asks the pager first.
TEST(PagerLocal, SupplyDirtiedAuxPageIsClean) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));

  // The second write finds the page the first one committed, which marks it dirty.
  zx::vmo aux;
  ASSERT_OK(zx::vmo::create(zx_system_get_page_size(), 0, &aux));
  uint64_t data = 0x1;
  ASSERT_OK(aux.write(&data, 0, sizeof(data)));
  data = 0x2;
  ASSERT_OK(aux.write(&data, 0, sizeof(data)));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1, fbl::move(aux)));

  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  TestThread t([vmo]() -> bool {
    uint64_t data = 0x3;
    return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());
}

// Tests that the ALWAYS_NEED hint leaves zero content alone: zero pages the pager supplied and the
// gap a resize leaves past the end of the supplied range are neither committed nor dirtied, and
// no DIRTY request is raised. Only a page the pager has to supply is brought in.
TEST(PagerLocal, AlwaysNeedLeavesZeroContent) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(2, ZX_VMO_TRAP_DIRTY | ZX_VMO_RESIZABLE, &vmo));

  // Page 0 is missing, page 1 is supplied as zeroes, and page 2 is a gap past the resize.
  zx::vmo empty;
  ASSERT_OK(zx::vmo::create(zx_system_get_page_size(), 0, &empty));
  ASSERT_TRUE(pager.SupplyPages(vmo, 1, 1, fbl::move(empty)));
  ASSERT_TRUE(vmo->Resize(3));

  TestThread t([vmo]() -> bool {
    return vmo->vmo().op_range(ZX_VMO_OP_ALWAYS_NEED, 0, 3 * zx_system_get_page_size(), nullptr,
                               0) == ZX_OK;
  });
  ASSERT_TRUE(t.Start());

  // Only the missing page is read in.
  ASSERT_TRUE(pager.WaitForPageRead(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());

  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
  ASSERT_EQ(zx_system_get_page_size(), CommittedBytes(vmo->vmo()));
  zx_vmo_dirty_range_t range = {2, 1, ZX_VMO_DIRTY_RANGE_IS_ZERO};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));
}

// Tests that the ALWAYS_NEED hint is best effort, as upstream has it: a page the pager fails is
// skipped and the hint goes on to the next, and a VMO the hint does not apply to still succeeds
// even where it could not be read.
TEST(PagerLocal, AlwaysNeedIsBestEffort) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmo(2, &vmo));

  TestThread t([vmo]() -> bool {
    return vmo->vmo().op_range(ZX_VMO_OP_ALWAYS_NEED, 0, 2 * zx_system_get_page_size(), nullptr,
                               0) == ZX_OK;
  });
  ASSERT_TRUE(t.Start());

  ASSERT_TRUE(pager.WaitForPageRead(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.FailPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WaitForPageRead(vmo, 1, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.SupplyPages(vmo, 1, 1));
  ASSERT_TRUE(t.Wait());

  // An uncached anonymous VMO cannot be read through the kernel's mapping, but it takes no hint.
  zx::vmo anon;
  ASSERT_OK(zx::vmo::create(zx_system_get_page_size(), 0, &anon));
  ASSERT_OK(anon.set_cache_policy(ZX_CACHE_POLICY_UNCACHED));
  ASSERT_OK(anon.op_range(ZX_VMO_OP_ALWAYS_NEED, 0, zx_system_get_page_size(), nullptr, 0));
}

// Tests that, as upstream, the pager cannot supply, dirty or fail the pages of a VMO it has
// detached, while it can still write them back and query their dirty ranges.
TEST(PagerLocal, OpsAfterDetach) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.DetachVmo(vmo));

  const uint64_t len = zx_system_get_page_size();
  zx::vmo aux;
  ASSERT_OK(zx::vmo::create(len, 0, &aux));
  ASSERT_EQ(ZX_ERR_BAD_STATE, pager.pager().supply_pages(vmo->vmo(), 0, len, aux, 0));
  ASSERT_EQ(ZX_ERR_BAD_STATE, pager.pager().op_range(ZX_PAGER_OP_DIRTY, vmo->vmo(), 0, len, 0));
  ASSERT_EQ(ZX_ERR_BAD_STATE,
            pager.pager().op_range(ZX_PAGER_OP_FAIL, vmo->vmo(), 0, len, ZX_ERR_IO));
  ASSERT_OK(pager.pager().op_range(ZX_PAGER_OP_WRITEBACK_BEGIN, vmo->vmo(), 0, len, 0));
  ASSERT_OK(pager.pager().op_range(ZX_PAGER_OP_WRITEBACK_END, vmo->vmo(), 0, len, 0));
  zx_vmo_dirty_range_t range;
  uint64_t num_ranges = 1;
  ASSERT_OK(zx_pager_query_dirty_ranges(pager.pager().get(), vmo->vmo().get(), 0, len, &range,
                                        sizeof(range), &num_ranges, nullptr));
  ASSERT_EQ(0u, num_ranges);
}

// Tests that a detach leaves a pinned page to whoever pinned it. The detach used to free every
// page, pinned or not, so the unpin found no page there and hit an always-on ASSERT. Upstream
// asserts that nothing is pinned instead. In a release build F7 then keeps every page, and from
// abb780818e97 on it frees the pinned ones along with the rest.
TEST(PagerLocal, DetachKeepsPinnedPage) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmo(2, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 2));
  const uint64_t page_size = zx_system_get_page_size();
  ASSERT_EQ(2 * page_size, CommittedBytes(vmo->vmo()));

  zx::handle iommu;
  zx::bti bti;
  zx::pmt pmt;
  zx_iommu_desc_dummy_t desc;
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  ASSERT_OK(zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                            iommu.reset_and_get_address()));
  ASSERT_OK(zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()));
  zx_paddr_t addr;
  ASSERT_OK(bti.pin(ZX_BTI_PERM_READ, vmo->vmo(), 0, page_size, &addr, 1, &pmt));

  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // Only the page that was not pinned is gone.
  ASSERT_EQ(page_size, CommittedBytes(vmo->vmo()));

  ASSERT_OK(pmt.unpin());

  // The unpin leaves the page too, still readable, until it is evicted like any clean page. A
  // read of the page the detach freed still fails. Nothing should evict in between: the kernel
  // evicts by itself only when memory runs low, and the tests that ask for an eviction wait for it.
  ASSERT_EQ(page_size, CommittedBytes(vmo->vmo()));
  ASSERT_TRUE(vmo->CheckVmo(0, 1));
  uint8_t data;
  ASSERT_EQ(ZX_ERR_BAD_STATE, vmo->vmo().read(&data, page_size, sizeof(data)));
}

// Tests that the pager is told a VMO is complete only once the VMO is gone, not when its last
// handle closes, as upstream does: a mapping keeps the VMO alive past its handles.
TEST(PagerLocal, CompleteWaitsForMapping) {
  zx::pager pager;
  ASSERT_OK(zx::pager::create(0, &pager));
  zx::port port;
  ASSERT_OK(zx::port::create(0, &port));

  constexpr uint64_t kKey = 0x5a5a;
  const uint64_t page_size = zx_system_get_page_size();
  zx::vmo vmo;
  ASSERT_OK(zx_pager_create_vmo(pager.get(), 0, port.get(), kKey, page_size,
                                vmo.reset_and_get_address()));
  zx_vaddr_t addr;
  ASSERT_OK(zx::vmar::root_self().map(0, vmo, 0, page_size, ZX_VM_PERM_READ, &addr));
  vmo.reset();

  // The mapping still holds the VMO, so nothing is complete yet.
  zx_port_packet_t packet;
  ASSERT_EQ(ZX_ERR_TIMED_OUT, port.wait(zx::time(0), &packet, 1));

  // Unmapping drops the last reference, and the VMO is complete.
  ASSERT_OK(zx::vmar::root_self().unmap(addr, page_size));
  ASSERT_OK(port.wait(zx::time(0), &packet, 1));
  EXPECT_EQ(kKey, packet.key);
  EXPECT_EQ(ZX_PKT_TYPE_PAGE_REQUEST, packet.type);
  EXPECT_EQ(ZX_PAGER_VMO_COMPLETE, packet.page_request.command);
}

// Tests that a fault through a mapping that outlives the VMO's last handle still asks the pager
// for the page, as upstream does, rather than failing because the handle closed. The pager has no
// handle left to supply the page with, so the fault waits until the pager goes away, or until
// kernel.userpager.overtime_timeout_seconds runs out.
TEST(PagerLocal, MappingOutlivesHandleRefaults) {
  zx::pager pager;
  ASSERT_OK(zx::pager::create(0, &pager));
  zx::port port;
  ASSERT_OK(zx::port::create(0, &port));

  constexpr uint64_t kKey = 0xa5a5;
  const uint64_t page_size = zx_system_get_page_size();
  zx::vmo vmo;
  ASSERT_OK(zx_pager_create_vmo(pager.get(), 0, port.get(), kKey, page_size,
                                vmo.reset_and_get_address()));
  zx_vaddr_t addr;
  ASSERT_OK(zx::vmar::root_self().map(0, vmo, 0, page_size, ZX_VM_PERM_READ, &addr));
  vmo.reset();

  TestThread t([addr]() -> bool {
    return *reinterpret_cast<volatile uint8_t*>(addr) == 0;
  });
  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(t.WaitForBlocked());

  // The request was sent before the thread blocked on it.
  zx_port_packet_t packet;
  ASSERT_OK(port.wait(zx::time(0), &packet, 1));
  EXPECT_EQ(kKey, packet.key);
  EXPECT_EQ(ZX_PKT_TYPE_PAGE_REQUEST, packet.type);
  EXPECT_EQ(ZX_PAGER_VMO_READ, packet.page_request.command);
  EXPECT_EQ(0u, packet.page_request.offset);
  EXPECT_EQ(page_size, packet.page_request.length);

  // Closing the pager fails the request, and the fault with it.
  pager.reset();
  ASSERT_TRUE(t.WaitForCrash(addr, ZX_ERR_BAD_STATE));

  ASSERT_OK(zx::vmar::root_self().unmap(addr, page_size));
}

// Tests that a page written through a pager-backed VMO stays through a reclaim of all evictable
// memory, and that once the pager has written it back, the next reclaim evicts it. A second VMO
// with a clean page shows when the first reclaim has run. Eviction runs only with the root
// resource, so this runs under userboot core-tests.
TEST(PagerLocal, DirtyPageSurvivesReclaim) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  zx::pager pager;
  ASSERT_OK(zx::pager::create(0, &pager));
  zx::port port;
  ASSERT_OK(zx::port::create(0, &port));

  const uint64_t page_size = zx_system_get_page_size();
  zx::vmo vmo;
  ASSERT_OK(zx_pager_create_vmo(pager.get(), 0, port.get(), 0, page_size,
                                vmo.reset_and_get_address()));
  zx::vmo sentinel;
  ASSERT_OK(zx_pager_create_vmo(pager.get(), 0, port.get(), 1, page_size,
                                sentinel.reset_and_get_address()));

  const uint64_t data = 0x292;
  zx::vmo aux;
  ASSERT_OK(zx::vmo::create(page_size, 0, &aux));
  ASSERT_OK(aux.write(&data, 0, sizeof(data)));
  ASSERT_OK(pager.supply_pages(vmo, 0, page_size, aux, 0));
  ASSERT_OK(zx::vmo::create(page_size, 0, &aux));
  ASSERT_OK(aux.write(&data, 0, sizeof(data)));
  ASSERT_OK(pager.supply_pages(sentinel, 0, page_size, aux, 0));

  // Dirty the first VMO's page.
  ASSERT_OK(vmo.write(&data, 0, sizeof(data)));

  constexpr char kRotate[] = "scanner rotate_queue";
  constexpr char kReclaimAll[] = "scanner reclaim_all";
  auto reclaim_all = [&]() {
    // Age the pages enough to be eligible for eviction, then reclaim.
    for (int i = 0; i < 3; i++) {
      ASSERT_OK(zx_debug_send_command(get_root_resource(), kRotate, strlen(kRotate)));
    }
    ASSERT_OK(zx_debug_send_command(get_root_resource(), kReclaimAll, strlen(kReclaimAll)));
  };

  reclaim_all();
  // Eviction is asynchronous. Poll until the clean page is gone, relying on the test timeout if it
  // never is.
  while (CommittedBytes(sentinel) != 0) {
    zx::nanosleep(zx::deadline_after(zx::msec(50)));
  }
  // The dirty page stays.
  EXPECT_EQ(page_size, CommittedBytes(vmo));

  // Write the page back, and it can be evicted.
  ASSERT_OK(pager.op_range(ZX_PAGER_OP_WRITEBACK_BEGIN, vmo, 0, page_size, 0));
  ASSERT_OK(pager.op_range(ZX_PAGER_OP_WRITEBACK_END, vmo, 0, page_size, 0));
  reclaim_all();
  while (CommittedBytes(vmo) != 0) {
    zx::nanosleep(zx::deadline_after(zx::msec(50)));
  }
}

// The tests below are upstream's tests of what a detach does to dirty pages, as they stand at
// 41dd0daea233: those abb780818e97 added, with the request checks 0cbb780e6812 added to them and
// the changes 41dd0daea233 made, all after F7. They live here rather than in pager-writeback.cpp,
// which stays F7's file, so that it can still be re-diffed.

// Convenience macro for tests that want to create VMOs both with and without the ZX_VMO_TRAP_DIRTY
// flag. |base_create_option| specifies the common create options to be used for both cases. The
// test body must use the local variable |create_option| to create VMOs.
#define TEST_WITH_AND_WITHOUT_TRAP_DIRTY(fn_name, base_create_option)                           \
  void fn_name(uint32_t create_option);                                                         \
  TEST(PagerWriteback, fn_name##TrapDirty) { fn_name(base_create_option | ZX_VMO_TRAP_DIRTY); } \
  TEST(PagerWriteback, fn_name##NoTrapDirty) { fn_name(base_create_option); }                   \
  void fn_name(uint32_t create_option)

// Tests that dirty pages can be written back after detach.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(WritebackDirtyPagesAfterDetach, 0) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // Write to a page.
  uint8_t data = 0xaa;
  TestThread t([vmo, data]() -> bool { return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_OK; });
  ASSERT_TRUE(t.Start());

  if (create_option & ZX_VMO_TRAP_DIRTY) {
    // Dirty the page.
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }
  ASSERT_TRUE(t.Wait());

  // We should have committed the page.
  zx_info_vmo_t info;
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);

  // Verify that the page is dirty.
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // Verify that the page is still dirty.
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Should be able to read the page and verify its contents.
  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  memset(expected.get(), data, sizeof(data));
  // We should be able to read the dirty range both through mappings and with a VMO read.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), false));

  // Writeback the page.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // Verify that the page is clean now.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that a newly resized range can be written back after detach.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(WritebackResizedRangeAfterDetach, ZX_VMO_RESIZABLE) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));

  // Resize the VMO up and write a page leaving a gap.
  ASSERT_TRUE(vmo->Resize(3));

  uint8_t data = 0xbb;
  TestThread t([vmo, data]() -> bool {
    return vmo->vmo().write(&data, 2 * zx_system_get_page_size(), sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t.Start());

  if (create_option & ZX_VMO_TRAP_DIRTY) {
    // Dirty the page.
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 2, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 2, 1));
  }
  ASSERT_TRUE(t.Wait());

  // Verify dirty ranges.
  zx_vmo_dirty_range_t ranges[] = {{1, 1, ZX_VMO_DIRTY_RANGE_IS_ZERO}, {2, 1, 0}};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, ranges, sizeof(ranges) / sizeof(zx_vmo_dirty_range_t)));

  // Only the last page should be committed.
  zx_info_vmo_t info;
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // Everything beyond the original size is dirty so should remain intact.
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, ranges, sizeof(ranges) / sizeof(zx_vmo_dirty_range_t)));

  // Verify VMO contents in the dirty range.
  fbl::Array<uint8_t> expected(new uint8_t[3 * zx_system_get_page_size()](),
                               3 * zx_system_get_page_size());
  memset(expected.get() + 2 * zx_system_get_page_size(), data, sizeof(data));
  // We should be able to read the dirty range both through mappings and with a VMO read. This
  // tree's CheckVmar reads |expected| from |offset| on, as CheckVmo does, where upstream's reads it
  // from the start of the VMO.
  ASSERT_TRUE(check_buffer_data(vmo, 1, 2, expected.get() + zx_system_get_page_size(), true));
  ASSERT_TRUE(check_buffer_data(vmo, 1, 2, expected.get() + zx_system_get_page_size(), false));

  // Can writeback the dirty ranges.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 1, 2));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 1, 2));

  // Upstream finds no more dirty pages here. Like F7, this tree cannot yet clean a range beyond
  // supply_zero_offset_, as ResizeWriteback in pager-writeback.cpp shows, so the range stays dirty.
  // TODO(OT-293): Expect no dirty ranges once writeback beyond supply_zero_offset_ is supported.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, ranges, sizeof(ranges) / sizeof(zx_vmo_dirty_range_t)));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that clean pages are decommitted on detach.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(DecommitCleanOnDetach, 0) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // We have one committed page.
  zx_info_vmo_t info;
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);

  // No dirty ranges.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // No dirty ranges.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No committed pages.
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(0, info.committed_bytes);

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that DIRTY requests cannot be generated after detach.
VMO_VMAR_TEST(PagerWriteback, NoDirtyRequestsAfterDetach) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo1;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo1));
  ASSERT_TRUE(pager.SupplyPages(vmo1, 0, 1));

  // Verify that no pages are dirty.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo1, nullptr, 0));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo1));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo1->GetKey(), ZX_TIME_INFINITE));

  // Try to write to the VMO. As we are starting with a clean page, this would have generated a
  // DIRTY request pre-detach, but will now fail.
  if (check_vmar) {
    TestThread t1([vmo1]() -> bool {
      auto ptr = reinterpret_cast<uint8_t*>(vmo1->GetBaseAddr());
      *ptr = 0xaa;
      return true;
    });
    ASSERT_TRUE(t1.Start());
    ASSERT_TRUE(t1.WaitForCrash(vmo1->GetBaseAddr(), ZX_ERR_BAD_STATE));
  } else {
    uint8_t data = 0xaa;
    ASSERT_EQ(ZX_ERR_BAD_STATE, vmo1->vmo().write(&data, 0, sizeof(data)));
  }

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo1, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo1, 0, &offset, &length));

  // No pages are dirty still.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo1, nullptr, 0));

  // Try again but this time with an AwaitingClean page, which would also have generated a DIRTY
  // request before the detach.
  Vmo* vmo2;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo2));
  ASSERT_TRUE(pager.SupplyPages(vmo2, 0, 1));
  ASSERT_TRUE(pager.DirtyPages(vmo2, 0, 1));

  // Verify that the page is dirty.
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo2, &range, 1));

  // Being writeback, putting the page in AwaitingClean.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo2, 0, 1));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo2));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo2->GetKey(), ZX_TIME_INFINITE));

  // Try to write to the VMO. This will fail.
  if (check_vmar) {
    TestThread t2([vmo2]() -> bool {
      auto ptr = reinterpret_cast<uint8_t*>(vmo2->GetBaseAddr());
      *ptr = 0xaa;
      return true;
    });
    ASSERT_TRUE(t2.Start());
    ASSERT_TRUE(t2.WaitForCrash(vmo2->GetBaseAddr(), ZX_ERR_BAD_STATE));
  } else {
    uint8_t data = 0xaa;
    ASSERT_EQ(ZX_ERR_BAD_STATE, vmo2->vmo().write(&data, 0, sizeof(data)));
  }

  // The page is still dirty (AwaitingClean, but not clean yet).
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo2, &range, 1));

  // End the writeback. This should clean the page.
  ASSERT_TRUE(pager.WritebackEndPages(vmo2, 0, 1));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo2, nullptr, 0));

  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo2, 0, &offset, &length));

  // No more requests.
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo2, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo2, 0, &offset, &length));
}

// Tests that detach with a pending DIRTY request fails the request.
VMO_VMAR_TEST(PagerWriteback, DetachWithPendingDirtyRequest) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  // We have one committed page.
  zx_info_vmo_t info;
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(zx_system_get_page_size(), info.committed_bytes);

  // Try to write.
  TestThread t([vmo, check_vmar]() -> bool {
    uint8_t data = 0xaa;
    if (check_vmar) {
      auto ptr = reinterpret_cast<uint8_t*>(vmo->GetBaseAddr());
      *ptr = data;
      return true;
    }
    return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_ERR_BAD_STATE;
  });
  ASSERT_TRUE(t.Start());

  // Wait for the dirty request.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // The thread should terminate.
  if (check_vmar) {
    ASSERT_TRUE(t.WaitForCrash(vmo->GetBaseAddr(), ZX_ERR_BAD_STATE));
  } else {
    ASSERT_TRUE(t.Wait());
  }

  // Verify that no pages are dirty.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No pages are committed.
  ASSERT_OK(vmo->vmo().get_info(ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr));
  ASSERT_EQ(0, info.committed_bytes);

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that resolving (or failing) a DIRTY request after the VMO is detached fails.
TEST(PagerWriteback, ResolveDirtyRequestAfterDetach) {
  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  TestThread t([vmo]() -> bool {
    uint8_t data = 0xaa;
    return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_ERR_BAD_STATE;
  });
  ASSERT_TRUE(t.Start());

  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));

  // Detach the VMO.
  ASSERT_TRUE(pager.DetachVmo(vmo));
  ASSERT_TRUE(pager.WaitForPageComplete(vmo->GetKey(), ZX_TIME_INFINITE));

  // The write should fail.
  ASSERT_TRUE(t.Wait());

  // No more requests seen.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));

  // This should fail.
  ASSERT_FALSE(pager.FailPages(vmo, 0, 1));

  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));

  // Dirtying the page should fail as well.
  ASSERT_FALSE(pager.DirtyPages(vmo, 0, 1));

  // The page was not dirtied.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No more requests.
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}


// Tests that a pin waiting on the pager leaves the BTI free for other pins. The pager's own
// service path may pin through the same BTI, as a block driver serving the pager's reads does.
TEST(PagerLocal, PinWaitLeavesBtiFree) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmo(1, &vmo));
  const uint64_t page_size = zx_system_get_page_size();

  zx::handle iommu;
  zx::bti bti;
  zx_iommu_desc_dummy_t desc;
  ASSERT_OK(zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                            iommu.reset_and_get_address()));
  ASSERT_OK(zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()));

  // The pins are undone once the threads have been joined, however the test ends.
  zx::pmt pmt;
  zx::pmt buffer_pmt;
  auto unpin = fbl::MakeAutoCall([&pmt, &buffer_pmt]() {
    if (pmt) {
      pmt.unpin();
    }
    if (buffer_pmt) {
      buffer_pmt.unpin();
    }
  });

  // The first pin waits for the pager to supply the page.
  TestThread t([&bti, &pmt, vmo, page_size]() -> bool {
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ, vmo->vmo(), 0, page_size, &addr, 1, &pmt) == ZX_OK;
  });

  // Meanwhile the pager pins a buffer of its own through the same BTI.
  zx::vmo buffer;
  ASSERT_OK(zx::vmo::create(page_size, 0, &buffer));
  fbl::atomic<bool> buffer_pinned(false);
  TestThread t2([&bti, &buffer, &buffer_pmt, &buffer_pinned, page_size]() -> bool {
    zx_paddr_t addr;
    bool ok = bti.pin(ZX_BTI_PERM_READ, buffer, 0, page_size, &addr, 1, &buffer_pmt) == ZX_OK;
    buffer_pinned.store(true);
    return ok;
  });

  // However the test ends, the first pin's request fails before the threads are joined, so that
  // neither pin is left waiting.
  auto fail = fbl::MakeAutoCall([&pager, vmo]() { pager.FailPages(vmo, 0, 1); });

  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(pager.WaitForPageRead(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(t2.Start());
  const zx_time_t deadline = zx_deadline_after(ZX_SEC(10));
  while (!buffer_pinned.load() && zx_clock_get(ZX_CLOCK_MONOTONIC) < deadline) {
    zx_nanosleep(zx_deadline_after(ZX_MSEC(1)));
  }
  const bool pinned_while_waiting = buffer_pinned.load();

  // Supply the page either way, so that both pins finish.
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());
  ASSERT_TRUE(t2.Wait());
  fail.cancel();
  EXPECT_TRUE(pinned_while_waiting);
}

// The tests below are upstream's tests of pinning a pager-backed VMO through a BTI, from
// 4d21a3a590a9 and 08fb29481421, which came after F7: a pin for write dirties the pages, and a
// pinned page stays dirty until it is unpinned. They check upstream's VMO modified state too, which
// this tree does not have, so those checks are left out. They need the root resource for the dummy
// IOMMU, so they run only under userboot.

// Tests that pinning a page for read does not dirty it.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(PinForRead, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin a page for read.
  zx::handle iommu;
  zx::bti bti;
  zx::pmt pmt;
  zx_iommu_desc_dummy_t desc;
  ASSERT_OK(zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                            iommu.reset_and_get_address()));
  ASSERT_OK(zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()));
  zx_paddr_t addr;
  ASSERT_OK(bti.pin(ZX_BTI_PERM_READ, vmo->vmo(), 0, zx_system_get_page_size(), &addr, 1, &pmt));

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that pinning a page for write dirties it.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(PinForWrite, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin a page for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // If we're trapping dirty transitions, the pin will generate a DIRTY request.
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }

  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that a pin for writing asks the pager once per run rather than once per page: one DIRTY
// request for the pages already there, then one READ request for the missing pages after them,
// then one DIRTY request for those, as upstream's pin does.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(PinForWriteBatchesRequests, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  constexpr uint64_t kPages = 8;
  constexpr uint64_t kSupplied = 3;
  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(kPages, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, kSupplied));

  zx::pmt pmt;
  // Declared before the thread, so that it runs once the thread has been joined.
  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr[kPages];
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0,
                   kPages * zx_system_get_page_size(), addr, kPages, &pmt) == ZX_OK;
  });

  // However the test ends, whatever the pin still waits for fails before the thread is joined.
  auto fail = fbl::MakeAutoCall([&pager, vmo]() { pager.FailPages(vmo, 0, kPages); });

  ASSERT_TRUE(t.Start());

  uint64_t offset, length;
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.GetPageDirtyRequest(vmo, ZX_TIME_INFINITE, &offset, &length));
    ASSERT_EQ(0u, offset);
    ASSERT_EQ(kSupplied, length);
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, kSupplied));
  }

  ASSERT_TRUE(pager.GetPageReadRequest(vmo, ZX_TIME_INFINITE, &offset, &length));
  ASSERT_EQ(kSupplied, offset);
  ASSERT_EQ(kPages - kSupplied, length);
  ASSERT_TRUE(pager.SupplyPages(vmo, kSupplied, kPages - kSupplied));

  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.GetPageDirtyRequest(vmo, ZX_TIME_INFINITE, &offset, &length));
    ASSERT_EQ(kSupplied, offset);
    ASSERT_EQ(kPages - kSupplied, length);
    ASSERT_TRUE(pager.DirtyPages(vmo, kSupplied, kPages - kSupplied));
  }

  ASSERT_TRUE(t.Wait());
  fail.cancel();

  zx_vmo_dirty_range_t range = {.offset = 0, .length = kPages, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that a page cannot be marked clean while it is pinned.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(PinnedWriteback, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin a page for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // If we're trapping dirty transitions, the pin will generate a DIRTY request.
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }

  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Try to writeback the VMO. Since it is still pinned, this will be a no-op.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Unpin the VMO and attempt writeback again.
  if (pmt) {
    pmt.unpin();
    pmt.reset();
  }

  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // The VMO should now be clean.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests pinned read with interleaved writeback.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(ReadPinAwaitingClean, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Write to the VMO.
  TestThread t([vmo]() -> bool {
    uint8_t data[zx_system_get_page_size()];
    memset(data, 0xaa, sizeof(data));
    return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t.Start());

  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }
  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  memset(expected.get(), 0xaa, zx_system_get_page_size());
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Begin writeback on the dirty range.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));

  // Pin a page for read.
  zx::pmt pmt;
  zx::handle iommu;
  zx::bti bti;
  zx_iommu_desc_dummy_t desc;
  ASSERT_OK(zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                            iommu.reset_and_get_address()));
  ASSERT_OK(zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()));
  zx_paddr_t addr;
  ASSERT_OK(bti.pin(ZX_BTI_PERM_READ, vmo->vmo(), 0, zx_system_get_page_size(), &addr, 1, &pmt));

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  // End the writeback we started earlier. This should succeed.
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // The VMO should now be clean.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests pinned write with interleaved writeback.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(WritePinAwaitingClean, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, create_option, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Write to the VMO.
  TestThread t1([vmo]() -> bool {
    uint8_t data[zx_system_get_page_size()];
    memset(data, 0xaa, sizeof(data));
    return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t1.Start());

  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }
  ASSERT_TRUE(t1.Wait());

  // Verify contents and dirty ranges.
  memset(expected.get(), 0xaa, zx_system_get_page_size());
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Begin writeback on the dirty range.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));

  // Pin a page for write.
  zx::pmt pmt;
  TestThread t2([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t2.Start());

  // If we're trapping dirty transitions, the pin will generate a DIRTY request.
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }

  ASSERT_TRUE(t2.Wait());

  // End the writeback we started earlier. This should not clean anything.
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Unpin the VMO and attempt writeback again.
  if (pmt) {
    pmt.unpin();
    pmt.reset();
  }

  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // The VMO should now be clean.
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests delayed pinned write with interleaved writeback.
TEST(PagerWriteback, DelayedPinAwaitingClean) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Write to the VMO.
  TestThread t1([vmo]() -> bool {
    uint8_t data[zx_system_get_page_size()];
    memset(data, 0xaa, sizeof(data));
    return vmo->vmo().write(&data[0], 0, sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t1.Start());

  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t1.Wait());

  // Verify contents and dirty ranges.
  memset(expected.get(), 0xaa, zx_system_get_page_size());
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Begin writeback on the dirty range.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));

  // Try to pin for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // We should see a DIRTY request from the pin.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));

  // End the writeback we started earlier. This should succeed as we haven't successfully pinned
  // for write yet.
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // Now succeed the pin attempt.
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Should not be able to writeback while pinned.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests failed pin with interleaved writeback.
TEST(PagerWriteback, FailedPinAwaitingClean) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Write to the VMO.
  TestThread t1([vmo]() -> bool {
    uint8_t data[zx_system_get_page_size()];
    memset(data, 0xaa, sizeof(data));
    return vmo->vmo().write(&data[0], 0, sizeof(data)) == ZX_OK;
  });
  ASSERT_TRUE(t1.Start());

  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t1.Wait());

  // Verify contents and dirty ranges.
  memset(expected.get(), 0xaa, zx_system_get_page_size());
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Begin writeback on the dirty range.
  ASSERT_TRUE(pager.WritebackBeginPages(vmo, 0, 1));

  // Try to pin for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // We should see a DIRTY request from the pin.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));

  // End the writeback we started earlier. This should succeed as we haven't successfully pinned
  // for write yet.
  ASSERT_TRUE(pager.WritebackEndPages(vmo, 0, 1));

  // Fail the pin attempt.
  ASSERT_TRUE(pager.FailPages(vmo, 0, 1));
  ASSERT_TRUE(t.WaitForFailure());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that writing to a page after pinning does not generate additional DIRTY requests.
TEST(PagerWriteback, DirtyAfterPin) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin a page for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // The pin will generate a DIRTY request.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Write to the VMO. This should not generate further DIRTY requests.
  uint8_t data = 0xaa;
  ASSERT_OK(vmo->vmo().write(&data, 0, sizeof(data)));

  // Verify contents and dirty ranges.
  memset(expected.get(), data, sizeof(data));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that pinning an already dirty page does not generate additional DIRTY requests.
TEST(PagerWriteback, PinAfterDirty) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Write to the VMO.
  uint8_t data = 0xaa;
  TestThread t([vmo, data]() -> bool { return vmo->vmo().write(&data, 0, sizeof(data)) == ZX_OK; });

  // We should see a DIRTY request.
  ASSERT_TRUE(t.Start());
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  memset(expected.get(), data, sizeof(data));
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // Pin a page for write. This should not generate further DIRTY requests.
  zx::pmt pmt;
  zx::handle iommu;
  zx::bti bti;
  zx_iommu_desc_dummy_t desc;
  ASSERT_OK(zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                            iommu.reset_and_get_address()));
  ASSERT_OK(zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()));
  zx_paddr_t addr;
  ASSERT_OK(bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                    &addr, 1, &pmt));

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  // No DIRTY requests seen.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that both READ and DIRTY requests are generated as expected when pinning an unpopulated
// range for write.
TEST_WITH_AND_WITHOUT_TRAP_DIRTY(PinForWriteUnpopulated, 0) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(2, create_option, &vmo));
  // Supply only one page so we can fault on the other.
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[2 * zx_system_get_page_size()](),
                               2 * zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 2, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin both pages for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr[2];
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0,
                   2 * zx_system_get_page_size(), addr, 2, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // If we're trapping dirty transitions, the pin will generate a DIRTY request for the page already
  // present.
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  }

  // We should see a READ request for the unpopulated page.
  ASSERT_TRUE(pager.WaitForPageRead(vmo, 1, 1, ZX_TIME_INFINITE));
  ASSERT_TRUE(pager.SupplyPages(vmo, 1, 1));

  // If we're trapping dirty transitions, the pin will generate a DIRTY request for the second page.
  if (create_option & ZX_VMO_TRAP_DIRTY) {
    ASSERT_TRUE(pager.WaitForPageDirty(vmo, 1, 1, ZX_TIME_INFINITE));
    ASSERT_TRUE(pager.DirtyPages(vmo, 1, 1));
  }

  ASSERT_TRUE(t.Wait());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 2, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 2, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));
}

// Tests that a pin for writing whose DIRTY request the pager fails leaves the page unpinned and
// clean. Ported from upstream's NotModifiedFailedPinWrite (4d21a3a590a9) without its checks of the
// VMO modified state, which this tree does not track.
TEST(PagerWriteback, FailedPinWrite) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(1, ZX_VMO_TRAP_DIRTY | ZX_VMO_RESIZABLE, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 1));

  fbl::Array<uint8_t> expected(new uint8_t[zx_system_get_page_size()](),
                               zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 1, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin a page for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr;
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0, zx_system_get_page_size(),
                   &addr, 1, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // We should see a DIRTY request.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 1, ZX_TIME_INFINITE));

  // Fail the DIRTY request, so that the overall pin fails.
  ASSERT_TRUE(pager.FailPages(vmo, 0, 1));
  ASSERT_TRUE(t.WaitForFailure());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 1, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));

  // A resize cannot drop a pinned page, so this succeeds only if the failed pin left the page
  // unpinned.
  ASSERT_TRUE(vmo->Resize(0));
}

// Tests that a pin for writing that fails part of the way leaves every page unpinned, and dirty
// only where the pager dirtied it. Ported from upstream's NotModifiedPartialFailedPinWrite
// (4d21a3a590a9) without its checks of the VMO modified state, which this tree does not track.
TEST(PagerWriteback, PartialFailedPinWrite) {
  // Please do not use get_root_resource() in new code. See fxbug.dev/31358.
  if (!&get_root_resource) {
    printf("Root resource not available, skipping\n");
    return;
  }

  UserPager pager;
  ASSERT_TRUE(pager.Init());

  Vmo* vmo;
  ASSERT_TRUE(pager.CreateVmoWithOptions(2, ZX_VMO_TRAP_DIRTY | ZX_VMO_RESIZABLE, &vmo));
  ASSERT_TRUE(pager.SupplyPages(vmo, 0, 2));

  fbl::Array<uint8_t> expected(new uint8_t[2 * zx_system_get_page_size()](),
                               2 * zx_system_get_page_size());
  vmo->GenerateBufferContents(expected.get(), 2, 0);
  ASSERT_TRUE(check_buffer_data(vmo, 0, 2, expected.get(), true));
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, nullptr, 0));

  // Pin both pages for write.
  zx::pmt pmt;
  TestThread t([&pmt, vmo]() -> bool {
    zx::handle iommu;
    zx::bti bti;
    zx_iommu_desc_dummy_t desc;
    if (zx_iommu_create(get_root_resource(), ZX_IOMMU_TYPE_DUMMY, &desc, sizeof(desc),
                        iommu.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    if (zx_bti_create(iommu.get(), 0, 0xdeadbeef, bti.reset_and_get_address()) != ZX_OK) {
      return false;
    }
    zx_paddr_t addr[2];
    return bti.pin(ZX_BTI_PERM_READ | ZX_BTI_PERM_WRITE, vmo->vmo(), 0,
                   2 * zx_system_get_page_size(), addr, 2, &pmt) == ZX_OK;
  });

  auto unpin = fbl::MakeAutoCall([&pmt]() {
    if (pmt) {
      pmt.unpin();
    }
  });

  ASSERT_TRUE(t.Start());

  // We should see a DIRTY request for both pages.
  ASSERT_TRUE(pager.WaitForPageDirty(vmo, 0, 2, ZX_TIME_INFINITE));

  // Dirty the first page but fail the second, and wait for the overall pin to fail. Upstream then
  // sees a second request for the second page and fails that too; here failing part of a request
  // fails all of it, so the first failure ends the pin.
  ASSERT_TRUE(pager.DirtyPages(vmo, 0, 1));
  ASSERT_TRUE(pager.FailPages(vmo, 1, 1));
  ASSERT_TRUE(t.WaitForFailure());

  // Verify contents and dirty ranges.
  ASSERT_TRUE(check_buffer_data(vmo, 0, 2, expected.get(), true));
  zx_vmo_dirty_range_t range = {.offset = 0, .length = 1, .options = 0};
  ASSERT_TRUE(pager.VerifyDirtyRanges(vmo, &range, 1));

  // No more requests.
  uint64_t offset, length;
  ASSERT_FALSE(pager.GetPageDirtyRequest(vmo, 0, &offset, &length));
  ASSERT_FALSE(pager.GetPageReadRequest(vmo, 0, &offset, &length));

  // A resize cannot drop a pinned page, so this succeeds only if the failed pin left both pages
  // unpinned.
  ASSERT_TRUE(vmo->Resize(0));
}

}  // namespace pager_tests
