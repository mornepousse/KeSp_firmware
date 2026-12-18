/* A BIOS/UEFI reads the keyboard through the HID boot protocol (SET_PROTOCOL 0):
 * the bare 8-byte report, no report ID, no mouse (HID 1.11 §4.2, App. B.1).
 * The firmware always sent report ID 1, which the boot driver read as Left Ctrl
 * held, every key shifted by one byte: Enter froze systemd-boot with the dongle
 * (docs/USB_BOOT_PROTOCOL.md). */
#include "test_framework.h"
#include "../main/comm/usb/hid_boot.h"

static void test_hid_boot_rapport_sans_id(void)
{
    TEST_ASSERT_EQ(hid_kb_report_id(HID_BOOT_PROTOCOL, 1), 0, "boot: no report ID before the 8 bytes");
    TEST_ASSERT(!hid_mouse_report_allowed(HID_BOOT_PROTOCOL), "boot: no mouse report on a boot keyboard");
}

static void test_hid_report_inchange(void)
{
    TEST_ASSERT_EQ(hid_kb_report_id(HID_REPORT_PROTOCOL, 1), 1, "report mode: keyboard keeps ID 1");
    TEST_ASSERT(hid_mouse_report_allowed(HID_REPORT_PROTOCOL), "report mode: mouse allowed");
}

void test_hid_boot(void)
{
    TEST_SUITE("HID boot protocol (BIOS/UEFI)");
    test_hid_boot_rapport_sans_id();
    test_hid_report_inchange();
}
