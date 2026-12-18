/* BLE pairing policy (security scan 2026-12-18, F12): a pairing request was
 * accepted at any time, so anyone in radio range could bond with a keyboard
 * that already had its host and then type into it. */
#include "test_framework.h"
#include "../main/comm/ble/ble_policy.h"

static void test_pairing_request_accepted_only_when_asked(void)
{
    TEST_ASSERT(ble_pair_request_ok(true, true), "pairing mode: accepted, even over a bond");
    TEST_ASSERT(ble_pair_request_ok(true, false), "pairing mode on an empty slot: accepted");
    TEST_ASSERT(ble_pair_request_ok(false, false), "empty slot (first use): accepted");
    TEST_ASSERT(!ble_pair_request_ok(false, true), "bonded slot outside pairing mode: refused");
}

void test_ble_policy(void)
{
    TEST_SUITE("BLE pairing policy");
    test_pairing_request_accepted_only_when_asked();
}
