/* Link quality a half reports to the dongle in its STATUS frames: retransmissions
 * per frame sent, as the percentage rf_signal_q255() reads. 100 % = every frame
 * needed RF_LINK_Q_RETRIES_FULL retries or more (ARC itself goes up to 15).
 *
 * Pure, tested on host (test/test_rf_link_q.c). */
#pragma once
#include <stdint.h>

#define RF_LINK_Q_RETRIES_FULL 3u

typedef struct {
    uint32_t tx;
    uint32_t retries;
    uint8_t  last_pct;
} rf_link_q_t;

/* observe_tx: the chip's OBSERVE_TX after the frame, ARC_CNT in bits 3:0. */
static inline void rf_link_q_note(rf_link_q_t *q, uint8_t observe_tx)
{
    q->tx++;
    q->retries += observe_tx & 0x0Fu;
}

/* The percentage since the last take. With nothing sent since (a half at rest),
 * the last measure stands: no traffic says nothing about the link. */
static inline uint8_t rf_link_q_take(rf_link_q_t *q)
{
    if (q->tx) {
        uint32_t pct = (uint32_t)(((uint64_t)q->retries * 100u) / ((uint64_t)q->tx * RF_LINK_Q_RETRIES_FULL));
        q->last_pct = (uint8_t)(pct > 100u ? 100u : pct);
        q->tx = 0;
        q->retries = 0;
    }
    return q->last_pct;
}
