/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_rom_sys.h"
#include "keyboard_button.h"
#include "kbd_gpio.h"
#include "board.h"
#include "kbd_gptimer.h"
#include "kbd_debounce.h"

static const char *TAG = "keyboard_button";

/* KaSe: rows discharge through their pull resistor after power save (see
 * kbd_handler). Tens of pF against an internal ~45 kOhm pull is a few us. */
#ifndef KBD_POWER_SAVE_EXIT_SETTLE_US
#define KBD_POWER_SAVE_EXIT_SETTLE_US 20
#endif

#define OUTPUT_MASK_HIGE 0xFFFFFFFF
#define OUTPUT_MASK_LOW  0x00000000

#define KBD_TIMER_NOTIFY (1<<0)
#define KBD_EXIT         (1<<1)
#define KBD_EXIT_OK      (1<<2)

#define CALL_EVENT_CB(ev)                                                   \
    if (kbd->cb_info[ev]) {                                                 \
        for (int i = 0; i < kbd->cb_size[ev]; i++) {                           \
            kbd->cb_info[ev][i].cb(kbd, report,kbd->cb_info[ev][i].user_data);      \
        }                                                                   \
    }                                                                       \

typedef struct {
    keyboard_btn_callback_t cb;
    void *user_data;
    keyboard_btn_event_data_t event_data;
} kbd_cb_info_t;

typedef struct keyboard_btn_t {
    int *input_gpios;
    int input_gpio_num;
    int *output_gpios;
    int output_gpio_num;
    bool enable_power_save;
    bool can_enter_power_save;
    bool debounce_eager_press;   /*!< KaSe: kbd_debounce.h mode */
    bool cols_held;              /*!< KaSe: columns left active by power save, rows to discharge */
    EventGroupHandle_t event_group;
    gptimer_handle_t gptimer_handle;
    kbd_cb_info_t *cb_info[KBD_EVENT_MAX];
    size_t cb_size[KBD_EVENT_MAX];
    bool gptimer_start;
    uint32_t debounce_ticks;
    uint32_t ticks_interval;
    uint32_t key_pressed_num;
    uint8_t  active_level;
    /*!< KaSe: per-key debounce state (reported level, counter, lockout),
     *   replaces button_level + debounce_cnt. Size: output_gpio_num * input_gpio_num */
    kbd_db_key_t *db;
    /*!< Size: output_gpio_num * input_gpio_num * sizeof(keyboard_data_t) */
    keyboard_btn_data_t *key_data;
    /*!< Size: output_gpio_num * input_gpio_num * sizeof(keyboard_data_t) */
    keyboard_btn_data_t *key_release_data;
} keyboard_btn_t;

static bool IRAM_ATTR kbd_gptimer_cb(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user_ctx)
{
    keyboard_btn_t *kbd = (keyboard_btn_t *)user_ctx;
    /*!< Determine if xSemaphore exists */
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    /*!< Floating-point numbers cannot be computed in an interrupt, informing the task to start an arithmetic control */
    xEventGroupSetBitsFromISR(kbd->event_group, KBD_TIMER_NOTIFY, &xHigherPriorityTaskWoken);
    return (xHigherPriorityTaskWoken == pdTRUE);
}

static inline void kbd_handler(keyboard_btn_t *kbd)
{
    bool key_change_inc_flag = false;
    bool key_change_dec_flag = false;
    uint32_t key_last_pressed_num = kbd->key_pressed_num;
    uint32_t key_release_num = 0;
    // Clear all output level
    uint32_t output_level = kbd->active_level ? OUTPUT_MASK_LOW : OUTPUT_MASK_HIGE;
    if (kbd->enable_power_save) {
        kbd_gpios_set_hold_dis(kbd->output_gpios, kbd->output_gpio_num);
    }
    kbd_gpios_set_level(kbd->output_gpios, kbd->output_gpio_num, output_level);
    /* KaSe: leaving power save, every column was held active and the row of a
     * pressed key was driven through its diode. With no settling delay, the
     * first column scanned read that row still active: a phantom key at
     * (row, col 0) for one scan. The symmetric debounce filtered it; the eager
     * press reported it (bench 2026-10-21, right half: 27 Backspace presses out
     * of 49 came with a phantom at r=0 c=0). Let the rows discharge first. */
    if (kbd->cols_held) {
        kbd->cols_held = false;
        esp_rom_delay_us(KBD_POWER_SAVE_EXIT_SETTLE_US);
    }

    for (int i = 0; i < kbd->output_gpio_num; i++) {
        /*!< Set the output level */
        kbd_gpio_set_level(kbd->output_gpios[i], kbd->active_level ? 1 : 0);
#if BOARD_MATRIX_SETTLING_US > 0
        /*!< Delay for signal settling (anti-ghosting fix) */
        esp_rom_delay_us(BOARD_MATRIX_SETTLING_US);
#endif
        /*!< Read the input level */
        uint32_t input_level = kbd_gpios_read_level(kbd->input_gpios, kbd->input_gpio_num);
        /*!< Clear the output level */
        kbd_gpio_set_level(kbd->output_gpios[i], kbd->active_level ? 0 : 1);
#if BOARD_MATRIX_RECOVERY_US > 0
        /*!< Delay for pull-up recovery (anti-ghosting fix) */
        esp_rom_delay_us(BOARD_MATRIX_RECOVERY_US);
#endif
        for (int j = 0; j < kbd->input_gpio_num; j++) {
            uint8_t currect_btn_num = i * kbd->input_gpio_num + j;
            uint8_t read_gpio_level = (input_level >> j) & 0x01;
            /* KaSe: the per-key debounce is a pure state machine
             * (kbd_debounce.h, host-tested). Symmetric mode is the original
             * loop scan for scan; eager mode reports a press at once. */
            bool raw_down = kbd->active_level ? read_gpio_level : !read_gpio_level;
            kbd_db_key_t *db = &kbd->db[currect_btn_num];
            if (raw_down != (bool)db->level) {
                kbd->can_enter_power_save = false;
            }
            kbd_db_event_t db_ev = kbd_db_step(db, raw_down, kbd->debounce_ticks, kbd->debounce_eager_press);
            /* KaSe: a release lockout still running keeps the timed scan:
             * in power save the interrupt would scan at once on the
             * chatter the lockout is there to ignore (2026-12-28). */
            if (db->rlock) {
                kbd->can_enter_power_save = false;
            }
            if (db_ev != KBD_DB_NONE) {
                {
                    // Make a report
                    if (db_ev == KBD_DB_PRESS) {
                        key_change_inc_flag = true;
                        kbd->key_data[kbd->key_pressed_num].output_index = i;
                        kbd->key_data[kbd->key_pressed_num].input_index = j;
                        kbd->key_pressed_num++;
                    } else {
                        key_change_dec_flag = true;
                        /*!< Remove kbd->key_data and move the data forward */
                        for (int k = 0; k < kbd->key_pressed_num; k++) {
                            if (kbd->key_data[k].output_index == i && kbd->key_data[k].input_index == j) {
                                for (int l = k; l < kbd->key_pressed_num; l++) {
                                    kbd->key_data[l] = kbd->key_data[l + 1];
                                }
                                break;
                            }
                        }
                        kbd->key_pressed_num--;

                        kbd->key_release_data[key_release_num].output_index = i;
                        kbd->key_release_data[key_release_num].input_index = j;
                        key_release_num++;
                    }
                }
            }
        }

    }

    if (!(key_change_inc_flag || key_change_dec_flag)) {
        return;
    }

    /*!< Report the pressed event */
    keyboard_btn_report_t report = {
        .key_data = kbd->key_data,
        .key_pressed_num = kbd->key_pressed_num,
        .key_release_num = key_release_num,
        .key_change_num = kbd->key_pressed_num - key_last_pressed_num,
        .key_release_data = kbd->key_release_data
    };
    CALL_EVENT_CB(KBD_EVENT_PRESSED);

    /*!< Check the combination event */
    if (key_change_inc_flag && kbd->cb_info[KBD_EVENT_COMBINATION]) {
        for (int i = 0; i < kbd->cb_size[KBD_EVENT_COMBINATION]; i++) {
            kbd_cb_info_t *cb_info = &kbd->cb_info[KBD_EVENT_COMBINATION][i];
            keyboard_btn_data_t *combination_key_data = cb_info->event_data.combination.key_data;
            uint8_t key_num = cb_info->event_data.combination.key_num;
            if (key_num == kbd->key_pressed_num) {
                uint8_t key_pressed = true;
                for (int j = 0; j < key_num; j++) {
                    if (combination_key_data[j].output_index != kbd->key_data[j].output_index ||
                            combination_key_data[j].input_index != kbd->key_data[j].input_index) {
                        key_pressed = false;
                        break;
                    }
                }

                if (key_pressed) {
                    cb_info->cb(kbd, report, cb_info->user_data);
                }
            }
        }
    }
}

// TODO: Add to kconfig
#define CONFIG_KEYBOARD_TEST_RUN_TIME 0

#if CONFIG_KEYBOARD_TEST_RUN_TIME
#include "esp_timer.h"
#endif

static void kbd_task(void *args)
{
    keyboard_btn_t *kbd = (keyboard_btn_t *)args;
    EventBits_t uxBits;
    while (1) {
        /*!< Waiting for the notification */
        uxBits = xEventGroupWaitBits(kbd->event_group, KBD_TIMER_NOTIFY | KBD_EXIT, pdTRUE, pdFALSE, portMAX_DELAY);
        if (uxBits & KBD_EXIT) {
            ESP_LOGI(TAG, "kbd task exit");
            break;
        }
        if (uxBits & KBD_TIMER_NOTIFY) {
            /* KaSe: no listener yet, no scan. keyboard_button_create starts
             * this task (prio 5) before the caller can register its callback
             * — matrix_setup runs in the sleep task (prio 3) on the same core,
             * and on a wake with a key held the row interrupt has already
             * asked for a scan. The eager press reported that key on the very
             * first scan, to nobody: the debounce then held it as pressed, no
             * event followed, and the wake path concluded "released before the
             * first scan" — Super lost from Super+F after light sleep (bench
             * 2026-10-21). The symmetric debounce needed a second scan 5 ms
             * later and hid the race. The timer keeps ticking, so the next
             * scan comes after registration; power save is not entered. */
            if (__atomic_load_n(&kbd->cb_size[KBD_EVENT_PRESSED], __ATOMIC_ACQUIRE) == 0) {
                continue;
            }
            /*!< Keyboard handler */
#if CONFIG_KEYBOARD_TEST_RUN_TIME
            uint64_t start_time = esp_timer_get_time();
#endif
            if (kbd->enable_power_save) {
                kbd->can_enter_power_save = true;
            }
            kbd_handler(kbd);
            if (kbd->enable_power_save && kbd->key_pressed_num == 0 && kbd->can_enter_power_save) {
                /*!< Enter power save */
                if (kbd->gptimer_start) {
                    kbd_gptimer_stop(kbd->gptimer_handle);
                    kbd->gptimer_start = false;
                }
                kbd_gpios_intr_control(kbd->input_gpios, kbd->input_gpio_num, true);
                kbd_gpios_set_level(kbd->output_gpios, kbd->output_gpio_num, kbd->active_level ? OUTPUT_MASK_HIGE : OUTPUT_MASK_LOW);
                kbd_gpios_set_hold_en(kbd->output_gpios, kbd->output_gpio_num);
                kbd->cols_held = true;
                ESP_LOGD(TAG, "Enter power save");
            }

#if CONFIG_KEYBOARD_TEST_RUN_TIME
            uint64_t end_time = esp_timer_get_time();
            uint64_t duration = end_time - start_time;
            printf("Task duration: %llu microseconds\n", duration);
#endif
        }
    }
    xEventGroupSetBits(kbd->event_group, KBD_EXIT_OK);
    vTaskDelete(NULL);
}

static void IRAM_ATTR kbd_power_save_isr_handler(void* arg)
{
    keyboard_btn_t *kbd = (keyboard_btn_t *)arg;
    if (!kbd->gptimer_start) {
        kbd_gptimer_start(kbd->gptimer_handle);
        kbd->gptimer_start = true;
    }
    kbd_gpios_intr_control(kbd->input_gpios, kbd->input_gpio_num, false);
    /* KaSe, eager press: scan NOW rather than one interval later — the
     * timer's first alarm comes ticks_interval (5 ms on the halves) after
     * this edge, and an eager press is reported by the first scan that reads
     * it. Symmetric boards keep the original timing. */
    if (kbd->debounce_eager_press) {
        BaseType_t woken = pdFALSE;
        xEventGroupSetBitsFromISR(kbd->event_group, KBD_TIMER_NOTIFY, &woken);
        if (woken == pdTRUE) portYIELD_FROM_ISR();
    }
}

esp_err_t keyboard_button_create(keyboard_btn_config_t *kbd_cfg, keyboard_btn_handle_t *kbd_handle)
{
    ESP_LOGI(TAG, "KeyBoard Button Version: %d.%d.%d", KEYBOARD_BUTTON_VER_MAJOR, KEYBOARD_BUTTON_VER_MINOR, KEYBOARD_BUTTON_VER_PATCH);

    ESP_RETURN_ON_FALSE(kbd_cfg, ESP_ERR_INVALID_ARG, TAG, "Config cannot be NULL");
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "keyboard handle cannot be NULL");
    ESP_RETURN_ON_FALSE(kbd_cfg->output_gpios, ESP_ERR_INVALID_ARG, TAG, "Output GPIOs cannot be NULL");
    ESP_RETURN_ON_FALSE(kbd_cfg->input_gpios, ESP_ERR_INVALID_ARG, TAG, "Input GPIOs cannot be NULL");
    ESP_RETURN_ON_FALSE(kbd_cfg->output_gpio_num, ESP_ERR_INVALID_ARG, TAG, "Output number cannot be 0");
    ESP_RETURN_ON_FALSE(kbd_cfg->input_gpio_num, ESP_ERR_INVALID_ARG, TAG, "Input number cannot be 0");

    esp_err_t ret = ESP_OK;

    keyboard_btn_t *kbd = calloc(1, sizeof(keyboard_btn_t));
    ESP_RETURN_ON_FALSE(kbd, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for keyboard");

    int *output_gpios = calloc(kbd_cfg->output_gpio_num, sizeof(int));
    ESP_GOTO_ON_FALSE(output_gpios, ESP_ERR_NO_MEM, exit, TAG, "Failed to allocate memory for output GPIOs");

    int *input_gpios = calloc(kbd_cfg->input_gpio_num, sizeof(int));
    ESP_GOTO_ON_FALSE(input_gpios, ESP_ERR_NO_MEM, exit, TAG, "Failed to allocate memory for input GPIOs");

    kbd->output_gpios = output_gpios;
    kbd->output_gpio_num = kbd_cfg->output_gpio_num;
    memcpy(kbd->output_gpios, kbd_cfg->output_gpios, kbd_cfg->output_gpio_num * sizeof(int));

    kbd->input_gpios = input_gpios;
    kbd->input_gpio_num = kbd_cfg->input_gpio_num;
    memcpy(kbd->input_gpios, kbd_cfg->input_gpios, kbd_cfg->input_gpio_num * sizeof(int));

    kbd->active_level = kbd_cfg->active_level ? 1 : 0;
    kbd->debounce_ticks = kbd_cfg->debounce_ticks;
    kbd->ticks_interval = kbd_cfg->ticks_interval;
    kbd->enable_power_save = kbd_cfg->enable_power_save;
    kbd->debounce_eager_press = kbd_cfg->debounce_eager_press;
    /* KaSe: the columns may come up driven high (the wake capture ends that
     * way, gpio_reset_pin keeps the output bit), so a held key's row is
     * still charged at the first scan: same phantom at (row, col 0) as on
     * leaving power save. Settle before that first scan too (reliability
     * review 2026-12-28). */
    kbd->cols_held = true;
    kbd->db = calloc(kbd->output_gpio_num * kbd->input_gpio_num, sizeof(kbd_db_key_t));
    ESP_GOTO_ON_FALSE(kbd->db, ESP_ERR_NO_MEM, exit, TAG, "Failed to allocate memory for debounce state");

    kbd->key_data = calloc(kbd->output_gpio_num * kbd->input_gpio_num, sizeof(keyboard_btn_data_t));
    ESP_GOTO_ON_FALSE(kbd->key_data, ESP_ERR_NO_MEM, exit, TAG, "Failed to allocate memory for key data");

    kbd->key_release_data = calloc(kbd->output_gpio_num * kbd->input_gpio_num, sizeof(keyboard_btn_data_t));
    ESP_GOTO_ON_FALSE(kbd->key_release_data, ESP_ERR_NO_MEM, exit, TAG, "Failed to allocate memory for key release data");

    kbd_gpio_config_t gpio_cfg = {0};
    gpio_cfg.gpios = kbd_cfg->input_gpios;
    gpio_cfg.gpio_num = kbd_cfg->input_gpio_num;
    gpio_cfg.gpio_mode = KBD_GPIO_MODE_INPUT;
    gpio_cfg.active_level = kbd_cfg->active_level;
    gpio_cfg.enable_power_save = kbd_cfg->enable_power_save;
    ret = kbd_gpio_init(&gpio_cfg);
    ESP_GOTO_ON_FALSE(ret == ESP_OK, ESP_FAIL, exit, TAG, "Failed to initialize input GPIOs");

    gpio_cfg.gpios = kbd_cfg->output_gpios;
    gpio_cfg.gpio_num = kbd_cfg->output_gpio_num;
    gpio_cfg.gpio_mode = KBD_GPIO_MODE_OUTPUT;
    ret = kbd_gpio_init(&gpio_cfg);
    ESP_GOTO_ON_FALSE(ret == ESP_OK, ESP_FAIL, exit, TAG, "Failed to initialize output GPIOs");

    kbd->event_group = xEventGroupCreate();
    ESP_GOTO_ON_FALSE(kbd->event_group, ESP_ERR_NO_MEM, exit, TAG, "Failed to create event group");

    /*!< Create a timer */
    kbd_gptimer_config_t gptimer_cfg = {
        .gptimer = &kbd->gptimer_handle,
        .cbs.on_alarm = kbd_gptimer_cb,
        .user_data = kbd,
        .alarm_count_us = kbd_cfg->ticks_interval,
    };

    uint32_t priority = kbd_cfg->priority;
    if (priority == 0) {
        priority = 5;
    }

    ret = kbd_gptimer_init(&gptimer_cfg);
    ESP_GOTO_ON_FALSE(ret == ESP_OK, ESP_FAIL, exit, TAG, "Failed to initialize gptimer");

    /*!< Start the timer */
    if (!kbd->gptimer_start) {
        ret = kbd_gptimer_start(kbd->gptimer_handle);
        ESP_GOTO_ON_FALSE(ret == ESP_OK, ESP_FAIL, exit, TAG, "Failed to start gptimer");
        kbd->gptimer_start = true;
    }

    if (kbd_cfg->enable_power_save) {
        kbd_gpios_set_intr(kbd->input_gpios, kbd->input_gpio_num, kbd->active_level == 0 ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL, kbd_power_save_isr_handler, (void *)kbd);
    }

    /*!< Create a task */
    xTaskCreatePinnedToCore(kbd_task, "kbd_task", 4096, kbd, priority, NULL, kbd_cfg->core_id);

    *kbd_handle = kbd;

    return ESP_OK;

exit:
    if (kbd) {
        if (kbd->db) {
            free(kbd->db);
        }
        if (kbd->key_data) {
            free(kbd->key_data);
        }
        if (kbd->key_release_data) {
            free(kbd->key_release_data);
        }
        if (kbd->input_gpios) {
            free(kbd->input_gpios);
        }
        if (kbd->output_gpios) {
            free(kbd->output_gpios);
        }
        if (kbd->gptimer_handle) {
            kbd_gptimer_deinit(kbd->gptimer_handle);
        }
        if (kbd->event_group) {
            vEventGroupDelete(kbd->event_group);
        }
        free(kbd);
    }
    return ret;
}

esp_err_t keyboard_button_delete(keyboard_btn_handle_t kbd_handle)
{
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "Keyboard handle cannot be NULL");

    keyboard_btn_t *kbd = (keyboard_btn_t *)kbd_handle;
    kbd_gptimer_deinit(kbd->gptimer_handle);
    xEventGroupSetBits(kbd->event_group, KBD_EXIT);
    xEventGroupWaitBits(kbd->event_group, KBD_EXIT_OK, pdTRUE, pdTRUE, portMAX_DELAY);

    kbd_gpio_deinit(kbd->input_gpios, kbd->input_gpio_num);
    kbd_gpio_deinit(kbd->output_gpios, kbd->output_gpio_num);
    if (kbd->db) {
        free(kbd->db);
    }
    if (kbd->key_data) {
        free(kbd->key_data);
    }
    if (kbd->key_release_data) {
        free(kbd->key_release_data);
    }
    if (kbd->input_gpios) {
        free(kbd->input_gpios);
    }
    if (kbd->output_gpios) {
        free(kbd->output_gpios);
    }
    for (int i = 0; i < KBD_EVENT_MAX; i++) {
        if (kbd->cb_info[i]) {
            for (int j = 0; j < kbd->cb_size[i]; j++) {
                if (kbd->cb_info[i][j].event_data.combination.key_data) {
                    free(kbd->cb_info[i][j].event_data.combination.key_data);
                }
            }
            free(kbd->cb_info[i]);
        }
    }
    free(kbd);
    return ESP_OK;
}

esp_err_t keyboard_button_register_cb(keyboard_btn_handle_t kbd_handle, keyboard_btn_cb_config_t cb_cfg, keyboard_btn_cb_handle_t *rtn_cb_hdl)
{
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "Keyboard handle cannot be NULL");
    ESP_RETURN_ON_FALSE(cb_cfg.callback, ESP_ERR_INVALID_ARG, TAG, "Callback cannot be NULL");
    ESP_RETURN_ON_FALSE(cb_cfg.event < KBD_EVENT_MAX, ESP_ERR_INVALID_ARG, TAG, "Invalid event");

    keyboard_btn_t *kbd = (keyboard_btn_t *)kbd_handle;
    keyboard_btn_event_t event = cb_cfg.event;

    /*!< Expand the event dynamic array. */
    if (!kbd->cb_info[event]) {
        kbd->cb_info[event] = calloc(1, sizeof(kbd_cb_info_t));
        ESP_RETURN_ON_FALSE(kbd->cb_info[event], ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for callback info");

    } else {
        kbd_cb_info_t *p = realloc(kbd->cb_info[event], sizeof(kbd_cb_info_t) * (kbd->cb_size[event] + 1));
        ESP_RETURN_ON_FALSE(p, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for callback info");
        kbd->cb_info[event] = p;
    }

    kbd_cb_info_t *cb_info = &kbd->cb_info[event][kbd->cb_size[event]];
    cb_info->cb = cb_cfg.callback;
    cb_info->user_data = cb_cfg.user_data;
    /* KaSe: publish the entry only once it is filled — the scan task is
     * already running (keyboard_button_create started it) and walks
     * cb_size entries; counting first let it call a NULL callback. */
    __atomic_store_n(&kbd->cb_size[event], kbd->cb_size[event] + 1, __ATOMIC_RELEASE);

    /*!< For combination event */
    if (event == KBD_EVENT_COMBINATION) {
        cb_info->event_data.combination.key_num = cb_cfg.event_data.combination.key_num;
        cb_info->event_data.combination.key_data = calloc(cb_cfg.event_data.combination.key_num, sizeof(keyboard_btn_data_t));
        ESP_RETURN_ON_FALSE(cb_info->event_data.combination.key_data, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for combination key data");
        memcpy(cb_info->event_data.combination.key_data, cb_cfg.event_data.combination.key_data, cb_cfg.event_data.combination.key_num * sizeof(keyboard_btn_data_t));
    }

    if (rtn_cb_hdl) {
        *rtn_cb_hdl = cb_info;
    }

    return ESP_OK;
}
esp_err_t keyboard_button_unregister_cb(keyboard_btn_handle_t kbd_handle, keyboard_btn_event_t event, keyboard_btn_cb_handle_t rtn_cb_hdl)
{
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "Keyboard handle cannot be NULL");
    ESP_RETURN_ON_FALSE(event < KBD_EVENT_MAX, ESP_ERR_INVALID_ARG, TAG, "Invalid event");

    keyboard_btn_t *kbd = (keyboard_btn_t *)kbd_handle;
    if (rtn_cb_hdl) {
        /*!< Find the cb */
        int check = -1;
        for (int i = 0; i < kbd->cb_size[event]; i++) {
            if (&kbd->cb_info[event][i] == (kbd_cb_info_t *)rtn_cb_hdl) {
                check = i;
                break;
            }
        }

        ESP_RETURN_ON_FALSE(check != -1, ESP_ERR_NOT_FOUND, TAG, "Callback not found");
        kbd_cb_info_t *cb_info = &kbd->cb_info[event][check];
        if (cb_info->event_data.combination.key_data) {
            free(cb_info->event_data.combination.key_data);
        }

        /*!< Move the last one to the current position */
        if (check != kbd->cb_size[event] - 1) {
            kbd->cb_info[event][check] = kbd->cb_info[event][kbd->cb_size[event] - 1];
        }

        if (kbd->cb_size[event] != 1) {
            kbd_cb_info_t *p = realloc(kbd->cb_info[event], sizeof(kbd_cb_info_t) * (kbd->cb_size[event] - 1));
            ESP_RETURN_ON_FALSE(p, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for callback info");
            kbd->cb_info[event] = p;
        } else {
            free(kbd->cb_info[event]);
            kbd->cb_info[event] = NULL;
        }

        kbd->cb_size[event]--;
    } else {
        for (int i = 0; i < kbd->cb_size[event]; i++) {
            kbd_cb_info_t *cb_info = &kbd->cb_info[event][i];
            if (cb_info->event_data.combination.key_data) {
                free(cb_info->event_data.combination.key_data);
            }
        }
        free(kbd->cb_info[event]);
        kbd->cb_info[event] = NULL;
        kbd->cb_size[event] = 0;
    }
    return ESP_OK;
}

esp_err_t keyboard_button_get_index_by_gpio(keyboard_btn_handle_t kbd_handle, uint32_t gpio_num, kbd_gpio_mode_t gpio_mode, uint32_t *index)
{
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "Keyboard handle cannot be NULL");
    ESP_RETURN_ON_FALSE(index, ESP_ERR_INVALID_ARG, TAG, "Index cannot be NULL");

    keyboard_btn_t *kbd = (keyboard_btn_t *)kbd_handle;
    if (gpio_mode == KBD_GPIO_MODE_INPUT) {
        for (int i = 0; i < kbd->input_gpio_num; i++) {
            if (kbd->input_gpios[i] == gpio_num) {
                *index = i;
                return ESP_OK;
            }
        }
    } else if (gpio_mode == KBD_GPIO_MODE_OUTPUT) {
        for (int i = 0; i < kbd->output_gpio_num; i++) {
            if (kbd->output_gpios[i] == gpio_num) {
                *index = i;
                return ESP_OK;
            }
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t keyboard_button_get_gpio_by_index(keyboard_btn_handle_t kbd_handle, uint32_t index, kbd_gpio_mode_t gpio_mode, uint32_t *gpio_num)
{
    ESP_RETURN_ON_FALSE(kbd_handle, ESP_ERR_INVALID_ARG, TAG, "Keyboard handle cannot be NULL");
    ESP_RETURN_ON_FALSE(gpio_num, ESP_ERR_INVALID_ARG, TAG, "GPIO number cannot be NULL");

    keyboard_btn_t *kbd = (keyboard_btn_t *)kbd_handle;
    if (gpio_mode == KBD_GPIO_MODE_INPUT) {
        if (index < kbd->input_gpio_num) {
            *gpio_num = kbd->input_gpios[index];
            return ESP_OK;
        }
    } else if (gpio_mode == KBD_GPIO_MODE_OUTPUT) {
        if (index < kbd->output_gpio_num) {
            *gpio_num = kbd->output_gpios[index];
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
