/* The dongle keeps one link record per half (rf_half_seen.h): RF_STATUS could
 * only report the shared keyboard slot, so the right half looked absent. */
#include "test_framework.h"
#include "../main/comm/rf/rf_half_seen.h"
#include <string.h>

static void test_rf_half_seen_jamais_vue(void)
{
    rf_half_seen_t h;
    memset(&h, 0, sizeof(h));
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 12345), RF_HALF_AGE_NEVER, "never seen, not age 12345");
    TEST_ASSERT_EQ(h.frames, 0, "no frame counted");
}

static void test_rf_half_seen_age_et_compte(void)
{
    rf_half_seen_t h;
    memset(&h, 0, sizeof(h));
    rf_half_seen_note(&h, 1000);
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 1000), 0, "seen just now");
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 1250), 250, "age since the frame");
    rf_half_seen_note(&h, 2000);
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 2100), 100, "a new frame restarts the age");
    TEST_ASSERT_EQ(h.frames, 2, "frames counted");
}

/* A half seen at t=0 is seen, whatever the clock said. */
static void test_rf_half_seen_a_zero(void)
{
    rf_half_seen_t h;
    memset(&h, 0, sizeof(h));
    rf_half_seen_note(&h, 0);
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 7), 7, "seen at t=0 is not never");
}

static void test_rf_half_seen_debordement(void)
{
    rf_half_seen_t h;
    memset(&h, 0, sizeof(h));
    rf_half_seen_note(&h, 0xFFFFFFF0u);
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&h, 0x10u), 0x20u, "age across the ms wrap");
}

/* The two halves do not share anything. */
static void test_rf_half_seen_independantes(void)
{
    rf_half_seen_t g, d;
    memset(&g, 0, sizeof(g));
    memset(&d, 0, sizeof(d));
    rf_half_seen_note(&g, 1000);
    TEST_ASSERT_EQ(rf_half_seen_age_ms(&d, 1000), RF_HALF_AGE_NEVER, "left's frame says nothing of the right");
}

static void test_rf_half_seen_link_q(void)
{
    rf_half_seen_t h;
    memset(&h, 0, sizeof(h));
    rf_half_seen_note(&h, 1000);
    TEST_ASSERT_EQ(rf_half_seen_link_q(&h), RF_HALF_LINK_Q_UNKNOWN, "a MATRIX frame alone: unknown, not perfect");
    rf_half_seen_note_link_q(&h, 0);
    TEST_ASSERT_EQ(rf_half_seen_link_q(&h), 0, "a reported 0 is a real 0");
    rf_half_seen_note_link_q(&h, 33);
    TEST_ASSERT_EQ(rf_half_seen_link_q(&h), 33, "last reported value");
}

void test_rf_half_seen(void)
{
    TEST_SUITE("Per-half link record (dongle)");
    test_rf_half_seen_jamais_vue();
    test_rf_half_seen_age_et_compte();
    test_rf_half_seen_a_zero();
    test_rf_half_seen_debordement();
    test_rf_half_seen_independantes();
    test_rf_half_seen_link_q();
}
