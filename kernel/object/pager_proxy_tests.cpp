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
    // A test that stops early still has to close what it opened, or the dispatchers' destructors
    // assert that their last handle was closed.
    ~PagerFixture() {
        vmo.reset();
        if (pager) {
            pager->on_zero_handles();
            pager.reset();
        }
        if (port) {
            if (!port_closed) {
                port->on_zero_handles();
            }
            port.reset();
        }
    }

    fbl::RefPtr<PortDispatcher> port;
    bool port_closed = false;
    fbl::RefPtr<PagerDispatcher> pager;
    fbl::RefPtr<VmObjectPaged> vmo;
};

// Builds a port, a pager and a VMO of |pages| pages backed by the pager, as zx_pager_create_vmo
// does. If |src_out| is set, it gets a reference to the page source, for a test that raises page
// requests itself.
bool MakePagerVmo(PagerFixture* f, size_t pages = 1, fbl::RefPtr<PageSource>* src_out = nullptr) {
    BEGIN_TEST;

    fbl::RefPtr<Dispatcher> dispatcher;
    zx_rights_t rights;
    ASSERT_EQ(ZX_OK, PortDispatcher::Create(0, &dispatcher, &rights), "creating a port");
    f->port = DownCastDispatcher<PortDispatcher>(&dispatcher);
    ASSERT_EQ(ZX_OK, PagerDispatcher::Create(&dispatcher, &rights), "creating a pager");
    f->pager = DownCastDispatcher<PagerDispatcher>(&dispatcher);

    fbl::RefPtr<PageSource> src;
    ASSERT_EQ(ZX_OK, f->pager->CreateSource(f->port, kKey, 0, &src), "creating a page source");
    if (src_out) {
        *src_out = src;
    }
    ASSERT_EQ(ZX_OK, VmObjectPaged::CreateExternal(fbl::move(src), 0, pages * PAGE_SIZE, &f->vmo),
              "creating a pager-backed vmo");
    // The test's reference and the proxy's.
    EXPECT_EQ(2, f->port->ref_count_debug(), "the proxy holds the port");

    END_TEST;
}

// What closing the last handle to the port does.
void ClosePort(PagerFixture* f) {
    f->port->on_zero_handles();
    f->port_closed = true;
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
    if (!f->port_closed) {
        ClosePort(f);
    }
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
    ClosePort(&f);
    EXPECT_EQ(1, f.port->ref_count_debug(), "freeing the packet let the proxy go");
    ClosePager(&f);
    f.port.reset();
    END_TEST;
}

// The port closes before anything is queued on it, so it refuses the COMPLETE packet the VMO's
// destruction sends. The proxy takes the packet as delivered rather than waiting for it forever.
bool port_closed_first_test() {
    BEGIN_TEST;
    PagerFixture f;
    ASSERT_TRUE(MakePagerVmo(&f), "");
    ClosePort(&f);
    f.vmo.reset();
    ClosePager(&f);
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// The port closes before a fault sends its read request, so the port refuses the request. The
// proxy gives its packet slot back rather than holding it for a read that cannot come, and the
// COMPLETE packet the VMO's destruction sends is refused and taken as delivered as well.
bool page_request_after_port_closed_test() {
    BEGIN_TEST;
    PagerFixture f;
    fbl::RefPtr<PageSource> src;
    ASSERT_TRUE(MakePagerVmo(&f, 1, &src), "");
    ClosePort(&f);
    {
        PageRequest request;
        VmoDebugInfo vmo_debug_info = {};
        EXPECT_EQ(ZX_ERR_SHOULD_WAIT, src->GetPage(0, &request, vmo_debug_info, nullptr, nullptr),
                  "the read request goes to the pager");
        // Destroying the VMO detaches the source, which fails the request.
        f.vmo.reset();
        src.reset();
    }
    ClosePager(&f);
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

// The port closes with one read request queued on it and another waiting behind it. Freeing the
// first sends the second, which the closing port refuses; the proxy gives the slot back and the
// close does not take the port's lock a second time.
bool port_closed_with_requests_queued_test() {
    BEGIN_TEST;
    PagerFixture f;
    fbl::RefPtr<PageSource> src;
    ASSERT_TRUE(MakePagerVmo(&f, 2, &src), "");
    {
        PageRequest first;
        PageRequest second;
        VmoDebugInfo vmo_debug_info = {};
        EXPECT_EQ(ZX_ERR_SHOULD_WAIT, src->GetPage(0, &first, vmo_debug_info, nullptr, nullptr),
                  "the first read request is queued");
        EXPECT_EQ(ZX_ERR_SHOULD_WAIT,
                  src->GetPage(PAGE_SIZE, &second, vmo_debug_info, nullptr, nullptr),
                  "the second read request waits behind it");
        ClosePort(&f);
        f.vmo.reset();
        src.reset();
    }
    ClosePager(&f);
    ASSERT_TRUE(ExpectProxyGone(&f), "");
    END_TEST;
}

}  // namespace

UNITTEST_START_TESTCASE(pager_proxy_tests)
UNITTEST("detach_then_close_pager", detach_then_close_pager_test)
UNITTEST("destroy_then_close_pager", destroy_then_close_pager_test)
UNITTEST("read_complete_then_close_pager", read_complete_then_close_pager_test)
UNITTEST("close_pager_first", close_pager_first_test)
UNITTEST("close_port_with_complete_queued", close_port_with_complete_queued_test)
UNITTEST("port_closed_first", port_closed_first_test)
UNITTEST("page_request_after_port_closed", page_request_after_port_closed_test)
UNITTEST("port_closed_with_requests_queued", port_closed_with_requests_queued_test)
UNITTEST_END_TESTCASE(pager_proxy_tests, "pager_proxy", "PagerProxy lifetime tests");
