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

#include "test_helper.h"
#include "test_thread.h"
#include "userpager.h"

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

}  // namespace pager_tests
