/* HID sender retry (reliability review 2026-12-28): the dedup counts a report
 * as sent when it is QUEUED, and the sender used to ignore a refused USB send
 * (endpoint busy > 2.5 ms, tx lock, host suspended). A refused "all released"
 * report was simply gone: the host kept the key down and autorepeated it. A
 * refused report must stay pending and be retried until the transport takes
 * it, or until a newer report (absolute state) supersedes it. */
#include "test_framework.h"
#include "../main/input/hid_tx_retry.h"

static void test_refused_report_stays_pending_with_a_finite_wait(void)
{
    hid_tx_retry_t r = {0};
    TEST_ASSERT_EQ(hid_tx_retry_wait_ms(&r), HID_TX_RETRY_IDLE, "nothing pending: wait for the queue forever");
    hid_tx_retry_result(&r, false);
    TEST_ASSERT(r.pending, "refused: still pending");
    TEST_ASSERT(hid_tx_retry_wait_ms(&r) <= 10u, "first retries come fast");
    for (int i = 0; i < 1000; i++) hid_tx_retry_result(&r, false);
    TEST_ASSERT(r.pending, "a host away for a long time: still pending, never dropped");
    TEST_ASSERT(hid_tx_retry_wait_ms(&r) != HID_TX_RETRY_IDLE, "never gives up while pending");
    TEST_ASSERT(hid_tx_retry_wait_ms(&r) <= 100u, "backs off, but a release still goes within 100 ms of the host returning");
    hid_tx_retry_result(&r, true);
    TEST_ASSERT(!r.pending, "accepted: nothing pending");
    TEST_ASSERT_EQ(hid_tx_retry_wait_ms(&r), HID_TX_RETRY_IDLE, "accepted: back to waiting for the queue");
}

static void test_newer_report_supersedes_the_pending_one(void)
{
    hid_tx_retry_t r = {0};
    hid_tx_retry_result(&r, false);
    hid_tx_retry_result(&r, false);
    hid_tx_retry_superseded(&r);
    TEST_ASSERT(!r.pending, "a newer report replaces the pending one (reports are absolute state)");
    hid_tx_retry_result(&r, false);
    TEST_ASSERT(hid_tx_retry_wait_ms(&r) <= 10u, "the backoff restarts for the new report");
}

void test_hid_tx_retry(void)
{
    TEST_SUITE("HID sender retry");
    test_refused_report_stays_pending_with_a_finite_wait();
    test_newer_report_supersedes_the_pending_one();
}
