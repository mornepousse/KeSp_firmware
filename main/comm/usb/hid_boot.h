/* What a keyboard report looks like under each HID protocol.
 *
 * The HID interface is declared a boot keyboard (usb_hid.c), so a BIOS/UEFI
 * switches it to the boot protocol (SET_PROTOCOL 0) and reads the bare 8-byte
 * report [modifiers, reserved, key1..key6], with NO report ID (HID 1.11 §4.2,
 * App. B.1). An ID in front was read as Left Ctrl held, every key one byte off,
 * and Enter froze systemd-boot (docs/USB_BOOT_PROTOCOL.md). A boot keyboard
 * cannot carry the mouse either. Report mode (any OS) is unchanged.
 *
 * Values of TinyUSB's HID_PROTOCOL_BOOT/REPORT, checked in hid_transport.c.
 * Pure, tested on host (test/test_hid_boot.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define HID_BOOT_PROTOCOL   0u
#define HID_REPORT_PROTOCOL 1u

static inline uint8_t hid_kb_report_id(uint8_t protocol, uint8_t report_id)
{
    return protocol == HID_BOOT_PROTOCOL ? 0u : report_id;
}

static inline bool hid_mouse_report_allowed(uint8_t protocol)
{
    return protocol != HID_BOOT_PROTOCOL;
}
