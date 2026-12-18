/* Per-half link record at the dongle.
 *
 * Both Niphargus halves share the keyboard slot (same address, same pipe), so
 * the slot's own age and counters cannot tell them apart; RF_STATUS's historic
 * "left/right" fields are in fact the keyboard and mouse SLOTS. MATRIX and
 * STATUS frames carry the half's identity: this is what is kept from them.
 *
 * Written by rf_rx_task, read by the CDC task: aligned u32 fields, diagnostic
 * values. Pure, tested on host (test/test_rf_half_seen.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define RF_HALF_AGE_NEVER 0xFFFFFFFFu

typedef struct {
    uint32_t last_ms;
    uint32_t frames;
    bool     seen;
    uint8_t  link_q;    /* last percentage it reported in a STATUS (rf_link_q.h) */
    bool     has_link_q;
} rf_half_seen_t;

#define RF_HALF_LINK_Q_UNKNOWN 0xFFu

static inline void rf_half_seen_note(rf_half_seen_t *h, uint32_t now_ms)
{
    h->last_ms = now_ms;
    h->frames++;
    h->seen = true;
}

static inline void rf_half_seen_note_link_q(rf_half_seen_t *h, uint8_t link_q)
{
    h->link_q = link_q;
    h->has_link_q = true;
}

/* MATRIX frames carry no quality: until a first STATUS, it is unknown, not 0 %. */
static inline uint8_t rf_half_seen_link_q(const rf_half_seen_t *h)
{
    return h->has_link_q ? h->link_q : RF_HALF_LINK_Q_UNKNOWN;
}

/* Unsigned arithmetic: the ms counter wraps at ~49 days. */
static inline uint32_t rf_half_seen_age_ms(const rf_half_seen_t *h, uint32_t now_ms)
{
    if (!h->seen) return RF_HALF_AGE_NEVER;
    uint32_t age = (uint32_t)(now_ms - h->last_ms);
    return age == RF_HALF_AGE_NEVER ? RF_HALF_AGE_NEVER - 1u : age;
}
