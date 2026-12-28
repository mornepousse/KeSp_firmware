/* HID report queue and sender task */
#include "hid_report.h"
#include "hid_transport.h"
#include "keyboard_task.h"
#include "matrix_scan.h"
#include "key_definitions.h"
#include "key_processor.h"   /* key_processor_report_mods() — mods carried outside keycodes[] (M7) */
#include "hid_dedup.h"       /* commit-only-on-success (audit F1) */
#include "hid_tx_retry.h"    /* a refused report is retried, never dropped */
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <string.h>

#if CONFIG_KASE_KBD_WIRELESS
#include "kbd_relay_tx.h"
#include "usb_presence.h"   /* kbd_active_route() — USB-first auto-switch */
#endif

static const char *TAG = "HID_REPORT";

/* ── Message types ───────────────────────────────────────────────── */

typedef enum { HID_MSG_KEYBOARD = 1, HID_MSG_MOUSE = 2, HID_MSG_KB_MOUSE = 3 } hid_msg_type_t;

typedef struct {
    hid_msg_type_t type;
    TickType_t enqueue_tick;
    union {
        struct { uint8_t keycodes[6]; uint8_t modifier; } keyboard;
        struct { uint8_t buttons; int8_t x, y, wheel; } mouse;
        struct { uint8_t keycodes[6]; uint8_t modifier; uint8_t buttons; int8_t x, y, wheel; } kb_mouse;
    } payload;
} hid_msg_t;

/* ── State ───────────────────────────────────────────────────────── */

static QueueHandle_t hid_queue = NULL;
static SemaphoreHandle_t hid_report_mutex = NULL;
static TaskHandle_t hid_sender_task_handle = NULL;
static uint8_t current_modifiers = 0;

extern uint8_t usb_bl_state;

/* ── Modifier extraction ─────────────────────────────────────────── */

static void extract_modifiers(uint8_t *kc, uint8_t *modifier)
{
    *modifier = 0;
    for (int i = 0; i < 6; i++) {
        if (kc[i] >= HID_KEY_CONTROL_LEFT && kc[i] <= HID_KEY_GUI_RIGHT) {
            *modifier |= (1 << (kc[i] - HID_KEY_CONTROL_LEFT));
            kc[i] = 0;
        }
    }
}

/* ── Sender task ─────────────────────────────────────────────────── */

static void hid_sender_task(void *pvParameters)
{
    (void)pvParameters;
    hid_msg_t msg;
    /* A report the transport refused stays pending and is retried until it
     * is accepted or a newer one supersedes it (hid_tx_retry.h). */
    hid_tx_retry_t retry = {0};
    uint8_t p_kb[6] = {0}, p_mod = 0, p_buttons = 0;
    int8_t p_x = 0, p_y = 0, p_wheel = 0;
    for (;;) {
        uint32_t wait_ms = hid_tx_retry_wait_ms(&retry);
        TickType_t wait = (wait_ms == HID_TX_RETRY_IDLE) ? portMAX_DELAY
                                                         : pdMS_TO_TICKS(wait_ms);
        if (wait == 0) wait = 1;
        bool got = (xQueueReceive(hid_queue, &msg, wait) == pdTRUE);
        if (!got && !retry.pending) continue;
        if (xSemaphoreTake(hid_report_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            if (got) xQueueSendToFront(hid_queue, &msg, 0);   /* not lost: next round */
            continue;
        }

        uint8_t kb_buf[6] = {0};
        uint8_t kb_mod = 0;
        uint8_t m_buttons = 0;
        int8_t m_x = 0, m_y = 0, m_wheel = 0;

        if (!got) {   /* retry the pending report as it was built */
            memcpy(kb_buf, p_kb, sizeof(kb_buf));
            kb_mod = p_mod; m_buttons = p_buttons; m_x = p_x; m_y = p_y; m_wheel = p_wheel;
        } else {
            hid_tx_retry_superseded(&retry);   /* a newer report: absolute state */
            switch (msg.type) {
            case HID_MSG_KEYBOARD:
                memcpy(kb_buf, msg.payload.keyboard.keycodes, sizeof(kb_buf));
                kb_mod = msg.payload.keyboard.modifier;
                /* Try to combine with a pending mouse msg */
                {
                    hid_msg_t next;
                    if (xQueueReceive(hid_queue, &next, 0) == pdTRUE) {
                        if (next.type == HID_MSG_MOUSE) {
                            m_buttons = next.payload.mouse.buttons;
                            m_x = next.payload.mouse.x;
                            m_y = next.payload.mouse.y;
                            m_wheel = next.payload.mouse.wheel;
                        } else {
                            xQueueSendToFront(hid_queue, &next, 0);
                        }
                    }
                }
                break;
            case HID_MSG_MOUSE:
                memcpy(kb_buf, keycodes, sizeof(kb_buf));
                kb_mod = current_modifiers;
                m_buttons = msg.payload.mouse.buttons;
                m_x = msg.payload.mouse.x;
                m_y = msg.payload.mouse.y;
                m_wheel = msg.payload.mouse.wheel;
                break;
            case HID_MSG_KB_MOUSE:
                memcpy(kb_buf, msg.payload.kb_mouse.keycodes, sizeof(kb_buf));
                kb_mod = msg.payload.kb_mouse.modifier;
                m_buttons = msg.payload.kb_mouse.buttons;
                m_x = msg.payload.kb_mouse.x;
                m_y = msg.payload.kb_mouse.y;
                m_wheel = msg.payload.kb_mouse.wheel;
                break;
            default:
                break;
            }
        }

#if CONFIG_KASE_KBD_WIRELESS && !CONFIG_KASE_DONGLE_FUSION
        if (kbd_active_route() == KBD_OUT_RF) {
            kbd_relay_send_kbd(kb_mod, kb_buf);
            if (m_buttons || m_x || m_y || m_wheel)
                kbd_relay_send_mouse(m_buttons, m_x, m_y, m_wheel);
        } else  /* KBD_OUT_USB (USB-first) / KBD_OUT_NONE → USB path (no-ops if down) */
#endif
        {
            bool ok = hid_send_kb_mouse(kb_mod, kb_buf, m_buttons, m_x, m_y, m_wheel);
            hid_tx_retry_result(&retry, ok);
            if (!ok) {
                memcpy(p_kb, kb_buf, sizeof(p_kb));
                p_mod = kb_mod; p_buttons = m_buttons; p_x = m_x; p_y = m_y; p_wheel = m_wheel;
            }
        }
        xSemaphoreGive(hid_report_mutex);
    }
}

/* ── Public API ──────────────────────────────────────────────────── */

#ifndef KEY_ENQUEUE_MIN_MS
#define KEY_ENQUEUE_MIN_MS 8
#endif

void send_hid_key(void)
{
    /* Dedup state. Committed ONLY when the report was actually accepted — see
     * hid_dedup.h: a report wrongly marked as sent is never retransmitted, and a
     * lost key-up then sticks the key on the host (audit F1). */
    static hid_dedup_t dedup;

    uint8_t modifier = 0;
    extract_modifiers(keycodes, &modifier);      /* mods from physical keys (0xE0-0xE7) */
    modifier |= key_processor_report_mods();     /* + tap-hold/OSM/... mods carried separately (M7) */
    current_modifiers = modifier;

    /* Real milliseconds, not ticks: the FreeRTOS tick is 10 ms here, so a
     * tick-based comparison against an 8 ms window is always 0. */
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    if (!hid_dedup_should_send(&dedup, keycodes, modifier, now_ms, KEY_ENQUEUE_MIN_MS))
        return;

    hid_msg_t msg = { .type = HID_MSG_KEYBOARD, .enqueue_tick = xTaskGetTickCount() };
    memcpy(msg.payload.keyboard.keycodes, keycodes, 6);
    msg.payload.keyboard.modifier = modifier;

    if (hid_queue != NULL) {
        /* Try to combine with pending mouse */
        if (uxQueueMessagesWaiting(hid_queue) > 0) {
            hid_msg_t peek;
            if (xQueueReceive(hid_queue, &peek, 0) == pdTRUE) {
                if (peek.type == HID_MSG_MOUSE) {
                    hid_msg_t combined = {
                        .type = HID_MSG_KB_MOUSE, .enqueue_tick = xTaskGetTickCount()
                    };
                    memcpy(combined.payload.kb_mouse.keycodes, keycodes, 6);
                    combined.payload.kb_mouse.modifier = modifier;
                    combined.payload.kb_mouse.buttons = peek.payload.mouse.buttons;
                    combined.payload.kb_mouse.x = peek.payload.mouse.x;
                    combined.payload.kb_mouse.y = peek.payload.mouse.y;
                    combined.payload.kb_mouse.wheel = peek.payload.mouse.wheel;
                    if (xQueueSendToFront(hid_queue, &combined, pdMS_TO_TICKS(5)) == pdTRUE) {
                        hid_dedup_commit(&dedup, keycodes, modifier, now_ms);
                        return;
                    }
                    /* Combined enqueue failed: put the mouse msg back and leave the
                     * keyboard report uncommitted so the next cycle re-sends it. */
                    if (xQueueSendToFront(hid_queue, &peek, pdMS_TO_TICKS(5)) != pdTRUE)
                        ESP_LOGW(TAG, "mouse msg lost (queue full)");
                    return;
                }
                xQueueSendToFront(hid_queue, &peek, 0);
            }
        }
        if (xQueueSend(hid_queue, &msg, pdMS_TO_TICKS(5)) == pdTRUE)
            hid_dedup_commit(&dedup, keycodes, modifier, now_ms);
        else
            ESP_LOGW(TAG, "kb report not queued (full) — will retry next cycle");
        return;
    }

#if CONFIG_KASE_KBD_WIRELESS && !CONFIG_KASE_DONGLE_FUSION
    if (kbd_active_route() == KBD_OUT_RF) {
        kbd_relay_send_kbd(modifier, keycodes);
        hid_dedup_commit(&dedup, keycodes, modifier, now_ms);
        return;
    }
#endif
    /* No queue (sender task absent): send inline and only commit on success. */
    if (hid_send_keyboard(modifier, keycodes))
        hid_dedup_commit(&dedup, keycodes, modifier, now_ms);
}

void send_mouse_report(uint8_t buttons, int8_t x, int8_t y, int8_t wheel)
{
    hid_msg_t msg = {
        .type = HID_MSG_MOUSE, .enqueue_tick = xTaskGetTickCount(),
        .payload.mouse = { buttons, x, y, wheel }
    };
    if (hid_queue != NULL) {
        if (xQueueSendToFront(hid_queue, &msg, pdMS_TO_TICKS(5)) != pdTRUE) {
            if (xQueueSendToFront(hid_queue, &msg, pdMS_TO_TICKS(50)) != pdTRUE)
                ESP_LOGW(TAG, "Mouse report dropped (queue full)");
        }
    } else {
#if CONFIG_KASE_KBD_WIRELESS
        if (kbd_active_route() == KBD_OUT_RF) { kbd_relay_send_mouse(buttons, x, y, wheel); return; }
#endif
        hid_send_mouse(buttons, x, y, wheel);
    }
}

void send_hid_kb_mouse(uint8_t modifier, const uint8_t kc[6],
                       uint8_t buttons, int8_t x, int8_t y, int8_t wheel)
{
    hid_msg_t msg = { .type = HID_MSG_KB_MOUSE, .enqueue_tick = xTaskGetTickCount() };
    if (kc) memcpy(msg.payload.kb_mouse.keycodes, kc, 6);
    msg.payload.kb_mouse.modifier = modifier;
    msg.payload.kb_mouse.buttons = buttons;
    msg.payload.kb_mouse.x = x;
    msg.payload.kb_mouse.y = y;
    msg.payload.kb_mouse.wheel = wheel;

    if (hid_queue != NULL) {
        if (xQueueSendToFront(hid_queue, &msg, pdMS_TO_TICKS(5)) != pdTRUE) {
            if (xQueueSendToFront(hid_queue, &msg, pdMS_TO_TICKS(50)) != pdTRUE)
                ESP_LOGW(TAG, "KB+Mouse report dropped (queue full)");
        }
    } else {
#if CONFIG_KASE_KBD_WIRELESS && !CONFIG_KASE_DONGLE_FUSION
        if (kbd_active_route() == KBD_OUT_RF) {
            kbd_relay_send_kbd(modifier, msg.payload.kb_mouse.keycodes);
            if (buttons || x || y || wheel)
                kbd_relay_send_mouse(buttons, x, y, wheel);
            return;
        }
#endif
        hid_send_kb_mouse(modifier, msg.payload.kb_mouse.keycodes,
                          buttons, x, y, wheel);
    }
}

bool hid_report_type_usages(const uint8_t *usages, uint8_t n)
{
    if (!hid_queue || !usages || n == 0 || n > 16) return false;
    /* All or nothing: room for every press AND its release, so the sequence
     * never stops on a press the host would then hold. Another producer (the
     * keyboard task) may still slip a report in between two of ours —
     * harmless, each of ours is a complete report. */
    if (uxQueueSpacesAvailable(hid_queue) < (UBaseType_t)(2u * n)) return false;
    hid_msg_t msg = { .type = HID_MSG_KEYBOARD };
    bool ok = true;
    for (uint8_t i = 0; i < n && ok; i++) {
        msg.enqueue_tick = xTaskGetTickCount();
        memset(msg.payload.keyboard.keycodes, 0, 6);
        msg.payload.keyboard.keycodes[0] = usages[i];
        msg.payload.keyboard.modifier = 0;
        if (xQueueSend(hid_queue, &msg, pdMS_TO_TICKS(20)) != pdTRUE) {
            ok = false;                     /* the press never left: nothing held */
            break;
        }
        memset(msg.payload.keyboard.keycodes, 0, 6);
        if (xQueueSend(hid_queue, &msg, pdMS_TO_TICKS(20)) != pdTRUE
            && xQueueSend(hid_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "typed sequence: a release was not queued");
            ok = false;
        }
    }
    memset(&msg, 0, sizeof msg);
    return ok;
}

uint8_t keyboard_get_usb_bl_state(void) { return usb_bl_state; }

/* Returns the current HID modifier byte.
 * Used by layer_changed() (dongle) to build EN_INFO_STATE payloads.
 * current_modifiers is updated by send_hid_key() / send_hid_kb_mouse(). */
uint8_t hid_report_get_modifiers(void)
{
    return current_modifiers;
}

void hid_report_init(void)
{
    if (!hid_queue) {
        hid_queue = xQueueCreate(32, sizeof(hid_msg_t));
        if (!hid_queue) ESP_LOGE(TAG, "Failed to create HID queue");
    }
    if (!hid_report_mutex) {
        hid_report_mutex = xSemaphoreCreateMutex();
        if (!hid_report_mutex) ESP_LOGE(TAG, "Failed to create HID mutex");
    }
    if (!hid_sender_task_handle) {
        BaseType_t ret = xTaskCreatePinnedToCore(hid_sender_task, "hid_sender", 4096, NULL, 4, &hid_sender_task_handle, 0);
        if (ret != pdPASS) ESP_LOGE(TAG, "Failed to create HID sender task");
    }
    ESP_LOGI(TAG, "HID report queue initialized");
}
