// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <fbl/auto_call.h>
#include <kernel/event.h>
#include <lib/unittest/unittest.h>
#include <vm/pmm.h>
#include <vm/vm_object_paged.h>

#include "../pmm_node.h"

namespace {

// A PmmNode of the test's own, holding kNumPages pages borrowed from the pmm,
// so that its free count is known exactly, as upstream's ManagedPmmNode.
class ManagedPmmNode {
public:
    static constexpr size_t kNumPages = 64;

    ManagedPmmNode() {
        list_node pages = LIST_INITIAL_VALUE(pages);
        ok_ = pmm_alloc_pages(kNumPages, 0, &pages) == kNumPages;
        vm_page_t* page;
        list_for_every_entry (&pages, page, vm_page_t, queue_node) {
            // TODO: As upstream's, keep a pmm_alloc_contiguous() from finding
            // a run of FREE pages that takes in some of these.
            page->state = VM_PAGE_STATE_FREE;
        }
        node_.AddFreePages(&pages);
    }

    ~ManagedPmmNode() {
        // A test's event may be gone already: clear any signal that taking
        // the pages back could fire.
        node_.SetFreeMemorySignal(0, UINT64_MAX, nullptr);
        // Take every page back out of the node and return it to the pmm.
        list_node pages = LIST_INITIAL_VALUE(pages);
        node_.AllocPages(node_.CountFreePages(), 0, &pages);
        pmm_free(&pages);
    }

    bool ok() const { return ok_; }
    PmmNode& node() { return node_; }

private:
    bool ok_ = false;
    PmmNode node_;
};

bool signaled(Event* event) {
    return event->Wait(0) == ZX_OK;
}

// A signal can be set only while the free count is within its bounds.
bool free_memory_signal_bounds_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    const uint64_t free_count = node.CountFreePages();
    EXPECT_EQ(ManagedPmmNode::kNumPages, free_count, "");

    EXPECT_FALSE(node.SetFreeMemorySignal(free_count + 1, UINT64_MAX, &event), "");
    EXPECT_FALSE(node.SetFreeMemorySignal(0, free_count - 1, &event), "");
    EXPECT_TRUE(node.SetFreeMemorySignal(free_count, UINT64_MAX, &event), "");
    EXPECT_TRUE(node.SetFreeMemorySignal(0, free_count, &event), "");
    EXPECT_FALSE(signaled(&event), "");
    END_TEST;
}

// Going below the lower bound signals the event, once.
bool free_memory_signal_lower_bound_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_TRUE(node.SetFreeMemorySignal(ManagedPmmNode::kNumPages - 1, UINT64_MAX, &event), "");
    EXPECT_EQ(1u, node.AllocPages(1, 0, &pages), "");
    EXPECT_FALSE(signaled(&event), "still within the bounds");
    EXPECT_EQ(1u, node.AllocPages(1, 0, &pages), "");
    EXPECT_TRUE(signaled(&event), "");

    // The signal is forgotten once it went out.
    EXPECT_EQ(1u, node.AllocPages(1, 0, &pages), "");
    EXPECT_FALSE(signaled(&event), "");
    END_TEST;
}

// Going above the upper bound signals the event, once.
bool free_memory_signal_upper_bound_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_EQ(3u, node.AllocPages(3, 0, &pages), "");
    ASSERT_TRUE(node.SetFreeMemorySignal(0, ManagedPmmNode::kNumPages - 2, &event), "");
    node.Free(list_remove_head_type(&pages, vm_page_t, queue_node));
    EXPECT_FALSE(signaled(&event), "still within the bounds");
    node.Free(list_remove_head_type(&pages, vm_page_t, queue_node));
    EXPECT_TRUE(signaled(&event), "");
    node.Free(&pages);
    EXPECT_FALSE(signaled(&event), "");
    END_TEST;
}

// Setting a second event replaces the first.
bool free_memory_signal_replaced_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event first(EVENT_FLAG_AUTOUNSIGNAL);
    Event second(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_TRUE(node.SetFreeMemorySignal(ManagedPmmNode::kNumPages, UINT64_MAX, &first), "");
    ASSERT_TRUE(node.SetFreeMemorySignal(ManagedPmmNode::kNumPages, UINT64_MAX, &second), "");
    EXPECT_EQ(1u, node.AllocPages(1, 0, &pages), "");
    EXPECT_FALSE(signaled(&first), "");
    EXPECT_TRUE(signaled(&second), "");
    END_TEST;
}

// A request larger than what is free fails without taking any page, and is not
// an allocation failure: pages are still free, the request is just large.
bool free_memory_signal_large_request_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_TRUE(node.SetFreeMemorySignal(0, UINT64_MAX, &event), "");
    EXPECT_EQ(0u, node.AllocPages(ManagedPmmNode::kNumPages + 1, 0, &pages), "");
    EXPECT_TRUE(list_is_empty(&pages), "");
    EXPECT_EQ(ManagedPmmNode::kNumPages, node.CountFreePages(), "no page was taken");
    EXPECT_FALSE(signaled(&event), "");
    EXPECT_FALSE(node.has_alloc_failed_no_mem(), "");
    END_TEST;
}

// The first page that cannot be had signals the event whatever its bounds, and
// latches has_alloc_failed_no_mem.
bool free_memory_signal_alloc_failure_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_EQ(ManagedPmmNode::kNumPages,
              node.AllocPages(ManagedPmmNode::kNumPages, 0, &pages), "");
    EXPECT_FALSE(node.has_alloc_failed_no_mem(), "");
    ASSERT_TRUE(node.SetFreeMemorySignal(0, UINT64_MAX, &event), "");
    EXPECT_NULL(node.AllocPage(0, nullptr), "");
    EXPECT_TRUE(signaled(&event), "");
    EXPECT_TRUE(node.has_alloc_failed_no_mem(), "");

    // Latched: a later failure does not signal again.
    ASSERT_TRUE(node.SetFreeMemorySignal(0, UINT64_MAX, &event), "");
    EXPECT_NULL(node.AllocPage(0, nullptr), "");
    EXPECT_FALSE(signaled(&event), "");
    END_TEST;
}

// Taking the allocation failure clears it, so that the next failure signals a
// set event anew.
bool free_memory_signal_failure_taken_test() {
    BEGIN_TEST;
    ManagedPmmNode managed;
    ASSERT_TRUE(managed.ok(), "");
    PmmNode& node = managed.node();
    Event event(EVENT_FLAG_AUTOUNSIGNAL);
    list_node pages = LIST_INITIAL_VALUE(pages);
    auto free_pages = fbl::MakeAutoCall([&]() { node.Free(&pages); });

    ASSERT_EQ(ManagedPmmNode::kNumPages,
              node.AllocPages(ManagedPmmNode::kNumPages, 0, &pages), "");
    EXPECT_FALSE(node.take_alloc_failed_no_mem(), "");
    EXPECT_NULL(node.AllocPage(0, nullptr), "");
    EXPECT_TRUE(node.take_alloc_failed_no_mem(), "");
    EXPECT_FALSE(node.has_alloc_failed_no_mem(), "taken");
    EXPECT_FALSE(node.take_alloc_failed_no_mem(), "");

    ASSERT_TRUE(node.SetFreeMemorySignal(0, UINT64_MAX, &event), "");
    EXPECT_NULL(node.AllocPage(0, nullptr), "");
    EXPECT_TRUE(signaled(&event), "a failure after one was taken signals again");
    END_TEST;
}

// Committing a VMO larger than what is free fails without taking any page and
// is not an allocation failure, which would have the OOM thread kill a job with
// memory plentiful. This runs on the system's pmm, where a running OOM thread
// may take a failure before the check below sees it; it would then kill a job
// as well, which a run's log shows.
bool commit_beyond_free_memory_test() {
    BEGIN_TEST;
    const bool failed_before = pmm_has_alloc_failed_no_mem();
    // More than the whole of memory, so that it can never be had.
    const uint64_t size = ROUNDUP_PAGE_SIZE(pmm_count_total_bytes()) + 16384 * PAGE_SIZE;
    fbl::RefPtr<VmObject> vmo;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, size, &vmo), "");
    uint64_t committed = 0;
    EXPECT_EQ(ZX_ERR_NO_MEMORY, vmo->CommitRange(0, size, &committed), "");
    EXPECT_EQ(0u, committed, "");
    EXPECT_FALSE(pmm_has_alloc_failed_no_mem() && !failed_before,
                 "the commit was reported as an allocation failure");
    END_TEST;
}

}  // namespace

UNITTEST_START_TESTCASE(pmm_signal_tests)
UNITTEST("free_memory_signal_bounds", free_memory_signal_bounds_test)
UNITTEST("free_memory_signal_lower_bound", free_memory_signal_lower_bound_test)
UNITTEST("free_memory_signal_upper_bound", free_memory_signal_upper_bound_test)
UNITTEST("free_memory_signal_replaced", free_memory_signal_replaced_test)
UNITTEST("free_memory_signal_large_request", free_memory_signal_large_request_test)
UNITTEST("free_memory_signal_alloc_failure", free_memory_signal_alloc_failure_test)
UNITTEST("free_memory_signal_failure_taken", free_memory_signal_failure_taken_test)
UNITTEST("commit_beyond_free_memory", commit_beyond_free_memory_test)
UNITTEST_END_TESTCASE(pmm_signal_tests, "pmm_signal", "PMM free memory signal");
