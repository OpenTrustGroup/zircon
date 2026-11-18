// SPDX-License-Identifier: BSD-3-Clause

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Tests of zx_vmar_op_range written for this tree. They call the syscall directly rather than
// through zx::vmar, so that what they check is the kernel's behaviour. vmar.cpp is kept as the
// 2018 tree has it, so tests of our own go here instead.

#include <stdint.h>
#include <string.h>

#include <zircon/process.h>
#include <zircon/syscalls.h>
#include <zircon/syscalls/object.h>
#include <unittest/unittest.h>

namespace {

constexpr size_t kPageSize = 4096;

uint64_t committed_bytes(zx_handle_t vmo) {
    zx_info_vmo_t info;
    if (zx_object_get_info(vmo, ZX_INFO_VMO, &info, sizeof(info), nullptr, nullptr) != ZX_OK) {
        return UINT64_MAX;
    }
    return info.committed_bytes;
}

// COMMIT commits the pages behind a writable mapping.
bool commit_test() {
    BEGIN_TEST;

    const size_t len = 4 * kPageSize;
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, vmo, 0, len,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE, &addr),
              ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), 0u, "");

    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_COMMIT, addr, len, nullptr, 0),
              ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), len, "");

    EXPECT_EQ(zx_vmar_unmap(zx_vmar_root_self(), addr, len), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// COMMIT and DECOMMIT act only on the VMAR's own mappings: through a parent VMAR they are refused
// for a mapping inside a child VMAR, and through the child they work.
bool commit_nested_test() {
    BEGIN_TEST;

    const size_t len = 2 * kPageSize;
    zx_handle_t vmar;
    uintptr_t vmar_addr;
    ASSERT_EQ(zx_vmar_allocate(zx_vmar_root_self(), 0, 4 * kPageSize,
                               ZX_VM_FLAG_CAN_MAP_READ | ZX_VM_FLAG_CAN_MAP_WRITE |
                                   ZX_VM_FLAG_CAN_MAP_SPECIFIC,
                               &vmar, &vmar_addr),
              ZX_OK, "");
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(vmar, kPageSize, vmo, 0, len,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE | ZX_VM_FLAG_SPECIFIC,
                          &addr),
              ZX_OK, "");

    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_COMMIT, addr, len, nullptr, 0),
              ZX_ERR_INVALID_ARGS, "");
    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0),
              ZX_ERR_INVALID_ARGS, "");
    EXPECT_EQ(committed_bytes(vmo), 0u, "");
    EXPECT_EQ(zx_vmar_op_range(vmar, ZX_VMAR_OP_COMMIT, addr, len, nullptr, 0), ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), len, "");
    EXPECT_EQ(zx_vmar_op_range(vmar, ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0), ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), 0u, "");

    EXPECT_EQ(zx_vmar_destroy(vmar), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmar), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// COMMIT and DECOMMIT write to the VMO, so they are refused on a mapping that can never be
// writable, and nothing is committed.
bool commit_read_only_test() {
    BEGIN_TEST;

    const size_t len = 2 * kPageSize;
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    zx_handle_t ro;
    ASSERT_EQ(zx_handle_duplicate(vmo, ZX_RIGHT_READ | ZX_RIGHT_MAP, &ro), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, ro, 0, len, ZX_VM_FLAG_PERM_READ, &addr), ZX_OK,
              "");

    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_COMMIT, addr, len, nullptr, 0),
              ZX_ERR_ACCESS_DENIED, "");
    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0),
              ZX_ERR_ACCESS_DENIED, "");
    EXPECT_EQ(committed_bytes(vmo), 0u, "");

    EXPECT_EQ(zx_vmar_unmap(zx_vmar_root_self(), addr, len), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(ro), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// DECOMMIT releases the pages behind the mapping, which then read as zero. Like COMMIT it writes
// to the VMO, so it needs a VMAR handle with ZX_RIGHT_WRITE.
bool decommit_test() {
    BEGIN_TEST;

    const size_t len = 2 * kPageSize;
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, vmo, 0, len,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE, &addr),
              ZX_OK, "");
    memset(reinterpret_cast<void*>(addr), 0xa5, len);
    EXPECT_EQ(committed_bytes(vmo), len, "");

    zx_handle_t read_only;
    ASSERT_EQ(zx_handle_duplicate(zx_vmar_root_self(), ZX_RIGHT_READ, &read_only), ZX_OK, "");
    EXPECT_EQ(zx_vmar_op_range(read_only, ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0),
              ZX_ERR_ACCESS_DENIED, "");
    EXPECT_EQ(zx_vmar_op_range(read_only, ZX_VMAR_OP_COMMIT, addr, len, nullptr, 0),
              ZX_ERR_ACCESS_DENIED, "");
    EXPECT_EQ(committed_bytes(vmo), len, "");
    EXPECT_EQ(zx_handle_close(read_only), ZX_OK, "");

    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0),
              ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), 0u, "");
    EXPECT_EQ(*reinterpret_cast<volatile uint8_t*>(addr + kPageSize), 0u, "");

    EXPECT_EQ(zx_vmar_unmap(zx_vmar_root_self(), addr, len), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// DECOMMIT is refused on a clone, where the absence of a page would show its parent's content
// rather than zeroes, and the clone keeps its page.
bool decommit_clone_test() {
    BEGIN_TEST;

    const size_t len = kPageSize;
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    uint8_t parent_data = 0x11;
    ASSERT_EQ(zx_vmo_write(vmo, &parent_data, 0, sizeof(parent_data)), ZX_OK, "");
    zx_handle_t clone;
    ASSERT_EQ(zx_vmo_clone(vmo, ZX_VMO_CLONE_COPY_ON_WRITE, 0, len, &clone), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, clone, 0, len,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE, &addr),
              ZX_OK, "");
    *reinterpret_cast<volatile uint8_t*>(addr) = 0x22;

    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_DECOMMIT, addr, len, nullptr, 0),
              ZX_ERR_NOT_SUPPORTED, "");
    EXPECT_EQ(*reinterpret_cast<volatile uint8_t*>(addr), 0x22, "");

    EXPECT_EQ(zx_vmar_unmap(zx_vmar_root_self(), addr, len), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(clone), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// MAP_RANGE is accepted, and leaves the content alone: it neither commits the pages nor changes
// pages already there.
bool map_range_test() {
    BEGIN_TEST;

    const size_t len = 2 * kPageSize;
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(len, 0, &vmo), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(zx_vmar_root_self(), 0, vmo, 0, len,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE, &addr),
              ZX_OK, "");
    *reinterpret_cast<volatile uint8_t*>(addr) = 0x5a;

    // The first page is already mapped, which must not make the operation fail.
    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_MAP_RANGE, addr, len, nullptr, 0),
              ZX_OK, "");
    EXPECT_EQ(committed_bytes(vmo), kPageSize, "");
    EXPECT_EQ(*reinterpret_cast<volatile uint8_t*>(addr), 0x5a, "");

    EXPECT_EQ(zx_vmar_unmap(zx_vmar_root_self(), addr, len), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

// No operation may touch the vDSO code mapping.
bool vdso_test() {
    BEGIN_TEST;

    const uintptr_t code = reinterpret_cast<uintptr_t>(&zx_ticks_get) & ~(kPageSize - 1);
    EXPECT_EQ(zx_vmar_op_range(zx_vmar_root_self(), ZX_VMAR_OP_MAP_RANGE, code, kPageSize,
                               nullptr, 0),
              ZX_ERR_ACCESS_DENIED, "");

    END_TEST;
}

// A range past the end of the VMAR is out of range, and a gap in the mappings is a bad state.
bool range_checks_test() {
    BEGIN_TEST;

    zx_handle_t vmar;
    uintptr_t vmar_addr;
    ASSERT_EQ(zx_vmar_allocate(zx_vmar_root_self(), 0, 2 * kPageSize,
                               ZX_VM_FLAG_CAN_MAP_READ | ZX_VM_FLAG_CAN_MAP_WRITE |
                                   ZX_VM_FLAG_CAN_MAP_SPECIFIC,
                               &vmar, &vmar_addr),
              ZX_OK, "");
    zx_handle_t vmo;
    ASSERT_EQ(zx_vmo_create(kPageSize, 0, &vmo), ZX_OK, "");
    uintptr_t addr;
    ASSERT_EQ(zx_vmar_map(vmar, 0, vmo, 0, kPageSize,
                          ZX_VM_FLAG_PERM_READ | ZX_VM_FLAG_PERM_WRITE | ZX_VM_FLAG_SPECIFIC,
                          &addr),
              ZX_OK, "");

    EXPECT_EQ(zx_vmar_op_range(vmar, ZX_VMAR_OP_COMMIT, vmar_addr, 3 * kPageSize, nullptr, 0),
              ZX_ERR_OUT_OF_RANGE, "");
    EXPECT_EQ(zx_vmar_op_range(vmar, ZX_VMAR_OP_COMMIT, vmar_addr, 2 * kPageSize, nullptr, 0),
              ZX_ERR_BAD_STATE, "");
    EXPECT_EQ(zx_vmar_op_range(vmar, ZX_VMAR_OP_COMMIT, vmar_addr, kPageSize, nullptr, 0),
              ZX_OK, "");

    EXPECT_EQ(zx_vmar_destroy(vmar), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmar), ZX_OK, "");
    EXPECT_EQ(zx_handle_close(vmo), ZX_OK, "");

    END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(vmar_op_range_tests)
RUN_TEST(commit_test)
RUN_TEST(commit_nested_test)
RUN_TEST(commit_read_only_test)
RUN_TEST(decommit_test)
RUN_TEST(decommit_clone_test)
RUN_TEST(map_range_test)
RUN_TEST(vdso_test)
RUN_TEST(range_checks_test)
END_TEST_CASE(vmar_op_range_tests)
