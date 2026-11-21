// Copyright 2016 The Fuchsia Authors
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#include <assert.h>
#include <err.h>
#include <fbl/alloc_checker.h>
#include <fbl/array.h>
#include <fbl/auto_call.h>
#include <lib/unittest/unittest.h>
#include <vm/physmap.h>
#include <vm/vm.h>
#include <vm/vm_address_region.h>
#include <vm/vm_aspace.h>
#include <vm/vm_object.h>
#include <vm/fault.h>
#include <vm/vm_object_paged.h>
#include <vm/vm_object_physical.h>
#include <zircon/types.h>
#if WITH_USER_PAGER
#include <vm/page_queues.h>
#include <vm/pmm.h>
#include <vm/scanner.h>

#include "unittests/test_helper.h"
#endif

static const uint kArchRwFlags = ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE;

// Allocates a single page, translates it to a vm_page_t and frees it.
static bool pmm_smoke_test() {
    BEGIN_TEST;
    paddr_t pa;

    vm_page_t* page = pmm_alloc_page(0, &pa);
    ASSERT_NE(nullptr, page, "pmm_alloc single page");
    ASSERT_NE(0u, pa, "pmm_alloc single page");

    vm_page_t* page2 = paddr_to_vm_page(pa);
    ASSERT_EQ(page2, page, "paddr_to_vm_page on single page");

    auto ret = pmm_free_page(page);
    ASSERT_EQ(1u, ret, "pmm_free_page on single page");
    END_TEST;
}

// Allocates a bunch of pages then frees them.
static bool pmm_large_alloc_test() {
    BEGIN_TEST;
    list_node list = LIST_INITIAL_VALUE(list);

    static const size_t alloc_count = 1024;

    auto count = pmm_alloc_pages(alloc_count, 0, &list);
    EXPECT_EQ(alloc_count, count, "pmm_alloc_pages a bunch of pages count");
    EXPECT_EQ(alloc_count, list_length(&list),
              "pmm_alloc_pages a bunch of pages list count");

    auto ret = pmm_free(&list);
    EXPECT_EQ(alloc_count, ret, "pmm_free_page on a list of pages");
    END_TEST;
}

// Allocates too many pages and makes sure it fails nicely.
static bool pmm_oversized_alloc_test() {
    BEGIN_TEST;
    list_node list = LIST_INITIAL_VALUE(list);

    static const size_t alloc_count =
        (128 * 1024 * 1024 * 1024ULL) / PAGE_SIZE; // 128GB

    auto count = pmm_alloc_pages(alloc_count, 0, &list);
    EXPECT_NE(alloc_count, 0, "pmm_alloc_pages too many pages count > 0");
    EXPECT_NE(alloc_count, count, "pmm_alloc_pages too many pages count");
    EXPECT_EQ(count, list_length(&list),
              "pmm_alloc_pages too many pages list count");

    auto ret = pmm_free(&list);
    EXPECT_EQ(count, ret, "pmm_free_page on a list of pages");
    END_TEST;
}

// Allocates one page and frees it.
static bool pmm_alloc_contiguous_one_test() {
    BEGIN_TEST;
    list_node list = LIST_INITIAL_VALUE(list);
    paddr_t pa;
    size_t count = 1U;
    size_t num_allocated = pmm_alloc_contiguous(count, 0, PAGE_SIZE_SHIFT, &pa, &list);
    ASSERT_EQ(num_allocated, count, "pmm_alloc_contiguous wrong number allocated");
    ASSERT_EQ(num_allocated, list_length(&list),
              "pmm_alloc_contiguous list size is wrong");
    ASSERT_NE(nullptr, paddr_to_physmap(pa), "");
    auto ret = pmm_free(&list);
    ASSERT_EQ(num_allocated, ret, "pmm_free wrong number");
    END_TEST;
}

static uint32_t test_rand(uint32_t seed) {
    return (seed = seed * 1664525 + 1013904223);
}

// fill a region of memory with a pattern based on the address of the region
static void fill_region(uintptr_t seed, void* _ptr, size_t len) {
    uint32_t* ptr = (uint32_t*)_ptr;

    ASSERT(IS_ALIGNED((uintptr_t)ptr, 4));

    uint32_t val = (uint32_t)seed;
#if UINTPTR_MAX > UINT32_MAX
    val ^= (uint32_t)(seed >> 32);
#endif
    for (size_t i = 0; i < len / 4; i++) {
        ptr[i] = val;

        val = test_rand(val);
    }
}

// test a region of memory against a known pattern
static bool test_region(uintptr_t seed, void* _ptr, size_t len) {
    uint32_t* ptr = (uint32_t*)_ptr;

    ASSERT(IS_ALIGNED((uintptr_t)ptr, 4));

    uint32_t val = (uint32_t)seed;
#if UINTPTR_MAX > UINT32_MAX
    val ^= (uint32_t)(seed >> 32);
#endif
    for (size_t i = 0; i < len / 4; i++) {
        if (ptr[i] != val) {
            unittest_printf("value at %p (%zu) is incorrect: 0x%x vs 0x%x\n", &ptr[i], i, ptr[i],
                            val);
            return false;
        }

        val = test_rand(val);
    }

    return true;
}

static bool fill_and_test(void* ptr, size_t len) {
    BEGIN_TEST;

    // fill it with a pattern
    fill_region((uintptr_t)ptr, ptr, len);

    // test that the pattern is read back properly
    auto result = test_region((uintptr_t)ptr, ptr, len);
    EXPECT_TRUE(result, "testing region for corruption");

    END_TEST;
}

// Allocates a region in kernel space, reads/writes it, then destroys it.
static bool vmm_alloc_smoke_test() {
    BEGIN_TEST;
    static const size_t alloc_size = 256 * 1024;

    // allocate a region of memory
    void* ptr;
    auto kaspace = VmAspace::kernel_aspace();
    auto err = kaspace->Alloc(
        "test", alloc_size, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(0, err, "VmAspace::Alloc region of memory");
    ASSERT_NE(nullptr, ptr, "VmAspace::Alloc region of memory");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    // free the region
    err = kaspace->FreeRegion(reinterpret_cast<vaddr_t>(ptr));
    EXPECT_EQ(0, err, "VmAspace::FreeRegion region of memory");
    END_TEST;
}

// Allocates a contiguous region in kernel space, reads/writes it,
// then destroys it.
static bool vmm_alloc_contiguous_smoke_test() {
    BEGIN_TEST;
    static const size_t alloc_size = 256 * 1024;

    // allocate a region of memory
    void* ptr;
    auto kaspace = VmAspace::kernel_aspace();
    auto err = kaspace->AllocContiguous("test",
                                        alloc_size, &ptr, 0,
                                        VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(0, err, "VmAspace::AllocContiguous region of memory");
    ASSERT_NE(nullptr, ptr, "VmAspace::AllocContiguous region of memory");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    // test that it is indeed contiguous
    unittest_printf("testing that region is contiguous\n");
    paddr_t last_pa = 0;
    for (size_t i = 0; i < alloc_size / PAGE_SIZE; i++) {
        paddr_t pa = vaddr_to_paddr((uint8_t*)ptr + i * PAGE_SIZE);
        if (last_pa != 0) {
            EXPECT_EQ(pa, last_pa + PAGE_SIZE, "region is contiguous");
        }

        last_pa = pa;
    }

    // free the region
    err = kaspace->FreeRegion(reinterpret_cast<vaddr_t>(ptr));
    EXPECT_EQ(0, err, "VmAspace::FreeRegion region of memory");
    END_TEST;
}

// Allocates a new address space and creates a few regions in it,
// then destroys it.
static bool multiple_regions_test() {
    BEGIN_TEST;
    void* ptr;
    static const size_t alloc_size = 16 * 1024;

    fbl::RefPtr<VmAspace> aspace = VmAspace::Create(0, "test aspace");
    ASSERT_NE(nullptr, aspace, "VmAspace::Create pointer");

    vmm_aspace_t* old_aspace = get_current_thread()->aspace;
    vmm_set_active_aspace(reinterpret_cast<vmm_aspace_t*>(aspace.get()));

    // allocate region 0
    zx_status_t err = aspace->Alloc("test0", alloc_size, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(0, err, "VmAspace::Alloc region of memory");
    ASSERT_NE(nullptr, ptr, "VmAspace::Alloc region of memory");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    // allocate region 1
    err = aspace->Alloc("test1", 16384, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(0, err, "VmAspace::Alloc region of memory");
    ASSERT_NE(nullptr, ptr, "VmAspace::Alloc region of memory");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    // allocate region 2
    err = aspace->Alloc("test2", 16384, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(0, err, "VmAspace::Alloc region of memory");
    ASSERT_NE(nullptr, ptr, "VmAspace::Alloc region of memory");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    vmm_set_active_aspace(old_aspace);

    // free the address space all at once
    err = aspace->Destroy();
    EXPECT_EQ(0, err, "VmAspace::Destroy");
    END_TEST;
}

static bool vmm_alloc_zero_size_fails() {
    BEGIN_TEST;
    const size_t zero_size = 0;
    void* ptr;
    zx_status_t err = VmAspace::kernel_aspace()->Alloc(
        "test", zero_size, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(ZX_ERR_INVALID_ARGS, err, "");
    END_TEST;
}

static bool vmm_alloc_bad_specific_pointer_fails() {
    BEGIN_TEST;
    // bad specific pointer
    void* ptr = (void*)1;
    zx_status_t err = VmAspace::kernel_aspace()->Alloc(
        "test", 16384, &ptr, 0,
        VmAspace::VMM_FLAG_VALLOC_SPECIFIC | VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ZX_ERR_INVALID_ARGS, err, "");
    END_TEST;
}

static bool vmm_alloc_contiguous_missing_flag_commit_fails() {
    BEGIN_TEST;
    // should have VmAspace::VMM_FLAG_COMMIT
    const uint zero_vmm_flags = 0;
    void* ptr;
    zx_status_t err = VmAspace::kernel_aspace()->AllocContiguous(
        "test", 4096, &ptr, 0, zero_vmm_flags, kArchRwFlags);
    ASSERT_EQ(ZX_ERR_INVALID_ARGS, err, "");
    END_TEST;
}

static bool vmm_alloc_contiguous_zero_size_fails() {
    BEGIN_TEST;
    const size_t zero_size = 0;
    void* ptr;
    zx_status_t err = VmAspace::kernel_aspace()->AllocContiguous(
        "test", zero_size, &ptr, 0, VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ZX_ERR_INVALID_ARGS, err, "");
    END_TEST;
}

// Allocates a vm address space object directly, allows it to go out of scope.
static bool vmaspace_create_smoke_test() {
    BEGIN_TEST;
    auto aspace = VmAspace::Create(0, "test aspace");
    aspace->Destroy();
    END_TEST;
}

// Allocates a vm address space object directly, maps something on it,
// allows it to go out of scope.
static bool vmaspace_alloc_smoke_test() {
    BEGIN_TEST;
    auto aspace = VmAspace::Create(0, "test aspace2");

    void* ptr;
    auto err = aspace->Alloc("test", PAGE_SIZE, &ptr, 0, 0, kArchRwFlags);
    ASSERT_EQ(ZX_OK, err, "allocating region\n");

    // destroy the aspace, which should drop all the internal refs to it
    aspace->Destroy();

    // drop the ref held by this pointer
    aspace.reset();
    END_TEST;
}

// Doesn't do anything, just prints all aspaces.
// Should be run after all other tests so that people can manually comb
// through the output for leaked test aspaces.
static bool dump_all_aspaces() {
    BEGIN_TEST;
    unittest_printf("verify there are no test aspaces left around\n");
    DumpAllAspaces(/*verbose*/ true);
    END_TEST;
}

// Creates a vm object.
static bool vmo_create_test() {
    BEGIN_TEST;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &vmo);
    ASSERT_EQ(status, ZX_OK, "");
    ASSERT_TRUE(vmo, "");
    EXPECT_FALSE(vmo->is_contiguous(), "vmo is not contig\n");
    END_TEST;
}

// Creates a vm object, commits memory.
static bool vmo_commit_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    uint64_t committed;
    auto ret = vmo->CommitRange(0, alloc_size, &committed);
    ASSERT_EQ(0, ret, "committing vm object\n");
    EXPECT_EQ(ROUNDUP_PAGE_SIZE(alloc_size), committed,
              "committing vm object\n");
    END_TEST;
}

// Creates a paged VMO, pins it, and tries operations that should unpin it.
static bool vmo_pin_test() {
    BEGIN_TEST;

    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    status = vmo->Pin(PAGE_SIZE, alloc_size);
    EXPECT_EQ(ZX_ERR_OUT_OF_RANGE, status, "pinning out of range\n");
    status = vmo->Pin(PAGE_SIZE, 0);
    EXPECT_EQ(ZX_OK, status, "pinning range of len 0\n");
    status = vmo->Pin(alloc_size + PAGE_SIZE, 0);
    EXPECT_EQ(ZX_ERR_OUT_OF_RANGE, status, "pinning out-of-range of len 0\n");

    status = vmo->Pin(PAGE_SIZE, 3 * PAGE_SIZE);
    EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "pinning uncommitted range\n");
    status = vmo->Pin(0, alloc_size);
    EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "pinning uncommitted range\n");

    uint64_t n;
    status = vmo->CommitRange(PAGE_SIZE, 3 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "committing range\n");

    status = vmo->Pin(0, alloc_size);
    EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "pinning uncommitted range\n");
    status = vmo->Pin(PAGE_SIZE, 4 * PAGE_SIZE);
    EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "pinning uncommitted range\n");
    status = vmo->Pin(0, 4 * PAGE_SIZE);
    EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "pinning uncommitted range\n");

    status = vmo->Pin(PAGE_SIZE, 3 * PAGE_SIZE);
    EXPECT_EQ(ZX_OK, status, "pinning committed range\n");

    status = vmo->DecommitRange(PAGE_SIZE, 3 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "decommitting pinned range\n");
    status = vmo->DecommitRange(PAGE_SIZE, PAGE_SIZE, &n);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "decommitting pinned range\n");
    status = vmo->DecommitRange(3 * PAGE_SIZE, PAGE_SIZE, &n);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "decommitting pinned range\n");

    vmo->Unpin(PAGE_SIZE, 3 * PAGE_SIZE);

    status = vmo->DecommitRange(PAGE_SIZE, 3 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "decommitting unpinned range\n");

    status = vmo->CommitRange(PAGE_SIZE, 3 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "committing range\n");
    status = vmo->Pin(PAGE_SIZE, 3 * PAGE_SIZE);
    EXPECT_EQ(ZX_OK, status, "pinning committed range\n");

    status = vmo->Resize(0);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "resizing pinned range\n");

    vmo->Unpin(PAGE_SIZE, 3 * PAGE_SIZE);

    status = vmo->Resize(0);
    EXPECT_EQ(ZX_OK, status, "resizing unpinned range\n");

    END_TEST;
}

// Creates a page VMO and pins the same pages multiple times
static bool vmo_multiple_pin_test() {
    BEGIN_TEST;

    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    uint64_t n;
    status = vmo->CommitRange(0, alloc_size, &n);
    EXPECT_EQ(ZX_OK, status, "committing range\n");

    status = vmo->Pin(0, alloc_size);
    EXPECT_EQ(ZX_OK, status, "pinning whole range\n");
    status = vmo->Pin(PAGE_SIZE, 4 * PAGE_SIZE);
    EXPECT_EQ(ZX_OK, status, "pinning subrange\n");

    for (unsigned int i = 1; i < VM_PAGE_OBJECT_MAX_PIN_COUNT; ++i) {
        status = vmo->Pin(0, PAGE_SIZE);
        EXPECT_EQ(ZX_OK, status, "pinning first page max times\n");
    }
    status = vmo->Pin(0, PAGE_SIZE);
    EXPECT_EQ(ZX_ERR_UNAVAILABLE, status, "page is pinned too much\n");

    vmo->Unpin(0, alloc_size);
    status = vmo->DecommitRange(PAGE_SIZE, 4 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "decommitting pinned range\n");
    status = vmo->DecommitRange(5 * PAGE_SIZE, alloc_size - 5 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "decommitting unpinned range\n");

    vmo->Unpin(PAGE_SIZE, 4 * PAGE_SIZE);
    status = vmo->DecommitRange(PAGE_SIZE, 4 * PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "decommitting unpinned range\n");

    for (unsigned int i = 2; i < VM_PAGE_OBJECT_MAX_PIN_COUNT; ++i) {
        vmo->Unpin(0, PAGE_SIZE);
    }
    status = vmo->DecommitRange(0, PAGE_SIZE, &n);
    EXPECT_EQ(ZX_ERR_BAD_STATE, status, "decommitting unpinned range\n");

    vmo->Unpin(0, PAGE_SIZE);
    status = vmo->DecommitRange(0, PAGE_SIZE, &n);
    EXPECT_EQ(ZX_OK, status, "decommitting unpinned range\n");

    END_TEST;
}

// Creates a vm object, commits odd sized memory.
static bool vmo_odd_size_commit_test() {
    BEGIN_TEST;
    static const size_t alloc_size = 15;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    uint64_t committed;
    auto ret = vmo->CommitRange(0, alloc_size, &committed);
    EXPECT_EQ(0, ret, "committing vm object\n");
    EXPECT_EQ(ROUNDUP_PAGE_SIZE(alloc_size), committed,
              "committing vm object\n");
    END_TEST;
}

static bool vmo_create_physical_test() {
    BEGIN_TEST;

    paddr_t pa;
    vm_page_t* vm_page = pmm_alloc_page(0, &pa);
    uint32_t cache_policy;

    ASSERT_TRUE(vm_page, "");

    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");
    EXPECT_EQ(ZX_OK, vmo->GetMappingCachePolicy(&cache_policy), "try get");
    EXPECT_EQ(ARCH_MMU_FLAG_UNCACHED, cache_policy, "check initial cache policy");
    EXPECT_TRUE(vmo->is_contiguous(), "check contiguous");

    pmm_free_page(vm_page);

    END_TEST;
}

// Creates a vm object that commits contiguous memory.
static bool vmo_create_contiguous_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::CreateContiguous(PMM_ALLOC_FLAG_ANY, alloc_size, 0, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    EXPECT_TRUE(vmo->is_contiguous(), "vmo is contig\n");

    paddr_t last_pa;
    auto lookup_func = [](void* ctx, size_t offset, size_t index, paddr_t pa) {
        paddr_t* last_pa = static_cast<paddr_t*>(ctx);
        if (index != 0 && *last_pa + PAGE_SIZE != pa) {
            return ZX_ERR_BAD_STATE;
        }
        *last_pa = pa;
        return ZX_OK;
    };
    status = vmo->Lookup(0, alloc_size, 0, lookup_func, &last_pa);
    EXPECT_EQ(status, ZX_OK, "vmo lookup\n");

    END_TEST;
}

// Make sure decommitting is disallowed
static bool vmo_contiguous_decommit_test() {
    BEGIN_TEST;

    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::CreateContiguous(PMM_ALLOC_FLAG_ANY, alloc_size, 0, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    uint64_t n;
    status = vmo->DecommitRange(PAGE_SIZE, 4 * PAGE_SIZE, &n);
    ASSERT_EQ(status, ZX_ERR_NOT_SUPPORTED, "decommit fails due to pinned pages\n");
    status = vmo->DecommitRange(0, 4 * PAGE_SIZE, &n);
    ASSERT_EQ(status, ZX_ERR_NOT_SUPPORTED, "decommit fails due to pinned pages\n");
    status = vmo->DecommitRange(alloc_size - PAGE_SIZE, PAGE_SIZE, &n);
    ASSERT_EQ(status, ZX_ERR_NOT_SUPPORTED, "decommit fails due to pinned pages\n");

    // Make sure all pages are still present and contiguous
    paddr_t last_pa;
    auto lookup_func = [](void* ctx, size_t offset, size_t index, paddr_t pa) {
        paddr_t* last_pa = static_cast<paddr_t*>(ctx);
        if (index != 0 && *last_pa + PAGE_SIZE != pa) {
            return ZX_ERR_BAD_STATE;
        }
        *last_pa = pa;
        return ZX_OK;
    };
    status = vmo->Lookup(0, alloc_size, 0, lookup_func, &last_pa);
    ASSERT_EQ(status, ZX_OK, "vmo lookup\n");

    END_TEST;
}

// Creats a vm object, maps it, precommitted.
static bool vmo_precommitted_map_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    auto ka = VmAspace::kernel_aspace();
    void* ptr;
    auto ret = ka->MapObjectInternal(vmo, "test", 0, alloc_size, &ptr,
                                     0, VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ZX_OK, ret, "mapping object");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    auto err = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, err, "unmapping object");
    END_TEST;
}

// Creates a vm object, maps it, demand paged.
static bool vmo_demand_paged_map_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    auto ka = VmAspace::kernel_aspace();
    void* ptr;
    auto ret = ka->MapObjectInternal(vmo, "test", 0, alloc_size, &ptr,
                                     0, 0, kArchRwFlags);
    ASSERT_EQ(ret, ZX_OK, "mapping object");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    auto err = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, err, "unmapping object");
    END_TEST;
}

// Creates a vm object, maps it, drops ref before unmapping.
static bool vmo_dropped_ref_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    auto ka = VmAspace::kernel_aspace();
    void* ptr;
    auto ret = ka->MapObjectInternal(fbl::move(vmo), "test", 0, alloc_size, &ptr,
                                     0, VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ret, ZX_OK, "mapping object");

    EXPECT_NULL(vmo, "dropped ref to object");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    auto err = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, err, "unmapping object");
    END_TEST;
}

// Creates a vm object, maps it, fills it with data, unmaps,
// maps again somewhere else.
static bool vmo_remap_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    auto ka = VmAspace::kernel_aspace();
    void* ptr;
    auto ret = ka->MapObjectInternal(vmo, "test", 0, alloc_size, &ptr,
                                     0, VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ZX_OK, ret, "mapping object");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    auto err = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, err, "unmapping object");

    // map it again
    ret = ka->MapObjectInternal(vmo, "test", 0, alloc_size, &ptr,
                                0, VmAspace::VMM_FLAG_COMMIT, kArchRwFlags);
    ASSERT_EQ(ret, ZX_OK, "mapping object");

    // test that the pattern is still valid
    bool result = test_region((uintptr_t)ptr, ptr, alloc_size);
    EXPECT_TRUE(result, "testing region for corruption");

    err = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, err, "unmapping object");
    END_TEST;
}

// Creates a vm object, maps it, fills it with data, maps it a second time and
// third time somwehere else.
static bool vmo_double_remap_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    auto ka = VmAspace::kernel_aspace();
    void* ptr;
    auto ret = ka->MapObjectInternal(vmo, "test0", 0, alloc_size, &ptr,
                                     0, 0, kArchRwFlags);
    ASSERT_EQ(ZX_OK, ret, "mapping object");

    // fill with known pattern and test
    if (!fill_and_test(ptr, alloc_size))
        all_ok = false;

    // map it again
    void* ptr2;
    ret = ka->MapObjectInternal(vmo, "test1", 0, alloc_size, &ptr2,
                                0, 0, kArchRwFlags);
    ASSERT_EQ(ret, ZX_OK, "mapping object second time");
    EXPECT_NE(ptr, ptr2, "second mapping is different");

    // test that the pattern is still valid
    bool result = test_region((uintptr_t)ptr, ptr2, alloc_size);
    EXPECT_TRUE(result, "testing region for corruption");

    // map it a third time with an offset
    void* ptr3;
    static const size_t alloc_offset = PAGE_SIZE;
    ret = ka->MapObjectInternal(vmo, "test2", alloc_offset, alloc_size - alloc_offset,
                                &ptr3, 0, 0, kArchRwFlags);
    ASSERT_EQ(ret, ZX_OK, "mapping object third time");
    EXPECT_NE(ptr3, ptr2, "third mapping is different");
    EXPECT_NE(ptr3, ptr, "third mapping is different");

    // test that the pattern is still valid
    int mc =
        memcmp((uint8_t*)ptr + alloc_offset, ptr3, alloc_size - alloc_offset);
    EXPECT_EQ(0, mc, "testing region for corruption");

    ret = ka->FreeRegion((vaddr_t)ptr3);
    EXPECT_EQ(ZX_OK, ret, "unmapping object third time");

    ret = ka->FreeRegion((vaddr_t)ptr2);
    EXPECT_EQ(ZX_OK, ret, "unmapping object second time");

    ret = ka->FreeRegion((vaddr_t)ptr);
    EXPECT_EQ(ZX_OK, ret, "unmapping object");
    END_TEST;
}

static bool vmo_read_write_smoke_test() {
    BEGIN_TEST;
    static const size_t alloc_size = PAGE_SIZE * 16;

    // create object
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(0, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    // create test buffer
    fbl::AllocChecker ac;
    fbl::Array<uint8_t> a(new (&ac) uint8_t[alloc_size], alloc_size);
    ASSERT_TRUE(ac.check(), "");
    fill_region(99, a.get(), alloc_size);

    // write to it, make sure it seems to work with valid args
    zx_status_t err = vmo->Write(a.get(), 0, 0);
    EXPECT_EQ(ZX_OK, err, "writing to object");

    err = vmo->Write(a.get(), 0, 37);
    EXPECT_EQ(ZX_OK, err, "writing to object");

    err = vmo->Write(a.get(), 99, 37);
    EXPECT_EQ(ZX_OK, err, "writing to object");

    // can't write past end
    err = vmo->Write(a.get(), 0, alloc_size + 47);
    EXPECT_EQ(ZX_ERR_OUT_OF_RANGE, err, "writing to object");

    // can't write past end
    err = vmo->Write(a.get(), 31, alloc_size + 47);
    EXPECT_EQ(ZX_ERR_OUT_OF_RANGE, err, "writing to object");

    // should return an error because out of range
    err = vmo->Write(a.get(), alloc_size + 99, 42);
    EXPECT_EQ(ZX_ERR_OUT_OF_RANGE, err, "writing to object");

    // map the object
    auto ka = VmAspace::kernel_aspace();
    uint8_t* ptr;
    err = ka->MapObjectInternal(vmo, "test", 0, alloc_size, (void**)&ptr,
                                0, 0, kArchRwFlags);
    ASSERT_EQ(ZX_OK, err, "mapping object");

    // write to it at odd offsets
    err = vmo->Write(a.get(), 31, 4197);
    EXPECT_EQ(ZX_OK, err, "writing to object");
    int cmpres = memcmp(ptr + 31, a.get(), 4197);
    EXPECT_EQ(0, cmpres, "reading from object");

    // write to it, filling the object completely
    err = vmo->Write(a.get(), 0, alloc_size);
    EXPECT_EQ(ZX_OK, err, "writing to object");

    // test that the data was actually written to it
    bool result = test_region(99, ptr, alloc_size);
    EXPECT_TRUE(result, "writing to object");

    // unmap it
    ka->FreeRegion((vaddr_t)ptr);

    // test that we can read from it
    fbl::Array<uint8_t> b(new (&ac) uint8_t[alloc_size], alloc_size);
    ASSERT_TRUE(ac.check(), "can't allocate buffer");

    err = vmo->Read(b.get(), 0, alloc_size);
    EXPECT_EQ(ZX_OK, err, "reading from object");

    // validate the buffer is valid
    cmpres = memcmp(b.get(), a.get(), alloc_size);
    EXPECT_EQ(0, cmpres, "reading from object");

    // read from it at an offset
    err = vmo->Read(b.get(), 31, 4197);
    EXPECT_EQ(ZX_OK, err, "reading from object");
    cmpres = memcmp(b.get(), a.get() + 31, 4197);
    EXPECT_EQ(0, cmpres, "reading from object");
    END_TEST;
}

static bool vmo_cache_test() {
    BEGIN_TEST;

    paddr_t pa;
    vm_page_t* vm_page = pmm_alloc_page(0, &pa);
    auto ka = VmAspace::kernel_aspace();
    uint32_t cache_policy = ARCH_MMU_FLAG_UNCACHED_DEVICE;
    uint32_t cache_policy_get;
    void* ptr;

    ASSERT_TRUE(vm_page, "");
    // Test that the flags set/get properly
    {
        fbl::RefPtr<VmObject> vmo;
        zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
        ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
        ASSERT_TRUE(vmo, "vmobject creation\n");
        EXPECT_EQ(ZX_OK, vmo->GetMappingCachePolicy(&cache_policy_get), "try get");
        EXPECT_NE(cache_policy, cache_policy_get, "check initial cache policy");
        EXPECT_EQ(ZX_OK, vmo->SetMappingCachePolicy(cache_policy), "try set");
        EXPECT_EQ(ZX_OK, vmo->GetMappingCachePolicy(&cache_policy_get), "try get");
        EXPECT_EQ(cache_policy, cache_policy_get, "compare flags");
    }

    // Test valid flags
    for (uint32_t i = 0; i <= ARCH_MMU_FLAG_CACHE_MASK; i++) {
        fbl::RefPtr<VmObject> vmo;
        zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
        ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
        ASSERT_TRUE(vmo, "vmobject creation\n");
        EXPECT_EQ(ZX_OK, vmo->SetMappingCachePolicy(cache_policy), "try setting valid flags");
    }

    // Test invalid flags
    for (uint32_t i = ARCH_MMU_FLAG_CACHE_MASK + 1; i < 32; i++) {
        fbl::RefPtr<VmObject> vmo;
        zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
        ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
        ASSERT_TRUE(vmo, "vmobject creation\n");
        EXPECT_EQ(ZX_ERR_INVALID_ARGS, vmo->SetMappingCachePolicy(i), "try set with invalid flags");
    }

    // Test valid flags with invalid flags
    {
        fbl::RefPtr<VmObject> vmo;
        zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
        ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
        ASSERT_TRUE(vmo, "vmobject creation\n");
        EXPECT_EQ(ZX_ERR_INVALID_ARGS, vmo->SetMappingCachePolicy(cache_policy | 0x5), "bad 0x5");
        EXPECT_EQ(ZX_ERR_INVALID_ARGS, vmo->SetMappingCachePolicy(cache_policy | 0xA), "bad 0xA");
        EXPECT_EQ(ZX_ERR_INVALID_ARGS, vmo->SetMappingCachePolicy(cache_policy | 0x55), "bad 0x55");
        EXPECT_EQ(ZX_ERR_INVALID_ARGS, vmo->SetMappingCachePolicy(cache_policy | 0xAA), "bad 0xAA");
    }

    // Test that changing policy while mapped is blocked
    {
        fbl::RefPtr<VmObject> vmo;
        zx_status_t status = VmObjectPhysical::Create(pa, PAGE_SIZE, &vmo);
        ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
        ASSERT_TRUE(vmo, "vmobject creation\n");
        ASSERT_EQ(ZX_OK, ka->MapObjectInternal(vmo, "test", 0, PAGE_SIZE, (void**)&ptr, 0, 0,
                                               kArchRwFlags),
                  "map vmo");
        EXPECT_EQ(ZX_ERR_BAD_STATE, vmo->SetMappingCachePolicy(cache_policy),
                  "set flags while mapped");
        EXPECT_EQ(ZX_OK, ka->FreeRegion((vaddr_t)ptr), "unmap vmo");
        EXPECT_EQ(ZX_OK, vmo->SetMappingCachePolicy(cache_policy), "set flags after unmapping");
        ASSERT_EQ(ZX_OK, ka->MapObjectInternal(vmo, "test", 0, PAGE_SIZE, (void**)&ptr, 0, 0,
                                               kArchRwFlags),
                  "map vmo again");
        EXPECT_EQ(ZX_OK, ka->FreeRegion((vaddr_t)ptr), "unmap vmo");
    }

    pmm_free_page(vm_page);
    END_TEST;
}

static bool vmo_lookup_test() {
    BEGIN_TEST;

    static const size_t alloc_size = PAGE_SIZE * 16;
    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(status, ZX_OK, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    size_t pages_seen = 0;
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) {
        size_t* pages_seen = static_cast<size_t*>(context);
        (*pages_seen)++;
        return ZX_OK;
    };
    status = vmo->Lookup(0, alloc_size, 0, lookup_fn, &pages_seen);
    EXPECT_EQ(ZX_ERR_NO_MEMORY, status, "lookup on uncommitted pages\n");
    EXPECT_EQ(0u, pages_seen, "lookup on uncommitted pages\n");
    pages_seen = 0;

    uint64_t committed;
    status = vmo->CommitRange(PAGE_SIZE, PAGE_SIZE, &committed);
    EXPECT_EQ(ZX_OK, status, "committing vm object\n");
    EXPECT_EQ(static_cast<size_t>(PAGE_SIZE), committed, "committing vm object\n");

    // Should fail, since first page isn't mapped
    status = vmo->Lookup(0, alloc_size, 0, lookup_fn, &pages_seen);
    EXPECT_EQ(ZX_ERR_NO_MEMORY, status, "lookup on partially committed pages\n");
    EXPECT_EQ(0u, pages_seen, "lookup on partially committed pages\n");
    pages_seen = 0;

    // Should fail, but see the mapped page
    status = vmo->Lookup(PAGE_SIZE, alloc_size - PAGE_SIZE, 0, lookup_fn, &pages_seen);
    EXPECT_EQ(ZX_ERR_NO_MEMORY, status, "lookup on partially committed pages\n");
    EXPECT_EQ(1u, pages_seen, "lookup on partially committed pages\n");
    pages_seen = 0;

    // Should succeed
    status = vmo->Lookup(PAGE_SIZE, PAGE_SIZE, 0, lookup_fn, &pages_seen);
    EXPECT_EQ(ZX_OK, status, "lookup on partially committed pages\n");
    EXPECT_EQ(1u, pages_seen, "lookup on partially committed pages\n");
    pages_seen = 0;

    // Commit the rest
    status = vmo->CommitRange(0, alloc_size, &committed);
    EXPECT_EQ(ZX_OK, status, "committing vm object\n");
    EXPECT_EQ(alloc_size - PAGE_SIZE, committed, "committing vm object\n");

    status = vmo->Lookup(0, alloc_size, 0, lookup_fn, &pages_seen);
    EXPECT_EQ(ZX_OK, status, "lookup on partially committed pages\n");
    EXPECT_EQ(alloc_size / PAGE_SIZE, pages_seen, "lookup on partially committed pages\n");

    END_TEST;
}

// A range lookup that has to fault in a page missing from the page list must report that page
// under its own index, not under the index of the committed page that follows it.
static bool vmo_lookup_missing_page_index_test() {
    BEGIN_TEST;

    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, 2 * PAGE_SIZE, &vmo);
    ASSERT_EQ(ZX_OK, status, "vmobject creation\n");
    uint64_t committed;
    status = vmo->CommitRange(PAGE_SIZE, PAGE_SIZE, &committed);
    ASSERT_EQ(ZX_OK, status, "committing the second page\n");

    // Each index has to be reported exactly once.
    paddr_t pas[2] = {0, 0};
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) -> zx_status_t {
        paddr_t* pas = static_cast<paddr_t*>(context);
        if (index >= 2 || pas[index] != 0 || offset != index * PAGE_SIZE) {
            return ZX_ERR_BAD_STATE;
        }
        pas[index] = pa;
        return ZX_OK;
    };
    status = vmo->Lookup(0, 2 * PAGE_SIZE, VMM_PF_FLAG_SW_FAULT, lookup_fn, pas);
    EXPECT_EQ(ZX_OK, status, "lookup over a missing then a committed page\n");
    EXPECT_NE(0u, pas[0], "the missing page was reported\n");
    EXPECT_NE(0u, pas[1], "the committed page was reported\n");

    END_TEST;
}

// Tests that a VMO's zero pages are both found and deduped back to markers, and
// that the cases the dedup has to refuse are refused.
static bool vmo_zero_scan_test() {
    BEGIN_TEST;

    static const size_t alloc_size = PAGE_SIZE * 4;
    static const size_t alloc_pages = alloc_size / PAGE_SIZE;

    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, alloc_size, &vmo);
    ASSERT_EQ(ZX_OK, status, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    // An uncommitted VMO has no pages at all, zero or otherwise.
    EXPECT_EQ(0u, vmo->ScanForZeroPages(false), "scan of uncommitted vmo\n");

    uint64_t committed;
    status = vmo->CommitRange(0, alloc_size, &committed);
    ASSERT_EQ(ZX_OK, status, "committing vm object\n");
    ASSERT_EQ(alloc_size, committed, "committing vm object\n");

    // Freshly committed pages are zeroed, so every one of them is a candidate.
    EXPECT_EQ(alloc_pages, vmo->ScanForZeroPages(false), "scan of committed vmo\n");

    // A page with content in it is not.
    uint8_t data = 0xa5;
    status = vmo->Write(&data, 0, sizeof(data));
    ASSERT_EQ(ZX_OK, status, "writing to vm object\n");
    EXPECT_EQ(alloc_pages - 1, vmo->ScanForZeroPages(false), "scan with a non-zero page\n");

    // Writing the content back to zero makes it a candidate again: the scan reads
    // the page, it does not track whether it was ever written to.
    data = 0;
    status = vmo->Write(&data, 0, sizeof(data));
    ASSERT_EQ(ZX_OK, status, "zeroing vm object\n");
    EXPECT_EQ(alloc_pages, vmo->ScanForZeroPages(false), "scan after rezeroing\n");

    // A pinned page cannot be moved out from under whoever pinned it.
    status = vmo->Pin(PAGE_SIZE, PAGE_SIZE);
    ASSERT_EQ(ZX_OK, status, "pinning a page\n");
    EXPECT_EQ(alloc_pages - 1, vmo->ScanForZeroPages(false), "scan with a pinned page\n");
    vmo->Unpin(PAGE_SIZE, PAGE_SIZE);
    EXPECT_EQ(alloc_pages, vmo->ScanForZeroPages(false), "scan after unpinning\n");

    // A VMO the kernel has mapped is refused whole, since those mappings cannot be
    // safely unmapped and its pages are in use by the kernel regardless.
    void* ptr;
    VmAspace* ka = VmAspace::kernel_aspace();
    ASSERT_EQ(ZX_OK,
              ka->MapObjectInternal(vmo, "test", 0, alloc_size, &ptr, 0, 0, kArchRwFlags),
              "mapping vm object\n");
    EXPECT_EQ(0u, vmo->ScanForZeroPages(false), "scan of a kernel mapped vmo\n");
    EXPECT_EQ(ZX_OK, ka->FreeRegion((vaddr_t)ptr), "unmapping vm object\n");
    EXPECT_EQ(alloc_pages, vmo->ScanForZeroPages(false), "scan after unmapping\n");

    // Reclaiming replaces each page with a marker, so the pages are given back but
    // the VMO still reads as the zeroes it held.
    EXPECT_EQ(alloc_pages, vmo->ScanForZeroPages(true), "reclaiming scan\n");
    EXPECT_EQ(0u, vmo->AllocatedPages(), "pages freed by the reclaiming scan\n");
    EXPECT_EQ(0u, vmo->ScanForZeroPages(false), "rescan after reclaiming\n");

    for (size_t i = 0; i < alloc_pages; i++) {
        uint8_t readback = 0xff;
        status = vmo->Read(&readback, i * PAGE_SIZE, sizeof(readback));
        EXPECT_EQ(ZX_OK, status, "reading back a deduped vm object\n");
        EXPECT_EQ(0u, readback, "deduped page reads back as zero\n");
    }

    // A marker holds no page, so committing the range has to allocate a page for each
    // one again, and the range can then be pinned, as a BTI pin does.
    status = vmo->CommitRangePinned(0, alloc_size, false);
    EXPECT_EQ(ZX_OK, status, "commit and pin over markers\n");
    EXPECT_EQ(alloc_pages, vmo->AllocatedPages(), "markers committed again\n");
    if (status == ZX_OK) {
        vmo->Unpin(0, alloc_size);
    }

    END_TEST;
}

#if WITH_USER_PAGER
// Tests the other half of the dedup: that a page the kernel faults in to satisfy
// a write is left in the unswappable zero fork queue, and that the queue-driven
// scan the scanner thread runs finds it there and hands it to the dedup.
static bool vmo_zero_fork_queue_test() {
    BEGIN_TEST;

    // Hold the scanner off for the duration. It drains the same queue once a
    // second, so without this it could dedup the page before the checks below
    // look for it.
    AutoVmScannerDisable scanner_disable;

    fbl::RefPtr<VmObject> vmo;
    zx_status_t status = VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &vmo);
    ASSERT_EQ(ZX_OK, status, "vmobject creation\n");
    ASSERT_TRUE(vmo, "vmobject creation\n");

    // Map without committing, then store a zero through the mapping. A read
    // fault is answered with the shared zero page and commits nothing, so it
    // takes a write fault to get a page, and that is the path that classifies
    // one as a zero fork; an explicit commit does not. The page is zeroed on
    // allocation, so storing a zero leaves it a genuine dedup candidate.
    void* ptr;
    VmAspace* ka = VmAspace::kernel_aspace();
    ASSERT_EQ(ZX_OK, ka->MapObjectInternal(vmo, "test", 0, PAGE_SIZE, &ptr, 0, 0, kArchRwFlags),
              "mapping vm object\n");
    EXPECT_EQ(0u, vmo->AllocatedPages(), "mapping commits nothing\n");
    static_cast<volatile uint8_t*>(ptr)[0] = 0;
    EXPECT_EQ(1u, vmo->AllocatedPages(), "page faulted in\n");

    paddr_t pa = 0;
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) {
        *static_cast<paddr_t*>(context) = pa;
        return ZX_OK;
    };
    ASSERT_EQ(ZX_OK, vmo->Lookup(0, PAGE_SIZE, 0, lookup_fn, &pa), "looking up the page\n");
    vm_page_t* page = paddr_to_vm_page(pa);
    ASSERT_TRUE(page, "page for the faulted address\n");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsUnswappableZeroFork(page),
                "faulted page is queued as a zero fork\n");

    // The dedup refuses a VMO the kernel has mapped, so drop the mapping first.
    EXPECT_EQ(ZX_OK, ka->FreeRegion((vaddr_t)ptr), "unmapping vm object\n");

    // Drain the queue rather than scanning a fixed number of candidates: it is
    // popped from the oldest end, and this page is the newest in it. Whatever
    // else the rest of the system has queued gets deduped too, which is what the
    // scanner thread does every second anyway.
    scanner_do_zero_scan(UINT64_MAX);
    EXPECT_EQ(0u, vmo->AllocatedPages(), "page deduped back to a marker\n");

    uint8_t readback = 0xff;
    EXPECT_EQ(ZX_OK, vmo->Read(&readback, 0, sizeof(readback)), "reading the deduped vm object\n");
    EXPECT_EQ(0u, readback, "deduped page reads back as zero\n");

    END_TEST;
}

// Tests that destroying a detached pager-backed VMO closes its page source, as upstream's
// destructor does. Without that, the source of a detached VMO outlived it unclosed, and the pager's
// proxy with it; here ~PageSource asserts that it was closed.
static bool vmo_detach_closes_source_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    vm_page_t* page;
    fbl::RefPtr<VmObjectPaged> vmo;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, false, false, &page, &vmo),
              "creating a pager-backed vmo\n");
    vmo->DetachSource();
    EXPECT_EQ(0u, vmo->AllocatedPages(), "a detach frees the pages\n");
    vmo.reset();

    END_TEST;
}

// Tests that a lookup that would fault in a missing page of a pager-backed VMO fails, rather than
// asking the pager with no request to wait on, as the hypervisor's lookups of guest memory would.
// The same holds through a clone, whose lookup goes on to the pager-backed parent.
static bool vmo_lookup_missing_pager_page_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    fbl::RefPtr<VmObjectPaged> vmo;
    ASSERT_EQ(ZX_OK, vm_unittest::make_uncommitted_pager_vmo(1, false, false, &vmo),
              "creating a pager-backed vmo\n");
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) -> zx_status_t {
        return ZX_OK;
    };
    EXPECT_NE(ZX_OK, vmo->Lookup(0, PAGE_SIZE, VMM_PF_FLAG_WRITE | VMM_PF_FLAG_SW_FAULT,
                                 lookup_fn, nullptr),
              "the lookup finds no page\n");
    EXPECT_EQ(0u, vmo->AllocatedPages(), "nothing was committed\n");

    fbl::RefPtr<VmObject> clone;
    ASSERT_EQ(ZX_OK, vmo->CloneCOW(0, PAGE_SIZE, false, &clone), "cloning\n");
    EXPECT_NE(ZX_OK, clone->Lookup(0, PAGE_SIZE, VMM_PF_FLAG_SW_FAULT, lookup_fn, nullptr),
              "the clone's lookup finds no page\n");
    EXPECT_EQ(0u, clone->AllocatedPages(), "nothing was committed in the clone\n");

    END_TEST;
}

// Tests that a lookup through the kernel marks a pager-backed page accessed, as upstream's
// UpdateOnAccessLocked does, so that a page the kernel keeps reading does not age out of the
// page queues and get evicted while in use. A hardware fault is left to the page table
// accessed bits, and a clone's lookup marks the page in the parent that owns it. A DontNeed
// hint puts the pages in the queue the evictor drains first, and marking a page accessed takes
// it out again, as upstream's evictor_dont_need_pager_backed_test relies on.
static bool vmo_lookup_marks_accessed_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    static constexpr size_t kNumPages = 3;
    vm_page_t* pages[kNumPages];
    fbl::RefPtr<VmObjectPaged> vmo;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(kNumPages, false, false, pages, &vmo),
              "creating a pager-backed vmo\n");
    fbl::RefPtr<VmObject> clone;
    ASSERT_EQ(ZX_OK, vmo->CloneCOW(0, kNumPages * PAGE_SIZE, false, &clone), "cloning\n");

    ASSERT_EQ(ZX_OK, vmo->HintRange(0, kNumPages * PAGE_SIZE, VmObject::EvictionHint::DontNeed),
              "hinting DontNeed\n");
    for (size_t i = 0; i < kNumPages; i++) {
        ASSERT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(pages[i]),
                    "page in the DontNeed queue\n");
    }

    // Page 0: read through the VMO, as zx_vmo_read does.
    uint8_t data;
    EXPECT_EQ(ZX_OK, vmo->Read(&data, 0, sizeof(data)), "reading page 0\n");
    // Page 1: a hardware fault, as a mapping would take.
    {
        fbl::AutoLock guard(vmo->lock());
        vm_page_t* page = nullptr;
        EXPECT_EQ(ZX_OK, vmo->GetPageLocked(PAGE_SIZE, VMM_PF_FLAG_HW_FAULT,
                                            DirtyTrackingAction::None, nullptr, nullptr, &page,
                                            nullptr),
                  "hardware fault on page 1\n");
        EXPECT_EQ(pages[1], page, "page 1 found\n");
    }
    // Page 2: read through the clone, which finds the page in the parent.
    EXPECT_EQ(ZX_OK, clone->Read(&data, 2 * PAGE_SIZE, sizeof(data)), "reading page 2\n");

    size_t queue = 0;
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(pages[0]),
                 "a read takes the page out of DontNeed\n");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[0], &queue),
                "a read page is pager-backed\n");
    EXPECT_LT(queue, PageQueues::kNumActiveQueues, "a read page is active\n");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(pages[1]),
                "a hardware fault leaves the page in DontNeed\n");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(pages[2]),
                 "a read through the clone takes the parent's page out of DontNeed\n");

    END_TEST;
}

// Tests that a clone of a pager-backed VMO dedups its zero forks, as upstream's does. The parent
// holds a zero marker the pager supplied, a write through the clone forks the zero page, and the
// scanner returns the fork to a marker that still reads as zero, leaving the parent alone.
static bool vmo_pager_clone_zero_fork_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    fbl::RefPtr<VmObjectPaged> vmo;
    ASSERT_EQ(ZX_OK, vm_unittest::make_uncommitted_pager_vmo(1, false, false, &vmo),
              "creating a pager-backed vmo\n");
    // An aux VMO with nothing committed hands over an empty slot, which the supply turns into a
    // zero marker.
    fbl::RefPtr<VmObject> aux;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &aux), "aux vmo\n");
    VmPageSpliceList splice;
    ASSERT_EQ(ZX_OK, aux->TakePages(0, PAGE_SIZE, &splice), "taking the empty slot\n");
    ASSERT_EQ(ZX_OK, vmo->SupplyPages(0, PAGE_SIZE, &splice), "supplying a zero marker\n");
    EXPECT_EQ(0u, vmo->AllocatedPages(), "the parent holds a marker\n");

    fbl::RefPtr<VmObject> clone;
    ASSERT_EQ(ZX_OK, vmo->CloneCOW(0, PAGE_SIZE, false, &clone), "cloning\n");

    // Store a zero through a mapping of the clone. The hardware write fault forks the zero page
    // the parent hands out for its marker.
    void* ptr;
    VmAspace* ka = VmAspace::kernel_aspace();
    ASSERT_EQ(ZX_OK, ka->MapObjectInternal(clone, "test", 0, PAGE_SIZE, &ptr, 0, 0, kArchRwFlags),
              "mapping the clone\n");
    static_cast<volatile uint8_t*>(ptr)[0] = 0;
    EXPECT_EQ(1u, clone->AllocatedPages(), "the write forked a page into the clone\n");

    paddr_t pa = 0;
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) {
        *static_cast<paddr_t*>(context) = pa;
        return ZX_OK;
    };
    ASSERT_EQ(ZX_OK, clone->Lookup(0, PAGE_SIZE, 0, lookup_fn, &pa), "looking up the fork\n");
    vm_page_t* page = paddr_to_vm_page(pa);
    ASSERT_TRUE(page, "page for the fork\n");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsUnswappableZeroFork(page),
                "the clone's fork is queued as a zero fork\n");

    // The dedup refuses a VMO the kernel has mapped, so drop the mapping first, then drain the
    // queue as vmo_zero_fork_queue_test does.
    EXPECT_EQ(ZX_OK, ka->FreeRegion((vaddr_t)ptr), "unmapping the clone\n");
    scanner_do_zero_scan(UINT64_MAX);
    EXPECT_EQ(0u, clone->AllocatedPages(), "the fork deduped back to a marker\n");
    EXPECT_EQ(0u, vmo->AllocatedPages(), "the parent is untouched\n");

    uint8_t readback = 0xff;
    EXPECT_EQ(ZX_OK, clone->Read(&readback, 0, sizeof(readback)), "reading the clone\n");
    EXPECT_EQ(0u, readback, "the clone reads back as zero\n");

    // A marker in a clone has to hide whatever the parent holds, so try one over a parent page
    // that is not zero: fork the page into the clone, zero the clone's copy, and reclaim it.
    vm_page_t* parent_page;
    fbl::RefPtr<VmObjectPaged> parent;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, false, false, &parent_page, &parent),
              "creating a second pager-backed vmo\n");
    const uint8_t kParentByte = 0xa5;
    ASSERT_EQ(ZX_OK, parent->Write(&kParentByte, 0, sizeof(kParentByte)), "writing the parent\n");
    fbl::RefPtr<VmObject> clone2;
    ASSERT_EQ(ZX_OK, parent->CloneCOW(0, PAGE_SIZE, false, &clone2), "cloning again\n");
    const uint8_t kZero = 0;
    ASSERT_EQ(ZX_OK, clone2->Write(&kZero, 0, sizeof(kZero)), "zeroing the clone's copy\n");
    EXPECT_EQ(1u, clone2->AllocatedPages(), "the write forked the parent's page\n");
    EXPECT_EQ(1u, clone2->ScanForZeroPages(true), "the clone's zero copy is reclaimed\n");
    EXPECT_EQ(0u, clone2->AllocatedPages(), "the clone holds a marker\n");

    readback = 0xff;
    EXPECT_EQ(ZX_OK, clone2->Read(&readback, 0, sizeof(readback)), "reading the clone\n");
    EXPECT_EQ(0u, readback, "the clone's marker reads as zero, not as the parent\n");
    readback = 0;
    EXPECT_EQ(ZX_OK, parent->Read(&readback, 0, sizeof(readback)), "reading the parent\n");
    EXPECT_EQ(kParentByte, readback, "the parent keeps its content\n");

    END_TEST;
}

// Looks up |vmo|'s page at |offset| as a software fault would, so that it counts as an access, as
// upstream's GetPageBlocking does in the tests below.
static zx_status_t touch_page(VmObjectPaged* vmo, uint64_t offset) {
    fbl::AutoLock guard(vmo->lock());
    return vmo->GetPageLocked(offset, VMM_PF_FLAG_SW_FAULT, DirtyTrackingAction::None, nullptr,
                              nullptr, nullptr, nullptr);
}

// Returns |vmo|'s committed page at |offset|, or null.
static vm_page_t* lookup_page(VmObject* vmo, uint64_t offset) {
    paddr_t pa = 0;
    auto lookup_fn = [](void* context, size_t offset, size_t index, paddr_t pa) {
        *static_cast<paddr_t*>(context) = pa;
        return ZX_OK;
    };
    if (vmo->Lookup(offset, PAGE_SIZE, 0, lookup_fn, &pa) != ZX_OK) {
        return nullptr;
    }
    return paddr_to_vm_page(pa);
}

// The following three tests are upstream's, from zircon/kernel/vm/unittests/vmo_unittest.cc.
// RemovePageForEviction is VmObjectPaged's here rather than its VmCowPages', and a page it takes
// is the caller's to free, as it is upstream.

static bool vmo_dirty_pages_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    // Create a pager-backed VMO with a single page.
    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                           /*resizable=*/false, &page, &vmo),
              "");

    // Newly created page should be in the first pager backed page queue.
    size_t queue;
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Rotate the queues and check the page moves.
    pmm_page_queues().RotatePagerBackedQueues();
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(1u, queue, "");

    // Accessing the page should move it back to the first queue.
    EXPECT_EQ(ZX_OK, touch_page(vmo.get(), 0), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Now simulate a write to the page. This should move the page to the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // Accessing the page again should not move the page out of the dirty queue.
    EXPECT_EQ(ZX_OK, touch_page(vmo.get(), 0), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    END_TEST;
}

static bool vmo_dirty_pages_writeback_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    // Create a pager-backed VMO with a single page.
    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                           /*resizable=*/false, &page, &vmo),
              "");

    // Newly created page should be in the first pager backed page queue.
    size_t queue;
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Now simulate a write to the page. This should move the page to the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // Begin writeback on the page. This should still keep the page in the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->WritebackBegin(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // Accessing the page should not move the page out of the dirty queue either.
    ASSERT_EQ(ZX_OK, touch_page(vmo.get(), 0), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // End writeback on the page. This should finally move the page out of the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->WritebackEnd(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // We should be able to rotate the page as usual.
    pmm_page_queues().RotatePagerBackedQueues();
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(1u, queue, "");

    // Another write moves the page back to the Dirty queue.
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Clean the page again, and try to evict it.
    ASSERT_EQ(ZX_OK, vmo->WritebackBegin(0, PAGE_SIZE), "");
    ASSERT_EQ(ZX_OK, vmo->WritebackEnd(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // We should now be able to evict the page.
    ASSERT_TRUE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow), "");
    pmm_free_page(page);

    END_TEST;
}

static bool vmo_dirty_pages_with_hints_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    // Create a pager-backed VMO with a single page.
    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                           /*resizable=*/false, &page, &vmo),
              "");

    // Newly created page should be in the first pager backed page queue.
    size_t queue;
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Now simulate a write to the page. This should move the page to the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Hint DontNeed on the page. It should remain in the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->HintRange(0, PAGE_SIZE, VmObject::EvictionHint::DontNeed), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(page), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // Hint AlwaysNeed on the page. It should remain in the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->HintRange(0, PAGE_SIZE, VmObject::EvictionHint::AlwaysNeed), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Clean the page.
    ASSERT_EQ(ZX_OK, vmo->WritebackBegin(0, PAGE_SIZE), "");
    ASSERT_EQ(ZX_OK, vmo->WritebackEnd(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Eviction should fail still because we hinted AlwaysNeed previously.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Eviction should succeed if we ignore the hint.
    ASSERT_TRUE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Ignore), "");
    pmm_free_page(page);

    // Reset the vmo and retry some of the same actions as before, this time dirtying
    // the page *after* hinting.
    vmo.reset();

    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                           /*resizable=*/false, &page, &vmo),
              "");

    // Newly created page should be in the first pager backed page queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page, &queue), "");
    EXPECT_EQ(0u, queue, "");

    // Hint DontNeed on the page. This should move the page to the DontNeed queue.
    ASSERT_EQ(ZX_OK, vmo->HintRange(0, PAGE_SIZE, VmObject::EvictionHint::DontNeed), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(page), "");

    // Write to the page now. This should move it to the dirty queue.
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDontNeed(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Should not be able to evict a dirty page.
    ASSERT_FALSE(vmo->RemovePageForEviction(page, 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    END_TEST;
}

static size_t pager_backed_total(const PageQueues::Counts& counts) {
    size_t total = 0;
    for (size_t count : counts.pager_backed) {
        total += count;
    }
    return total;
}

// Tests that the queue counts report the Dirty pager backed queue, which a later upstream release
// added to them. A queue of the test's own keeps the counts free of the running system's pages.
static bool page_queues_dirty_count_test() {
    BEGIN_TEST;

    // Any VMO serves as the backlink; the queues only record it.
    fbl::RefPtr<VmObject> vmo;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &vmo), "");
    VmObjectPaged* object = static_cast<VmObjectPaged*>(vmo.get());

    paddr_t pa;
    vm_page_t* page = pmm_alloc_page(PMM_ALLOC_FLAG_ANY, &pa);
    ASSERT_NONNULL(page, "");
    // Make it an object page with no owner yet, as a VMO does before it queues one.
    page->state = VM_PAGE_STATE_OBJECT;
    page->flags = 0;
    page->object.pin_count = 0;
    page->object.always_need = 0;
    page->object.clear_object();
    page->object.page_queue_priv.store(0);

    PageQueues pq;
    pq.SetPagerBacked(page, object, 0);
    EXPECT_EQ(1u, pager_backed_total(pq.QueueCounts()), "");
    EXPECT_EQ(0u, pq.QueueCounts().pager_backed_dirty, "");

    pq.MoveToPagerBackedDirty(page, object, 0);
    EXPECT_EQ(0u, pager_backed_total(pq.QueueCounts()), "");
    EXPECT_EQ(1u, pq.QueueCounts().pager_backed_dirty, "");
    EXPECT_TRUE(pq.DebugPageIsPagerBackedDirty(page), "");

    pq.MoveToPagerBacked(page, object, 0);
    EXPECT_EQ(1u, pager_backed_total(pq.QueueCounts()), "");
    EXPECT_EQ(0u, pq.QueueCounts().pager_backed_dirty, "");

    pq.Remove(page);
    pmm_free_page(page);

    END_TEST;
}

// Tests the ways this tree dirties a page that upstream's tests above do not reach. A write that
// replaces a zero marker, and a write past the boundary up to which the pager supplies content,
// both commit a page that starts out dirty, and it goes to the Dirty queue. A write to an
// anonymous VMO, and a write through a clone of a pager-backed VMO, also set the page's dirty
// flag, but those pages are not the pager's and stay out of the Dirty queue, and the clone's
// parent keeps its page clean.
static bool vmo_dirty_queue_placement_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    // A resizable pager-backed VMO whose first page is a zero marker the pager supplied.
    fbl::RefPtr<VmObjectPaged> vmo;
    ASSERT_EQ(ZX_OK, vm_unittest::make_uncommitted_pager_vmo(1, /*trap_dirty=*/false,
                                                             /*resizable=*/true, &vmo),
              "");
    fbl::RefPtr<VmObject> aux;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &aux), "");
    VmPageSpliceList splice;
    ASSERT_EQ(ZX_OK, aux->TakePages(0, PAGE_SIZE, &splice), "");
    ASSERT_EQ(ZX_OK, vmo->SupplyPages(0, PAGE_SIZE, &splice), "");

    // A write over the marker.
    const uint8_t data = 0xa5;
    ASSERT_EQ(ZX_OK, vmo->Write(&data, 0, sizeof(data)), "writing over the marker");
    vm_page_t* page = lookup_page(vmo.get(), 0);
    ASSERT_NONNULL(page, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "a marker written is dirty");

    // Grow the VMO and write past the end of what the pager supplied.
    ASSERT_EQ(ZX_OK, vmo->Resize(2 * PAGE_SIZE), "");
    ASSERT_EQ(ZX_OK, vmo->Write(&data, PAGE_SIZE, sizeof(data)), "writing past the boundary");
    page = lookup_page(vmo.get(), PAGE_SIZE);
    ASSERT_NONNULL(page, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "a page past it is dirty");

    // A write to a page the pager supplied, at an offset inside the page rather than at its start.
    fbl::RefPtr<VmObjectPaged> supplied;
    vm_page_t* supplied_page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/false,
                                                           /*resizable=*/false, &supplied_page,
                                                           &supplied),
              "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(supplied_page),
                "a supplied page is clean");
    ASSERT_EQ(ZX_OK, supplied->Write(&data, 1, sizeof(data)), "writing inside a supplied page");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(supplied_page),
                "a supplied page written is dirty");

    // An anonymous VMO's page.
    fbl::RefPtr<VmObject> anon;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &anon), "");
    ASSERT_EQ(ZX_OK, anon->Write(&data, 0, sizeof(data)), "writing an anonymous vmo");
    page = lookup_page(anon.get(), 0);
    ASSERT_NONNULL(page, "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "anonymous is not queued");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsAnyUnswappable(page), "anonymous is unswappable");

    // A clone of a pager-backed VMO, written over a clean page of its parent.
    fbl::RefPtr<VmObjectPaged> parent;
    vm_page_t* parent_page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/false,
                                                           /*resizable=*/false, &parent_page,
                                                           &parent),
              "");
    fbl::RefPtr<VmObject> clone;
    ASSERT_EQ(ZX_OK, parent->CloneCOW(0, PAGE_SIZE, false, &clone), "");
    ASSERT_EQ(ZX_OK, clone->Write(&data, 0, sizeof(data)), "writing the clone");
    page = lookup_page(clone.get(), 0);
    ASSERT_NONNULL(page, "");
    EXPECT_NE(parent_page, page, "the write forked the page into the clone");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "a fork is not queued");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBackedDirty(parent_page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(parent_page), "the parent stays clean");

    END_TEST;
}

// Tests that pinning a pager-backed page moves it to the Wired queue and keeps its backlink, and
// that unpinning returns it to the pager-backed queues. Ported from upstream F7's
// vmo_pinning_backlink_test.
static bool vmo_pinning_backlink_test() {
    BEGIN_TEST;
    // Disable the page scanner as this test would be flaky if our pages get evicted by someone
    // else.
    AutoVmScannerDisable scanner_disable;

    // Create a pager-backed VMO with two pages, so we can verify a non-zero offset value.
    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* pages[2];
    zx_status_t status = vm_unittest::make_committed_pager_vmo(2, /*trap_dirty=*/false,
                                                               /*resizable=*/false, pages, &vmo);
    ASSERT_EQ(ZX_OK, status, "");

    // Pages should be in the pager queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[0]), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[1]), "");

    // Verify backlink information.
    VmObjectPaged* object = vmo.get();
    EXPECT_EQ(object, pages[0]->object.get_object(), "");
    EXPECT_EQ(0u, pages[0]->object.get_page_offset(), "");
    EXPECT_EQ(object, pages[1]->object.get_object(), "");
    EXPECT_EQ(static_cast<uint64_t>(PAGE_SIZE), pages[1]->object.get_page_offset(), "");

    // Pin the pages.
    status = vmo->CommitRangePinned(0, 2 * PAGE_SIZE, false);
    ASSERT_EQ(ZX_OK, status, "");

    // Pages should be in the wired queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(pages[0]), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(pages[1]), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(pages[0]), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(pages[1]), "");

    // Moving to the wired queue should retain backlink information.
    EXPECT_EQ(object, pages[0]->object.get_object(), "");
    EXPECT_EQ(0u, pages[0]->object.get_page_offset(), "");
    EXPECT_EQ(object, pages[1]->object.get_object(), "");
    EXPECT_EQ(static_cast<uint64_t>(PAGE_SIZE), pages[1]->object.get_page_offset(), "");

    // A pinned page cannot be evicted.
    EXPECT_FALSE(vmo->RemovePageForEviction(pages[0], 0, VmObjectPaged::EvictionHintAction::Follow),
                 "");

    // Unpin the pages.
    vmo->Unpin(0, 2 * PAGE_SIZE);

    // Pages should be back in the pager queue.
    EXPECT_FALSE(pmm_page_queues().DebugPageIsWired(pages[0]), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsWired(pages[1]), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[0]), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[1]), "");

    END_TEST;
}

// Tests updating dirty state of pages while they are pinned. Ported from upstream's
// vmo_pinning_dirty_state_test (01a10590aa9b, F27), where a pinned page stopped moving between
// queues on its dirty and clean transitions.
static bool vmo_pinning_dirty_state_test() {
    BEGIN_TEST;
    // Disable the page scanner as this test would be flaky if our pages get evicted by someone
    // else.
    AutoVmScannerDisable scanner_disable;

    // Create a pager-backed VMO with a single page.
    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* page;
    zx_status_t status = vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                               /*resizable=*/false, &page, &vmo);
    ASSERT_EQ(ZX_OK, status, "");

    // Page should be in the pager queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page), "");

    // Pin the page.
    status = vmo->CommitRangePinned(0, PAGE_SIZE, false);
    ASSERT_EQ(ZX_OK, status, "");

    // Page should be in the wired queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "");
    EXPECT_FALSE(pmm_page_queues().DebugPageIsPagerBacked(page), "");

    // Dirty the page while pinned. So this tests a transition to Dirty with pin count > 0. This
    // should retain the page in the wired queue.
    status = vmo->DirtyPages(0, PAGE_SIZE);
    ASSERT_EQ(ZX_OK, status, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "");

    // Unpin the page.
    vmo->Unpin(0, PAGE_SIZE);

    // Page should be back in the pager dirty queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Start writeback on the page so that its state changes to AwaitingClean. It should still be in
    // the dirty queue.
    status = vmo->WritebackBegin(0, PAGE_SIZE);
    ASSERT_EQ(ZX_OK, status, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "");

    // Pin for read, so that the dirty state is not changed. But since it is pinned, it should move
    // to the wired queue.
    status = vmo->CommitRangePinned(0, PAGE_SIZE, false);
    ASSERT_EQ(ZX_OK, status, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "");

    // Now end the writeback so that the page is cleaned. So this tests a transition to Clean with
    // pin count > 0.
    status = vmo->WritebackEnd(0, PAGE_SIZE);
    ASSERT_EQ(ZX_OK, status, "");

    // Page should still be in the wired queue.
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "");

    // Unpin the page.
    vmo->Unpin(0, PAGE_SIZE);

    // Pages should be back in the pager reclaim queue.
    EXPECT_FALSE(pmm_page_queues().DebugPageIsWired(page), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page), "");

    // The only remaining transition is to AwaitingClean with pin count > 0. This cannot happen
    // because we can only move to AwaitingClean from Dirty, but if a page is Dirty with pin count >
    // 0, it will never leave the Dirty state.

    END_TEST;
}

// Tests that a dirty page that is pinned stays dirty through a writeback, as upstream does, and
// that a pinned page of an anonymous VMO goes to the Wired queue and back to the unswappable queue.
static bool vmo_pinning_writeback_and_anonymous_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/true,
                                                           /*resizable=*/false, &page, &vmo),
              "");
    ASSERT_EQ(ZX_OK, vmo->DirtyPages(0, PAGE_SIZE), "");
    ASSERT_EQ(ZX_OK, vmo->CommitRangePinned(0, PAGE_SIZE, false), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "a dirty page pinned is wired");

    // A writeback begun while the page is pinned leaves it dirty, so its end cleans nothing.
    ASSERT_EQ(ZX_OK, vmo->WritebackBegin(0, PAGE_SIZE), "");
    EXPECT_FALSE(page->flags & VM_PAGE_PAGER_CLEANING, "a pinned page is not awaiting clean");
    ASSERT_EQ(ZX_OK, vmo->WritebackEnd(0, PAGE_SIZE), "");
    EXPECT_TRUE(page->flags & VM_PAGE_PAGER_DIRTY, "a pinned page stays dirty");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "");

    vmo->Unpin(0, PAGE_SIZE);
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "back to the dirty queue");

    // Once unpinned, the page can be written back.
    ASSERT_EQ(ZX_OK, vmo->WritebackBegin(0, PAGE_SIZE), "");
    ASSERT_EQ(ZX_OK, vmo->WritebackEnd(0, PAGE_SIZE), "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(page), "clean after the writeback");

    // An anonymous VMO's page.
    fbl::RefPtr<VmObject> anon;
    ASSERT_EQ(ZX_OK, VmObjectPaged::Create(PMM_ALLOC_FLAG_ANY, PAGE_SIZE, &anon), "");
    ASSERT_EQ(ZX_OK, anon->CommitRangePinned(0, PAGE_SIZE, false), "");
    vm_page_t* anon_page = lookup_page(anon.get(), 0);
    ASSERT_NONNULL(anon_page, "");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(anon_page), "an anonymous page pinned is wired");
    anon->Unpin(0, PAGE_SIZE);
    EXPECT_TRUE(pmm_page_queues().DebugPageIsUnswappable(anon_page),
                "and unswappable once unpinned");

    END_TEST;
}

// Tests that a pin for writing dirties the pages of a pager-backed VMO once they are pinned, as
// upstream has done since F8, and keeps them in the Wired queue until they are unpinned, while a
// pin for reading leaves them clean. A pin of a clone forks its pages and leaves the parent's
// pages clean. Trapping dirty transitions needs a real pager, so the userspace pager tests cover
// that.
static bool vmo_pin_for_write_test() {
    BEGIN_TEST;
    AutoVmScannerDisable scanner_disable;

    fbl::RefPtr<VmObjectPaged> vmo;
    vm_page_t* pages[2];
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(2, /*trap_dirty=*/false,
                                                           /*resizable=*/false, pages, &vmo),
              "");

    // A pin for reading leaves the page clean.
    ASSERT_EQ(ZX_OK, vmo->CommitRangePinned(0, PAGE_SIZE, false), "");
    EXPECT_FALSE(pages[0]->flags & VM_PAGE_PAGER_DIRTY, "a read pin does not dirty");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(pages[0]), "");
    vmo->Unpin(0, PAGE_SIZE);
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(pages[0]), "");

    // A pin for writing dirties both pages and keeps them wired.
    ASSERT_EQ(ZX_OK, vmo->CommitRangePinned(0, 2 * PAGE_SIZE, true), "");
    for (vm_page_t* page : pages) {
        EXPECT_TRUE(page->flags & VM_PAGE_PAGER_DIRTY, "a write pin dirties");
        EXPECT_TRUE(pmm_page_queues().DebugPageIsWired(page), "and the page stays wired");
    }
    vmo->Unpin(0, 2 * PAGE_SIZE);
    for (vm_page_t* page : pages) {
        EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBackedDirty(page), "dirty once unpinned");
    }

    // A pin for writing of a clone forks the page into the clone, and the parent's stays clean.
    fbl::RefPtr<VmObjectPaged> parent;
    vm_page_t* parent_page;
    ASSERT_EQ(ZX_OK, vm_unittest::make_committed_pager_vmo(1, /*trap_dirty=*/false,
                                                           /*resizable=*/false, &parent_page,
                                                           &parent),
              "");
    fbl::RefPtr<VmObject> clone;
    ASSERT_EQ(ZX_OK, parent->CloneCOW(0, PAGE_SIZE, false, &clone), "");
    ASSERT_EQ(ZX_OK, clone->CommitRangePinned(0, PAGE_SIZE, true), "");
    EXPECT_FALSE(parent_page->flags & VM_PAGE_PAGER_DIRTY, "the parent stays clean");
    EXPECT_TRUE(pmm_page_queues().DebugPageIsPagerBacked(parent_page), "");
    clone->Unpin(0, PAGE_SIZE);

    END_TEST;
}

// A page provider that takes requests and waits on their events as the pager proxy does, without
// a pager behind it: the test completes the requests itself.
class AsyncStubPageProvider : public PageProvider {
public:
    const PageSourceProperties& properties() const override { return properties_; }
    PageRequest* sent() const { return sent_; }

private:
    bool GetPageSync(uint64_t offset, VmoDebugInfo vmo_debug_info, vm_page_t** const page_out,
                     paddr_t* const pa_out) override {
        return false;
    }
    void SendAsyncRequest(PageRequest* request) override { sent_ = request; }
    void ClearAsyncRequest(PageRequest* request) override {
        if (sent_ == request) {
            sent_ = nullptr;
        }
    }
    void SwapAsyncRequest(PageRequest* old, PageRequest* new_req) override {
        if (sent_ == old) {
            sent_ = new_req;
        }
    }
    bool DebugIsPageOk(vm_page_t* page, uint64_t offset) override { return true; }
    void OnDetach() override {}
    void OnClose() override {}
    // A bounded wait: a request that is never completed fails the test instead of hanging it.
    zx_status_t WaitOnEvent(Event* event) override {
        return event->Wait(current_time() + ZX_SEC(5));
    }
    void Dump() override {}
    bool SupportsPageRequestType(page_request_type type) const override {
        return type == page_request_type::READ;
    }

    PageSourceProperties properties_{
        .is_user_pager = true,
        .is_preserving_page_content = true,
        .is_providing_specific_physical_pages = false,
        .is_handling_free = false,
    };
    PageRequest* sent_ = nullptr;
};

// A request failed before its requester waits on it must still report the failure. The requester
// drops its locks before it waits, and the pager can fail the request in between, so the event is
// signaled while nobody waits on it. Before the fix this kernel's Event lost the status, Wait()
// returned ZX_OK, and callers such as the ALWAYS_NEED loop asked for the failed page again.
static bool page_request_failed_before_wait_test() {
    BEGIN_TEST;

    fbl::AllocChecker ac;
    fbl::RefPtr<AsyncStubPageProvider> provider =
        fbl::MakeRefCountedChecked<AsyncStubPageProvider>(&ac);
    ASSERT_TRUE(ac.check(), "");
    AsyncStubPageProvider* stub = provider.get();
    fbl::RefPtr<PageSource> src = fbl::MakeRefCountedChecked<PageSource>(&ac, fbl::move(provider));
    ASSERT_TRUE(ac.check(), "");
    // ~PageSource asserts it was detached and closed, so do that on every way out.
    auto cleanup = fbl::MakeAutoCall([&src]() {
        src->Detach();
        src->Close();
    });

    vm_page_t* page = nullptr;
    paddr_t pa = 0;
    const zx_status_t failures[] = {ZX_ERR_IO, ZX_ERR_NO_MEMORY};
    for (zx_status_t failure : failures) {
        // The second request for the same page waits on the first one's completion, from its
        // overlap list, and must see the failure too.
        PageRequest request;
        PageRequest overlapping;
        ASSERT_EQ(ZX_ERR_SHOULD_WAIT, src->GetPage(0, &request, VmoDebugInfo{}, &page, &pa), "");
        ASSERT_EQ(&request, stub->sent(), "the request went to the provider");
        ASSERT_EQ(ZX_ERR_SHOULD_WAIT,
                  src->GetPage(0, &overlapping, VmoDebugInfo{}, &page, &pa), "");
        ASSERT_EQ(&request, stub->sent(), "the overlapping request was not sent");

        src->OnPagesFailed(0, PAGE_SIZE, failure);
        EXPECT_EQ(failure, request.Wait(), "the failure survives a wait that comes after it");
        EXPECT_EQ(failure, overlapping.Wait(), "and reaches the overlapping request");
    }

    // A request supplied before the wait still reads as fulfilled.
    {
        PageRequest request;
        ASSERT_EQ(ZX_ERR_SHOULD_WAIT, src->GetPage(0, &request, VmoDebugInfo{}, &page, &pa), "");
        src->OnPagesSupplied(0, PAGE_SIZE);
        EXPECT_EQ(ZX_OK, request.Wait(), "");
    }

    // A request outstanding when the source detaches fails with ZX_ERR_BAD_STATE, also when it
    // is waited on afterwards.
    PageRequest request;
    ASSERT_EQ(ZX_ERR_SHOULD_WAIT, src->GetPage(0, &request, VmoDebugInfo{}, &page, &pa), "");
    src->Detach();
    EXPECT_EQ(ZX_ERR_BAD_STATE, request.Wait(), "");

    END_TEST;
}

#endif  // WITH_USER_PAGER

// TODO(ZX-1431): The ARM code's error codes are always ZX_ERR_INTERNAL, so
// special case that.
#if ARCH_ARM64
#define MMU_EXPECT_EQ(exp, act, msg) EXPECT_EQ(ZX_ERR_INTERNAL, act, msg)
#else
#define MMU_EXPECT_EQ(exp, act, msg) EXPECT_EQ(exp, act, msg)
#endif

static bool arch_noncontiguous_map() {
    BEGIN_TEST;

    // Get some phys pages to test on
    paddr_t phys[3];
    struct list_node phys_list = LIST_INITIAL_VALUE(phys_list);
    size_t count = pmm_alloc_pages(fbl::count_of(phys), 0, &phys_list);
    ASSERT_EQ(count, fbl::count_of(phys), "");
    {
        size_t i = 0;
        vm_page_t* p;
        list_for_every_entry (&phys_list, p, vm_page_t, queue_node) {
            phys[i] = p->paddr();
            ++i;
        }
    }

    zx_status_t status;
    {
        ArchVmAspace aspace;
        status = aspace.Init(USER_ASPACE_BASE, USER_ASPACE_SIZE, 0);
        ASSERT_EQ(ZX_OK, status, "failed to init aspace\n");

        // Attempt to map a set of vm_page_t
        size_t mapped;
        vaddr_t base = USER_ASPACE_BASE + 10 * PAGE_SIZE;
        status = aspace.Map(base, phys, fbl::count_of(phys), ARCH_MMU_FLAG_PERM_READ, &mapped);
        ASSERT_EQ(ZX_OK, status, "failed first map\n");
        EXPECT_EQ(fbl::count_of(phys), mapped, "weird first map\n");
        for (size_t i = 0; i < fbl::count_of(phys); ++i) {
            paddr_t paddr;
            uint mmu_flags;
            status = aspace.Query(base + i * PAGE_SIZE, &paddr, &mmu_flags);
            EXPECT_EQ(ZX_OK, status, "bad first map\n");
            EXPECT_EQ(phys[i], paddr, "bad first map\n");
            EXPECT_EQ(ARCH_MMU_FLAG_PERM_READ, mmu_flags, "bad first map\n");
        }

        // Attempt to map again, should fail
        status = aspace.Map(base, phys, fbl::count_of(phys), ARCH_MMU_FLAG_PERM_READ, &mapped);
        MMU_EXPECT_EQ(ZX_ERR_ALREADY_EXISTS, status, "double map\n");

        // Attempt to map partially ovelapping, should fail
        status = aspace.Map(base + 2 * PAGE_SIZE, phys, fbl::count_of(phys),
                            ARCH_MMU_FLAG_PERM_READ, &mapped);
        MMU_EXPECT_EQ(ZX_ERR_ALREADY_EXISTS, status, "double map\n");
        status = aspace.Map(base - 2 * PAGE_SIZE, phys, fbl::count_of(phys),
                            ARCH_MMU_FLAG_PERM_READ, &mapped);
        MMU_EXPECT_EQ(ZX_ERR_ALREADY_EXISTS, status, "double map\n");

        // No entries should have been created by the partial failures
        status = aspace.Query(base - 2 * PAGE_SIZE, nullptr, nullptr);
        EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "bad first map\n");
        status = aspace.Query(base - PAGE_SIZE, nullptr, nullptr);
        EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "bad first map\n");
        status = aspace.Query(base + 3 * PAGE_SIZE, nullptr, nullptr);
        EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "bad first map\n");
        status = aspace.Query(base + 4 * PAGE_SIZE, nullptr, nullptr);
        EXPECT_EQ(ZX_ERR_NOT_FOUND, status, "bad first map\n");

        status = aspace.Destroy();
        EXPECT_EQ(ZX_OK, status, "failed to destroy aspace\n");
    }

    pmm_free(&phys_list);

    END_TEST;
}

// Use the function name as the test name
#define VM_UNITTEST(fname) UNITTEST(#fname, fname)

UNITTEST_START_TESTCASE(vm_tests)
VM_UNITTEST(pmm_smoke_test)
// runs the system out of memory, uncomment for debugging
//VM_UNITTEST(pmm_large_alloc_test)
//VM_UNITTEST(pmm_oversized_alloc_test)
VM_UNITTEST(pmm_alloc_contiguous_one_test)
VM_UNITTEST(vmm_alloc_smoke_test)
VM_UNITTEST(vmm_alloc_contiguous_smoke_test)
VM_UNITTEST(multiple_regions_test)
VM_UNITTEST(vmm_alloc_zero_size_fails)
VM_UNITTEST(vmm_alloc_bad_specific_pointer_fails)
VM_UNITTEST(vmm_alloc_contiguous_missing_flag_commit_fails)
VM_UNITTEST(vmm_alloc_contiguous_zero_size_fails)
VM_UNITTEST(vmaspace_create_smoke_test)
VM_UNITTEST(vmaspace_alloc_smoke_test)
VM_UNITTEST(vmo_create_test)
VM_UNITTEST(vmo_pin_test)
VM_UNITTEST(vmo_multiple_pin_test)
VM_UNITTEST(vmo_commit_test)
VM_UNITTEST(vmo_odd_size_commit_test)
VM_UNITTEST(vmo_create_physical_test)
VM_UNITTEST(vmo_create_contiguous_test)
VM_UNITTEST(vmo_contiguous_decommit_test)
VM_UNITTEST(vmo_precommitted_map_test)
VM_UNITTEST(vmo_demand_paged_map_test)
VM_UNITTEST(vmo_dropped_ref_test)
VM_UNITTEST(vmo_remap_test)
VM_UNITTEST(vmo_double_remap_test)
VM_UNITTEST(vmo_read_write_smoke_test)
VM_UNITTEST(vmo_cache_test)
VM_UNITTEST(vmo_lookup_test)
VM_UNITTEST(vmo_lookup_missing_page_index_test)
VM_UNITTEST(vmo_zero_scan_test)
#if WITH_USER_PAGER
VM_UNITTEST(vmo_zero_fork_queue_test)
VM_UNITTEST(vmo_detach_closes_source_test)
VM_UNITTEST(vmo_lookup_missing_pager_page_test)
VM_UNITTEST(vmo_lookup_marks_accessed_test)
VM_UNITTEST(vmo_pager_clone_zero_fork_test)
VM_UNITTEST(vmo_dirty_pages_test)
VM_UNITTEST(vmo_dirty_pages_writeback_test)
VM_UNITTEST(vmo_dirty_pages_with_hints_test)
VM_UNITTEST(vmo_dirty_queue_placement_test)
VM_UNITTEST(vmo_pinning_backlink_test)
VM_UNITTEST(vmo_pinning_dirty_state_test)
VM_UNITTEST(vmo_pinning_writeback_and_anonymous_test)
VM_UNITTEST(vmo_pin_for_write_test)
VM_UNITTEST(page_queues_dirty_count_test)
VM_UNITTEST(page_request_failed_before_wait_test)
#endif
VM_UNITTEST(arch_noncontiguous_map)
// Uncomment for debugging
// VM_UNITTEST(dump_all_aspaces)  // Run last
UNITTEST_END_TESTCASE(vm_tests, "vmtests", "Virtual memory tests");
