/* STATUS.link_q was hard-coded to 0: the dongle's "signal" read a perfect link
 * whatever the retransmissions. */
#include "test_framework.h"
#include "../main/comm/rf/rf_link_q.h"
#include <string.h>

static void test_rf_link_q_valeurs(void)
{
    rf_link_q_t q;
    memset(&q, 0, sizeof(q));
    TEST_ASSERT_EQ(rf_link_q_take(&q), 0, "nothing measured yet");

    for (int i = 0; i < 10; i++) rf_link_q_note(&q, 0x00);
    TEST_ASSERT_EQ(rf_link_q_take(&q), 0, "no retry, 0 %");

    for (int i = 0; i < 10; i++) rf_link_q_note(&q, 0x01);
    TEST_ASSERT_EQ(rf_link_q_take(&q), 33, "one retry per frame, a third of the scale");

    for (int i = 0; i < 10; i++) rf_link_q_note(&q, 0x0F);
    TEST_ASSERT_EQ(rf_link_q_take(&q), 100, "ARC exhausted: clamped at 100");
}

static void test_rf_link_q_plos_ignore(void)
{
    rf_link_q_t q;
    memset(&q, 0, sizeof(q));
    rf_link_q_note(&q, 0xF0);   /* PLOS_CNT only: lost packets, ARC_CNT 0 */
    TEST_ASSERT_EQ(rf_link_q_take(&q), 0, "only ARC_CNT counts");
}

static void test_rf_link_q_repos_garde_la_mesure(void)
{
    rf_link_q_t q;
    memset(&q, 0, sizeof(q));
    rf_link_q_note(&q, 0x03);
    TEST_ASSERT_EQ(rf_link_q_take(&q), 100, "measured");
    TEST_ASSERT_EQ(rf_link_q_take(&q), 100, "nothing sent since: the last measure stands");
    rf_link_q_note(&q, 0x00);
    TEST_ASSERT_EQ(rf_link_q_take(&q), 0, "a new frame: a new measure, the old counts gone");
}

void test_rf_link_q(void)
{
    TEST_SUITE("Link quality reported in STATUS");
    test_rf_link_q_valeurs();
    test_rf_link_q_plos_ignore();
    test_rf_link_q_repos_garde_la_mesure();
}
