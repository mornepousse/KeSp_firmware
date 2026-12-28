#pragma once
/* HID sender retry — pure, tested on host (test/test_hid_tx_retry.c).
 *
 * The dedup (hid_dedup.h) counts a report as sent once it is QUEUED, so the
 * sender owns delivery: a report the transport refuses (endpoint busy, tx
 * lock timeout, host suspended) stays pending and is retried, fast at first
 * then every 100 ms, until it is accepted or a newer report supersedes it.
 * Never dropped: a dropped "all released" report left the key down on the
 * host, autorepeating (reliability review 2026-12-28). */
#include <stdbool.h>
#include <stdint.h>

#define HID_TX_RETRY_IDLE        UINT32_MAX   /* nothing pending: block on the queue */
#define HID_TX_RETRY_FAST_MS     10u
#define HID_TX_RETRY_SLOW_MS     100u
#define HID_TX_RETRY_FAST_TRIES  20u          /* ~200 ms of fast retries, then slow */

typedef struct {
    bool     pending;
    uint16_t attempts;
} hid_tx_retry_t;

static inline void hid_tx_retry_result(hid_tx_retry_t *r, bool ok)
{
    if (ok) { r->pending = false; r->attempts = 0; return; }
    r->pending = true;
    if (r->attempts < UINT16_MAX) r->attempts++;
}

static inline void hid_tx_retry_superseded(hid_tx_retry_t *r)
{
    r->pending = false;
    r->attempts = 0;
}

static inline uint32_t hid_tx_retry_wait_ms(const hid_tx_retry_t *r)
{
    if (!r->pending) return HID_TX_RETRY_IDLE;
    return r->attempts <= HID_TX_RETRY_FAST_TRIES ? HID_TX_RETRY_FAST_MS : HID_TX_RETRY_SLOW_MS;
}
