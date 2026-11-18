// SPDX-License-Identifier: BSD-3-Clause

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Behaviour a kernel built without WITH_USER_PAGER must keep from before the pager port, and the
// upstream behaviour the port deliberately took instead. The cases run in either
// configuration; where the two differ, they tell them apart by whether zx_pager_create works.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zircon/process.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/exception.h>

#include <unittest/unittest.h>

#define PAGE 4096u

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

// A clone grown past the range it was cloned from reads zeroes there, as upstream has it,
// rather than the parent's content beyond that range.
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

// Shrinking a parent cuts its clones' view of it for good: content the parent gains after
// growing back is not seen through the cut, as upstream has it.
static bool parent_shrink_severs_clone_view(void) {
    BEGIN_TEST;

    zx_handle_t a, b;
    ASSERT_EQ(zx_vmo_create(2 * PAGE, 0, &a), ZX_OK, "");
    ASSERT_EQ(zx_vmo_clone(a, ZX_VMO_CLONE_COPY_ON_WRITE, 0, 2 * PAGE, &b), ZX_OK, "");
    ASSERT_EQ(zx_vmo_set_size(a, PAGE), ZX_OK, "");
    ASSERT_EQ(zx_vmo_set_size(a, 2 * PAGE), ZX_OK, "");
    uint8_t v = 'z';
    ASSERT_EQ(zx_vmo_write(a, &v, PAGE, 1), ZX_OK, "");
    EXPECT_EQ(read_byte(b, PAGE), 0, "");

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
// the pager zx_vmar_op_range is left alone: its operations are stubs here either way.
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
RUN_TEST(parent_shrink_severs_clone_view)
RUN_TEST(protect_write_keeps_shared_pages)
RUN_TEST(pager_only_ops)
END_TEST_CASE(vmo_compat_tests)
