// Copyright 2016 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <stdatomic.h>
#include <stdio.h>
#include <threads.h>
#include <time.h>

#include <zircon/syscalls.h>
#include <zircon/syscalls/object.h>
#include <zircon/threads.h>
#include <unittest/unittest.h>

// This example tests transferring channel handles through channels. To do so, it:
//   Creates two channels, A and B, with handles A0-A1 and B0-B1, respectively
//   Sends message "1" into A0
//   Sends A1 to B0
//   Sends message "2" into A0
//   Reads H from B1 (should receive A1 again, possibly with a new value)
//   Sends "3" into A0
//   Reads from H until empty. Should read "1", "2", "3" in that order.
bool handle_transfer_test(void) {
    BEGIN_TEST;
    zx_handle_t A[2];
    zx_status_t status = zx_channel_create(0, A, A + 1);
    char msg[512];
    snprintf(msg, sizeof(msg), "failed to create channel A: %d\n", status);
    EXPECT_EQ(status, 0, msg);

    zx_handle_t B[2];
    status = zx_channel_create(0, B, B + 1);
    snprintf(msg, sizeof(msg), "failed to create channel B: %d\n", status);
    EXPECT_EQ(status, 0, msg);

    status = zx_channel_write(A[0], 0u, "1", 1u, NULL, 0u);
    snprintf(msg, sizeof(msg), "failed to write message \"1\" into A0: %u\n", status);
    EXPECT_EQ(status, ZX_OK, msg);

    status = zx_channel_write(B[0], 0u, NULL, 0u, &A[1], 1u);
    snprintf(msg, sizeof(msg), "failed to write message with handle A[1]: %u\n", status);
    EXPECT_EQ(status, ZX_OK, msg);

    A[1] = ZX_HANDLE_INVALID;
    status = zx_channel_write(A[0], 0u, "2", 1u, NULL, 0u);
    snprintf(msg, sizeof(msg), "failed to write message \"2\" into A0: %u\n", status);
    EXPECT_EQ(status, ZX_OK, msg);

    zx_handle_t H;
    uint32_t num_bytes = 0u;
    uint32_t num_handles = 1u;
    status = zx_channel_read(B[1], 0u, NULL, &H, 0, num_handles, &num_bytes, &num_handles);
    snprintf(msg, sizeof(msg), "failed to read message from B1: %u\n", status);
    EXPECT_EQ(status, ZX_OK, msg);

    snprintf(msg, sizeof(msg), "failed to read actual handle value from B1\n");
    EXPECT_FALSE((num_handles != 1u || H == ZX_HANDLE_INVALID), msg);

    status = zx_channel_write(A[0], 0u, "3", 1u, NULL, 0u);
    snprintf(msg, sizeof(msg), "failed to write message \"3\" into A0: %u\n", status);
    EXPECT_EQ(status, ZX_OK, msg);

    for (int i = 0; i < 3; ++i) {
        char buf[1];
        num_bytes = 1u;
        num_handles = 0u;
        status = zx_channel_read(H, 0u, buf, NULL, num_bytes, 0, &num_bytes, &num_handles);
        snprintf(msg, sizeof(msg), "failed to read message from H: %u\n", status);
        EXPECT_EQ(status, ZX_OK, msg);
        unittest_printf("read message: %c\n", buf[0]);
    }

    zx_handle_close(A[0]);
    zx_handle_close(B[0]);
    zx_handle_close(B[1]);
    zx_handle_close(H);
    END_TEST;
}

// Set while wait_thread waits on its channel; see wait_thread_blocked.
static atomic_int in_wait;

static int wait_thread(void* arg) {
    zx_handle_t channel = *(zx_handle_t*)arg;
    atomic_store(&in_wait, 1);
    zx_status_t status = zx_object_wait_one(channel, ZX_CHANNEL_PEER_CLOSED, ZX_TIME_INFINITE, NULL);
    atomic_store(&in_wait, 0);
    return status;
}

// Wait, possibly forever, until |thread| is blocked while |in_wait| is set. This tree reports any
// blocked thread as ZX_THREAD_STATE_BLOCKED, so the flag is what ties the state to the wait; a
// thread caught blocked on something else just before it is shows up as a late wait below.
static bool wait_thread_blocked(zx_handle_t thread) {
    while (true) {
        if (atomic_load(&in_wait)) {
            zx_info_thread_t info;
            ASSERT_EQ(zx_object_get_info(thread, ZX_INFO_THREAD, &info, sizeof(info), NULL, NULL),
                      ZX_OK, "");
            if (info.state == ZX_THREAD_STATE_BLOCKED)
                break;
        }
        zx_nanosleep(zx_deadline_after(ZX_MSEC(1)));
    }
    return true;
}

// This tests canceling a wait when a handle is transferred.
//   There are two channels: A0-A1 and B0-B1.
//   A thread waits on A0.
//   main() sends A0 through B1 to B0, then reads it back from B0, which should cancel the wait.
// See [ZX-103].
// The thread used to send A0 while main() waited, 10 ms after it started, and main() gave it a
// second; on a busy host either guess could be wrong. Upstream later turned the test around as
// here, and waits until the thread is blocked before it sends A0. If the thread still reaches the
// wait late, it waits on a handle that is gone (ZX_ERR_BAD_HANDLE) or back with main() (woken by
// closing A1, ZX_OK); then the round is repeated, a bounded number of times so that a wait the
// transfer never cancels still fails the test.
bool handle_transfer_cancel_wait_test(void) {
    BEGIN_TEST;

    int result = ZX_ERR_INTERNAL;
    for (int round = 0; round < 100; ++round) {
        zx_handle_t A[2];
        zx_handle_t B[2];
        ASSERT_EQ(zx_channel_create(0, &A[0], &A[1]), ZX_OK, "failed to create channel A");
        ASSERT_EQ(zx_channel_create(0, &B[0], &B[1]), ZX_OK, "failed to create channel B");

        atomic_store(&in_wait, 0);
        zx_handle_t waited = A[0];
        thrd_t thr;
        ASSERT_EQ(thrd_create_with_name(&thr, wait_thread, &waited, "wait thread"), thrd_success,
                  "failed to create wait thread");
        ASSERT_TRUE(wait_thread_blocked(thrd_get_zx_handle(thr)), "");

        // Send A0 through B1 to B0, then read it back, thus canceling the wait on A0.
        ASSERT_EQ(zx_channel_write(B[1], 0, NULL, 0u, &A[0], 1), ZX_OK,
                  "failed to write message with handle A0 to B1");
        uint32_t num_handles = 0;
        ASSERT_EQ(zx_channel_read(B[0], 0, NULL, &A[0], 0, 1, NULL, &num_handles), ZX_OK,
                  "failed to read message handle A0 from B0");
        ASSERT_EQ(num_handles, 1u, "");

        // Wake a wait that started only after the read.
        zx_handle_close(A[1]);
        ASSERT_EQ(thrd_join(thr, &result), thrd_success, "failed to join wait thread");
        zx_handle_close(A[0]);
        zx_handle_close(B[0]);
        zx_handle_close(B[1]);
        if (result == ZX_ERR_BAD_HANDLE || result == ZX_OK) {
            unittest_printf("wait thread was late (%d), trying again\n", result);
            continue;
        }
        break;
    }
    EXPECT_EQ(result, ZX_ERR_CANCELED, "failed to cancel wait when handle transferred");

    END_TEST;
}

BEGIN_TEST_CASE(handle_transfer_tests)
RUN_TEST(handle_transfer_test)
RUN_TEST(handle_transfer_cancel_wait_test)
END_TEST_CASE(handle_transfer_tests)

#ifndef BUILD_COMBINED_TESTS
int main(int argc, char** argv) {
    return unittest_run_all_tests(argc, argv) ? 0 : -1;
}
#endif
