// SPDX-License-Identifier: BSD-3-Clause

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Behaviour a kernel built without WITH_USER_PAGER must keep from before the pager port, and the
// upstream behaviour the port deliberately took instead (only where the earlier behaviour was
// unsafe, as with zx_vmar_protect, a clone grown past its window and the largest VMO size below).
// The cases run in either
// configuration; where the two differ, they tell them apart by whether zx_pager_create works.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zircon/process.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/exception.h>

#include <unittest/unittest.h>

#define PAGE 4096u

// Pages in a page list node.
#define NODE_PAGES 16u
// The largest VMO the kernel makes: one page list node short of 2^64.
static const uint64_t kMaxVmoSize = 0 - (uint64_t)(NODE_PAGES * PAGE);

static bool kernel_has_pager(void) {
    zx_handle_t pager;
    if (zx_pager_create(0, &pager) != ZX_OK) {
        return false;
    }
    zx_handle_close(pager);
    return true;
}

static uint8_t read_byte(zx_handle_t vmo, uint64_t offset) {
    uint8_t b = 0xee;
    zx_vmo_read(vmo, &b, offset, 1);
    return b;
}

// A copy-on-write clone of an anonymous VMO keeps seeing its parent's later writes until it
// writes a page itself; that holds for a clone of a clone too, which stays the middle clone's
// child.
static bool clone_of_clone_sees_middle_writes(void) {
    BEGIN_TEST;

    zx_handle_t a, b, c;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &a), ZX_OK, "");
    uint8_t v = 'a';
    ASSERT_EQ(zx_vmo_write(a, &v, 0, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(b, ZX_VMO_CLONE_COPY_ON_WRITE, 0, PAGE, &c), ZX_OK, "");

    zx_signals_t signals;
    EXPECT_EQ(zx_object_wait_one(b, ZX_VMO_ZERO_CHILDREN, zx_deadline_after(2), &signals),
              ZX_ERR_TIMED_OUT, "the middle clone has no child");

    v = 'b';
    ASSERT_EQ(zx_vmo_write(b, &v, 0, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(c, 0), 'b', "the clone of the clone does not see the middle write");
    EXPECT_EQ(read_byte(a, 0), 'a', "");

    zx_handle_close(c);
    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// An anonymous VMO's copy-on-write clone behaves as its parent does until it is written, within
// the range it was cloned with, as ZX_VMO_CLONE_COPY_ON_WRITE promises and the kernel did before
// the pager port. Upstream gave the guarantee up (its at-least-on-write children of anonymous VMOs
// are snapshots); only a pager-backed VMO's clone has the weaker guarantee here, since the pager
// may change the content anyway. pager-test's CloneShrinkGrowParent covers that side.

// A clone grown past the range it was cloned from reads zeroes there rather than the parent's
// content beyond that range, as upstream has had it since ZX-2294: a clone handed out for part of
// a VMO must not show the rest. The earlier kernel showed the parent there.
static bool clone_grown_past_range_reads_zero(void) {
    BEGIN_TEST;

    zx_handle_t a, b;
    ASSERT_EQ(zx_vmo_create(2 * PAGE, 0, &a), ZX_OK, "");
    uint8_t v = 'y';
    ASSERT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_set_size(b, 2 * PAGE), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 0, "");

    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// The same with the clone's window at the very top of the offset space: growing the clone must
// not make the kernel compute an offset into the parent that wraps around. The parent's bottom
// page, where a wrapped offset would land, holds a sentinel.
static bool clone_at_top_grown_reads_zero(void) {
    BEGIN_TEST;

    zx_handle_t a, b;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &a), ZX_OK, "");
    uint8_t v = 's';
    ASSERT_EQ(zx_vmo_write(a, &v, 0, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, UINT64_MAX - 2 * PAGE + 1, PAGE, &b),
              ZX_OK, "");
    ASSERT_EQ(zx_vmo_set_size(b, 3 * PAGE), ZX_OK, "");
    EXPECT_EQ(read_byte(b, 2 * PAGE), 0, "");

    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// Such a clone, grown and mapped, follows its parent through the mapping within its window: the
// parent's shrink takes the mapping of the freed page with it, although the grown clone's end lies
// past the top of the offset space, and what the parent writes after growing back shows through.
// Past the window the clone reads zeroes throughout; the parent's bottom pages, where a wrapped
// offset would land, hold sentinels. The parent is the largest VMO there is, and the clone's
// window is its last page, so the clone's pages NODE_PAGES + 1 and NODE_PAGES + 2 sit at offsets
// 2^64 and 2^64 + PAGE.
static bool clone_at_top_mapping_follows_parent_shrink(void) {
    BEGIN_TEST;

    const uint64_t size = kMaxVmoSize;
    const uint64_t past_top = NODE_PAGES + 1;
    const uint64_t clone_pages = past_top + 2;
    zx_handle_t a, b;
    ASSERT_EQ(zx_vmo_create(size, 0, &a), ZX_OK, "");
    uint8_t v = 's';
    ASSERT_EQ(zx_vmo_write(a, &v, 0, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, size - PAGE, PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_set_size(b, clone_pages * PAGE), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, b, 0, clone_pages * PAGE, ZX_VM_FLAG_PERM_READ,
                          &addr),
              ZX_OK, "");
    volatile uint8_t* p = (volatile uint8_t*)addr;

    v = 'q';
    EXPECT_EQ(zx_vmo_write(a, &v, size - PAGE, 1), ZX_OK, "");
    EXPECT_EQ(p[0], 'q', "");
    EXPECT_EQ(p[PAGE], 0, "past the window");
    EXPECT_EQ(p[past_top * PAGE], 0, "past the top of the offset space");
    EXPECT_EQ(p[(past_top + 1) * PAGE], 0, "past the top of the offset space");

    EXPECT_EQ(zx_vmo_set_size(a, size - PAGE), ZX_OK, "");
    EXPECT_EQ(p[0], 0, "the clone still maps the parent's freed page");

    EXPECT_EQ(zx_vmo_set_size(a, size), ZX_OK, "");
    v = 'r';
    EXPECT_EQ(zx_vmo_write(a, &v, size - PAGE, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(b, 0), 'r', "");
    EXPECT_EQ(p[0], 'r', "the clone's mapping does not follow the parent's write");
    EXPECT_EQ(p[PAGE], 0, "past the window after the parent grew back");
    EXPECT_EQ(p[past_top * PAGE], 0, "past the top of the offset space after the parent grew back");
    EXPECT_EQ(p[(past_top + 1) * PAGE], 0,
              "past the top of the offset space after the parent grew back");

    zx_vmar_unmap(zx_vmar_root_self(), addr, clone_pages * PAGE);
    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// A VMO stops one page list node short of 2^64, as upstream's do: the page list of a larger one
// could have a node at the very top of the offset space, whose end wraps to 0, and the VMO's
// teardown skipped that node and left its pages behind, which a debug kernel caught as an
// assertion in the node's destructor. Sizes above the limit are refused; the largest VMO works
// up to its last page.
static bool vmo_size_stops_short_of_top(void) {
    BEGIN_TEST;

    // A handle a broken kernel hands out anyway is closed at once, before it commits anything.
    zx_handle_t a, b;
    zx_status_t status = zx_vmo_create(0 - (uint64_t)PAGE, 0, &a);
    EXPECT_EQ(status, ZX_ERR_OUT_OF_RANGE, "");
    if (status == ZX_OK) {
        zx_handle_close(a);
    }
    status = zx_vmo_create(kMaxVmoSize + PAGE, 0, &a);
    EXPECT_EQ(status, ZX_ERR_OUT_OF_RANGE, "");
    if (status == ZX_OK) {
        zx_handle_close(a);
    }
    ASSERT_EQ(zx_vmo_create(kMaxVmoSize, 0, &a), ZX_OK, "");
    EXPECT_EQ(zx_vmo_set_size(a, kMaxVmoSize + PAGE), ZX_ERR_OUT_OF_RANGE, "");
    status = zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, kMaxVmoSize + PAGE, &b);
    EXPECT_EQ(status, ZX_ERR_OUT_OF_RANGE, "");
    if (status == ZX_OK) {
        zx_handle_close(b);
    }
    if (kernel_has_pager()) {
        zx_handle_t pager, port, pvmo;
        ASSERT_EQ(zx_pager_create(0, &pager), ZX_OK, "");
        ASSERT_EQ(zx_port_create(0, &port), ZX_OK, "");
        status = zx_pager_create_vmo(pager, 0, port, 0, kMaxVmoSize + PAGE, &pvmo);
        EXPECT_EQ(status, ZX_ERR_OUT_OF_RANGE, "a pager-backed VMO has the same limit");
        if (status == ZX_OK) {
            zx_handle_close(pvmo);
        }
        zx_handle_close(port);
        zx_handle_close(pager);
    }
    uint8_t v = 't';
    EXPECT_EQ(zx_vmo_write(a, &v, kMaxVmoSize - PAGE, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(a, kMaxVmoSize - PAGE), 't', "");
    zx_handle_close(a);
    END_TEST;
}

// A clone shrunk and grown back within its window sees the parent there again, as the parent is
// now; and a clone of it follows the parent through it.
static bool clone_shrink_regrow_sees_parent(void) {
    BEGIN_TEST;

    zx_handle_t a, b, c;
    ASSERT_EQ(zx_vmo_create(2 * PAGE, 0, &a), ZX_OK, "");
    uint8_t v = 'w';
    ASSERT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(b, ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * PAGE, &c), ZX_OK, "");
    EXPECT_EQ(zx_vmo_set_size(b, PAGE), ZX_OK, "");
    EXPECT_EQ(zx_vmo_set_size(b, 2 * PAGE), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 'w', "");
    v = 'm';
    EXPECT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 'm', "");
    EXPECT_EQ(read_byte(c, PAGE), 'm', "the clone of the shrunk clone does not follow");

    zx_handle_close(c);
    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// A parent shrunk and grown back is followed by its clones within their windows: what it writes in
// the regrown range is what they read, through zx_vmo_read and through a mapping made before the
// shrink, and so does a clone of a clone.
static bool parent_shrink_regrow_seen_by_clone(void) {
    BEGIN_TEST;

    zx_handle_t a, b, c;
    ASSERT_EQ(zx_vmo_create(2 * PAGE, 0, &a), ZX_OK, "");
    uint8_t v = 'x';
    ASSERT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(b, ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * PAGE, &c), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, b, 0, 2 * PAGE, ZX_VM_FLAG_PERM_READ, &addr),
              ZX_OK, "");
    volatile uint8_t* p = (volatile uint8_t*)addr;
    EXPECT_EQ(p[PAGE], 'x', "");

    EXPECT_EQ(zx_vmo_set_size(a, PAGE), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 0, "past the parent's end reads zero");
    EXPECT_EQ(p[PAGE], 0, "");
    EXPECT_EQ(zx_vmo_set_size(a, 2 * PAGE), ZX_OK, "");
    v = 'z';
    EXPECT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 'z', "");
    EXPECT_EQ(p[PAGE], 'z', "");
    EXPECT_EQ(read_byte(c, PAGE), 'z', "the clone of the clone does not follow");

    zx_vmar_unmap(zx_vmar_root_self(), addr, 2 * PAGE);
    zx_handle_close(c);
    zx_handle_close(b);
    zx_handle_close(a);
    END_TEST;
}

// Adding write permission with zx_vmar_protect must not make a page writable that a read fault
// mapped from elsewhere: the shared zero page, or a copy-on-write parent's page.
static bool protect_write_keeps_shared_pages(void) {
    BEGIN_TEST;

    // Zero page: read through a read-only mapping, then protect read-write and write.
    zx_handle_t anon;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &anon), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, anon, 0, PAGE, ZX_VM_FLAG_PERM_READ, &addr),
              ZX_OK, "");
    volatile uint8_t* p = (volatile uint8_t*)addr;
    EXPECT_EQ(p[0], 0, "");
    ASSERT_EQ(zx_vmar_protect(zx_vmar_root_self(), addr, PAGE,
                              ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE),
              ZX_OK, "");
    p[0] = 0x55;
    EXPECT_EQ(read_byte(anon, 0), 0x55, "the write did not reach the VMO");

    zx_handle_t fresh;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &fresh), ZX_OK, "");
    uintptr_t faddr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, fresh, 0, PAGE, ZX_VM_FLAG_PERM_READ, &faddr),
              ZX_OK, "");
    EXPECT_EQ(*(volatile uint8_t*)faddr, 0, "the shared zero page was written");

    // Copy-on-write parent: a read through the clone maps the parent's page.
    zx_handle_t parent, clone;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &parent), ZX_OK, "");
    uint8_t v = 'a';
    ASSERT_EQ(zx_vmo_write(parent, &v, 0, 1), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(parent, ZX_VMO_CLONE_COPY_ON_WRITE, 0, PAGE, &clone), ZX_OK, "");
    uintptr_t caddr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, clone, 0, PAGE, ZX_VM_FLAG_PERM_READ, &caddr),
              ZX_OK, "");
    volatile uint8_t* cp = (volatile uint8_t*)caddr;
    EXPECT_EQ(cp[0], 'a', "");
    ASSERT_EQ(zx_vmar_protect(zx_vmar_root_self(), caddr, PAGE,
                              ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE),
              ZX_OK, "");
    cp[0] = 'b';
    EXPECT_EQ(read_byte(clone, 0), 'b', "");
    EXPECT_EQ(read_byte(parent, 0), 'a', "the write went through to the parent");

    zx_vmar_unmap(zx_vmar_root_self(), caddr, PAGE);
    zx_vmar_unmap(zx_vmar_root_self(), faddr, PAGE);
    zx_vmar_unmap(zx_vmar_root_self(), addr, PAGE);
    zx_handle_close(clone);
    zx_handle_close(parent);
    zx_handle_close(fresh);
    zx_handle_close(anon);
    END_TEST;
}

// The eviction hints and zx_vmar_op_range serve the user pager. Without it the hints are
// unknown VMO opcodes, as before the pager came, and zx_vmar_op_range is not supported. With
// the pager zx_vmar_op_range is left to vmar_op_range_tests.
static bool pager_only_ops(void) {
    BEGIN_TEST;

    const bool pager = kernel_has_pager();
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(PAGE, 0, &vmo), ZX_OK, "");
    const zx_status_t want_hint = pager ? ZX_OK : ZX_ERR_INVALID_ARGS;
    EXPECT_EQ(zx_vmo_op_range(vmo, ZX_VMO_OP_ALWAYS_NEED, 0, PAGE, NULL, 0), want_hint, "");
    EXPECT_EQ(zx_vmo_op_range(vmo, ZX_VMO_OP_DONT_NEED, 0, PAGE, NULL, 0), want_hint, "");

    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, vmo, 0, PAGE,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE, &addr),
              ZX_OK, "");
    if (!pager) {
        EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_DONT_NEED, addr, PAGE, NULL,
                                   0),
                  ZX_ERR_NOT_SUPPORTED, "");
    }
    zx_vmar_unmap(zx_vmar_root_self(), addr, PAGE);
    zx_handle_close(vmo);
    END_TEST;
}

// The exception report carries the fault status (synth_code/synth_data) in either
// configuration; a binary built against the earlier, 8-byte-shorter layout must be rebuilt.
// Only the public header's layout is checked here, not what the kernel fills in, and the return
// code of a process killed by an unhandled exception is not checked at all.
_Static_assert(sizeof(zx_exception_context_t) == 32, "zx_exception_context_t changed size");
_Static_assert(sizeof(zx_exception_report_t) == 40, "zx_exception_report_t changed size");

BEGIN_TEST_CASE(vmo_compat_tests)
RUN_TEST(clone_of_clone_sees_middle_writes)
RUN_TEST(clone_grown_past_range_reads_zero)
RUN_TEST(clone_at_top_grown_reads_zero)
RUN_TEST(clone_at_top_mapping_follows_parent_shrink)
RUN_TEST(vmo_size_stops_short_of_top)
RUN_TEST(clone_shrink_regrow_sees_parent)
RUN_TEST(parent_shrink_regrow_seen_by_clone)
RUN_TEST(protect_write_keeps_shared_pages)
RUN_TEST(pager_only_ops)
END_TEST_CASE(vmo_compat_tests)
