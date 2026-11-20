// SPDX-License-Identifier: MIT

// Copyright 2026 Open Trust Group. All rights reserved.
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// Tests that a PagerProxy goes away with its pager and VMO, however the pager, the VMO and the
// port close. A proxy holds a reference to its port, so a test that keeps its own reference to the
// port can tell whether the proxy is gone: only the test's reference is left.

#include <lib/unittest/unittest.h>
#include <zircon/syscalls/port.h>

#include <fbl/ref_ptr.h>
#include <object/dispatcher.h>
#include <object/pager_dispatcher.h>
#include <object/port_dispatcher.h>
#include <vm/page_source.h>
#include <vm/vm_object_paged.h>

namespace {

constexpr uint64_t kKey = 0x317;

struct PagerFixture {
    fbl::RefPtr<PortDispatcher> port;
    fbl::RefPtr<PagerDispatcher> pager;
    fbl::RefPtr<VmObjectPaged> vmo;
};

// Builds a port, a pager and a one-page VMO backed by the pager, as zx_pager_create_vmo does.
bool MakePagerVmo(PagerFixture* f) {
    BEGIN_TEST;

    fbl::RefPtr<Dispatcher> dispatcher;
    zx_rights_t rights;
    ASSERT_EQ(ZX_OK, PortDispatcher::Create(0, &dispatcher, &rights), "creating a port");
    f->port = DownCastDispatcher<PortDispatcher>(&dispatcher);
    ASSERT_EQ(ZX_OK, PagerDispatcher::Create(&dispatcher, &rights), "creating a pager");
    f->pager = DownCastDispatcher<PagerDispatcher>(&dispatcher);

    fbl::RefPtr<PageSource> src;
    ASSERT_EQ(ZX_OK, f->pager->CreateSource(f->port, kKey, 0, &src), "creating a page source");
    ASSERT_EQ(ZX_OK, VmObjectPaged::CreateExternal(fbl::move(src), 0, PAGE_SIZE, &f->vmo),
              "creating a pager-backed vmo");
    // The test's reference and the proxy's.
    EXPECT_EQ(2, f->port->ref_count_debug(), "the proxy holds the port");

    END_TEST;
}

// What closing the last handle to the pager does.
void ClosePager(PagerFixture* f) {
    f->pager->on_zero_handles();
    f->pager.reset();
}

// Checks that nothing but the test holds the port any more, then closes it.
bool ExpectProxyGone(PagerFixture* f) {
    BEGIN_TEST;
    EXPECT_EQ(1, f->port->ref_count_debug(), "the proxy is gone and has let go of the port");
    f->port->on_zero_handles();
    f->port.reset();
    END_TEST;
}

// Detaching queues the COMPLETE packet; the pager then closes without reading it.
bool detach_then_close_pager_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    f.vmo->DetachSource();
    ClosePager(&f);
    f.vmo.reset();
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// Destroying the VMO queues the COMPLETE packet; the pager then closes without reading it.
bool destroy_then_close_pager_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    f.vmo.reset();
    ClosePager(&f);
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// The pager reads the COMPLETE packet before it closes, which frees the proxy through
// PagerProxy::Free.
bool read_complete_then_close_pager_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    f.vmo.reset();
    zx_port_packet_t packet;
    ASSERT_EQ(ZX_OK, f.port->Dequeue(0, &packet), "reading the complete packet");
    EXPECT_EQ(kKey, packet.key, "");
    EXPECT_EQ(ZX_PAGER_VMO_COMPLETE, packet.page_request.command, "");
    ClosePager(&f);
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// The pager closes first, which closes the source and queues the COMPLETE packet, while the VMO is
// still alive.
bool close_pager_first_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    ClosePager(&f);
    f.vmo.reset();
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// The port closes while the COMPLETE packet is still queued on it. The port frees the packet, which
// hands it back to the proxy as a read would, outside the port's lock.
bool close_port_with_complete_queued_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    f.vmo.reset();
    f.port->on_zero_handles();
    EXPECT_EQ(1, f.port->ref_count_debug(), "freeing the packet let the proxy go");
    ClosePager(&f);
    f.port.reset();
    END_TEST;
}

}  // namespace

UNITTEST_START_TESTCASE(pager_proxy_tests)
UNITTEST("detach_then_close_pager", detach_then_close_pager_test)
UNITTEST("destroy_then_close_pager", destroy_then_close_pager_test)
UNITTEST("read_complete_then_close_pager", read_complete_then_close_pager_test)
UNITTEST("close_pager_first", close_pager_first_test)
UNITTEST("close_port_with_complete_queued", close_port_with_complete_queued_test)
UNITTEST_END_TESTCASE(pager_proxy_tests, "pager_proxy", "PagerProxy lifetime tests");
