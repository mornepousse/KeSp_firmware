#pragma once
/* BLE pairing policy — pure, tested on host (test/test_ble_policy.c).
 *
 * A pairing request (ESP_GAP_BLE_SEC_REQ_EVT) is accepted only when the user
 * asked for it (pairing mode), or when the active slot has no host yet (first
 * use). Before 2026-12-18 it was accepted at any time: anyone in range could
 * bond with a keyboard that already had its host (security scan, F12). A
 * bonded host reconnecting encrypts with its stored key and never asks. */
#include <stdbool.h>

static inline bool ble_pair_request_ok(bool pairing_mode, bool active_slot_bonded)
{
    return pairing_mode || !active_slot_bonded;
}
