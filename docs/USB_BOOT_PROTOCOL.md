# USB boot protocol — the firmware ignored it (fixed 2026-11-22)

Status: **fixed in the code, to check on hardware** (smoke item "UEFI boot
menu"). The rule is `main/comm/usb/hid_boot.h`, tested by `test/test_hid_boot.c`
and applied in `main/comm/hid_transport.c`. The diagnosis below is kept as
written on 2026-11-21.

## Symptom

In a UEFI boot menu (systemd-boot; seen on a Dell Latitude 5430 and a ThinkPad
P16 Gen 1, under Arch and NixOS), with the KaSe dongle:

- the arrow keys move the selection;
- **Enter freezes the machine**: the menu stays on screen, nothing boots;
- with the laptop's internal keyboard, or without touching any key (timeout),
  the same entry boots normally.

So the boot entry, the kernel and the display are fine: the freeze needs the
dongle's keystrokes to reach the firmware's own USB keyboard driver.

## Cause in the code

A firmware (BIOS/UEFI) reads a USB keyboard through the HID **boot protocol**:
it sends `SET_PROTOCOL(0)` and then expects the fixed 8-byte boot report
`[modifiers, reserved, key1..key6]`, **without a report ID** (HID 1.11, §4.2
and Appendix B.1).

1. The HID interface is declared as a boot keyboard:
   `TUD_HID_DESCRIPTOR(2, 5, HID_ITF_PROTOCOL_KEYBOARD, …)` —
   `main/comm/usb/usb_hid.c:93` (and the dongle variants at lines 179, 190,
   202). The firmware therefore switches it to the boot protocol.
2. TinyUSB accepts `SET_PROTOCOL` and stores the mode
   (`managed_components/espressif__tinyusb/src/class/hid/hid_device.c:367-372`),
   readable with `tud_hid_get_protocol()`.
3. **Nothing reads it.** `main/comm/hid_transport.c` always sends
   `tud_hid_keyboard_report(REPORT_ID_KEYBOARD, …)` (lines 102 and 155) and
   `tud_hid_mouse_report(REPORT_ID_MOUSE, …)` (lines 104 and 167), whatever the
   protocol. TinyUSB prepends the report ID whenever it is non-zero
   (`hid_device.c:123-126`).
4. The report descriptor is a composite with report IDs
   (`usb_hid.c:75-78`: keyboard ID 1, mouse ID 2) on that same boot interface.

What the firmware receives in boot mode, as a result:

| Byte read by the firmware | Boot report expects | Dongle sends |
|---|---|---|
| 0 | modifiers | report ID `1` → read as **Left Ctrl held** |
| 1 | reserved | the real modifiers |
| 2..7 | key1..key6 | reserved `0`, then key1..key5 |
| 8 | — (8-byte report) | key6: **a 9th byte** |

Mouse reports (ID `2`, read as Left Shift + garbage keycodes) go out on the
same endpoint. Every keystroke is malformed: Ctrl always held, keys shifted by
one byte, and a 9-byte packet where the driver allocated 8. Which of these
makes this particular firmware hang on Enter is not proven; that the device
breaks the boot protocol is certain.

Under Linux nothing shows: the kernel's `usbhid` sets the report protocol
(`SET_PROTOCOL(1)`) and parses the report descriptor, report IDs included.

## Fix (applied as proposed, through the pure `hid_boot.h`)

In `main/comm/hid_transport.c`:

```c
/* Boot protocol (BIOS/UEFI, SET_PROTOCOL 0): the host expects the bare
 * 8-byte boot keyboard report — no report ID, no mouse. */
static inline bool usb_boot_protocol(void)
{
    return tud_hid_get_protocol() == HID_PROTOCOL_BOOT;
}
static inline uint8_t kb_report_id(void)
{
    return usb_boot_protocol() ? 0 : REPORT_ID_KEYBOARD;
}
```

then:

- keyboard reports: `tud_hid_keyboard_report(kb_report_id(), modifier, kb)` in
  `send_usb_kb_mouse`, `send_usb_keyboard` and at line 155;
- mouse reports: only outside the boot protocol (`&& !usb_boot_protocol()`
  before each `tud_hid_mouse_report`; `send_usb_mouse` returns `true` without
  sending in boot mode). A boot keyboard interface cannot carry a mouse.

Report mode (Linux, Windows, macOS) is unchanged.

The same `hid_transport.c` / `usb_hid.c` pair exists, copied, in
`Conchodytes-firmware/firmware/main/comm/` and
`kesp-keyboard-template/firmware/main/comm/`: same defect, same fix. The wired
keyboard roles (non-dongle descriptor, `usb_hid.c:93`) are affected too.

## Checking the fix

- Host-side test (TDD, `test/`): with the protocol stubbed to boot, a keyboard
  report goes out as 8 bytes with no report ID and no mouse report is sent;
  with the protocol stubbed to report, the bytes are unchanged (ID 1 / ID 2).
- On hardware: flash the dongle, reboot, select an entry in systemd-boot with
  the KaSe, press Enter → it must boot. Also check that a key held in the menu
  does not show as Ctrl+key (e.g. typing in the systemd-boot editor, `e`).
- Then a line in `COMPORTEMENTS.md` (`[test:…]` and a `[smoke:…]` item in
  `docs/HARDWARE_SMOKE_TEST.md` for the boot-menu check).
