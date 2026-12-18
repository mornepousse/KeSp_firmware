/* Key processing: converts matrix state to HID keycodes.
   Handles: layers (MO/TO/LT), modifiers (MT/OSM), macros, caps word, repeat key.

   Flow per scan cycle:
   1. Detect released keys → resolve tap/hold
   2. Determine active layer (base + LT hold + OSL override)
   3. For each pressed key: lookup keymap → process advanced or legacy keycodes
   4. Inject resolved taps, one-shot modifiers, caps word
   5. Save state for next cycle
*/
#include "key_processor.h"
#include "matrix_scan.h"
#include "keyboard_config.h"
#include "key_definitions.h"
#include "keymap.h"
#include "keyboard_actions.h"
#include "keyboard_task.h"
#include "hid_bluetooth_manager.h" /* bt_next/prev/pair/disconnect */
#include "tap_hold.h"
#include "tap_dance.h"
#include "combo.h"
#include "leader.h"
#include "key_features.h"
#include "sec_confirm.h"
#include "chest_gate.h"
#include "esp_log.h"

#ifndef SEC_CONFIRM_LOCAL_COLS
#define SEC_CONFIRM_LOCAL_COLS MATRIX_COLS   /* host tests override it (test/CMakeLists.txt) */
#endif
/* The dongle scans no matrix: every column it sees came over the radio. */
#if defined(CONFIG_KASE_DEVICE_ROLE_DONGLE) && SEC_CONFIRM_LOCAL_COLS != 0
#error "a dongle has no local column: define SEC_CONFIRM_LOCAL_COLS 0 in its board.h"
#endif

static const char *TAG = "KEY_PROC";

/* ── State ───────────────────────────────────────────────────────── */

uint16_t keypress_internal_function = 0;
uint8_t current_row_layer_changer = INVALID_KEY_POS;
uint8_t current_col_layer_changer = INVALID_KEY_POS;
static uint8_t lm_active_mods = 0;  /* modifier mask held by LM key */
uint16_t extra_keycodes[6] = {0};

/* Modified Key: mods to OR into the modifier byte, and per-slot so
 * Repeat knows a slot comes from an MK. Reset to zero on every report, like
 * macro_hold_mods — a released MK leaves nothing behind. */
static uint8_t mk_mods = 0;
static uint8_t mk_slot_mods[6] = {0};

/* Layer LATCHED at press time, per physical key. A key keeps the keycode of
 * the layer it was pressed on until it is released — QMK's rule. Without
 * it the report was re-resolved on the current layer every cycle: arrows on
 * MO(2), Right arrow on the 'U' position, MO released a hair before the
 * arrow → a 'u' typed (2026-09-20). The mirror case holds too: a key held
 * before the MO keeps its base keycode while the layer is active. */
static uint8_t press_layer[MATRIX_ROWS][KEYMAP_COLS];
static bool is_new_press(uint8_t row, uint8_t col);
static uint8_t layer_for_key(uint8_t row, uint8_t col, uint8_t active_layer)
{
    if (is_new_press(row, col)) press_layer[row][col] = active_layer;
    return press_layer[row][col];
}

static uint8_t prev_press_row[6] = {INVALID_KEY_POS, INVALID_KEY_POS, INVALID_KEY_POS,
                                     INVALID_KEY_POS, INVALID_KEY_POS, INVALID_KEY_POS};
static uint8_t prev_press_col[6] = {INVALID_KEY_POS, INVALID_KEY_POS, INVALID_KEY_POS,
                                     INVALID_KEY_POS, INVALID_KEY_POS, INVALID_KEY_POS};
static uint8_t tap_injected_slots = 0;

/* ── Legacy layer switching ──────────────────────────────────────── */

static void apply_momentary_layer(uint16_t keycode, uint8_t key_idx)
{
    uint8_t layer = 0xFF;
    uint8_t mods = 0;

    if (keycode >= MO_L0 && keycode <= MO_L9) {
        layer = (keycode - MO_L0) / 256;
    } else if (K_IS_LM(keycode)) {
        layer = K_LM_LAYER(keycode);
        mods = K_LM_MODS(keycode);
    }

    /* Bound expressed via LAYERS, not a literal: `layer <= 9` was
     * correct only as long as LAYERS is 10, and became silently wrong otherwise. */
    if (layer < LAYERS) {
        /* Only the first MO records where to come back to: a second MO in the
         * same cycle would record the first one's target (stuck on NAV). */
        if (current_col_layer_changer == INVALID_KEY_POS)
            last_layer = current_layout;
        current_layout = layer;
        lm_active_mods = mods;
        layer_changed();
        current_row_layer_changer = current_press_row[key_idx];
        current_col_layer_changer = current_press_col[key_idx];
    }
}

/* Is the key that switched the momentary layer still down? */
static bool layer_changer_held(void)
{
    for (uint8_t i = 0; i < 6; i++) {
        if (current_press_col[i] == current_col_layer_changer &&
            current_press_row[i] == current_row_layer_changer)
            return true;
    }
    return false;
}

static void apply_toggle_layer(uint16_t keycode)
{
    if (keycode >= TO_L0 && keycode <= TO_L9) {
        int16_t new_layer = (keycode - TO_L0) / 256;
        current_layout = (current_layout == new_layer) ? 0 : new_layer;
        last_layer = current_layout;
        layer_changed();
    }
}

static bool is_new_press(uint8_t row, uint8_t col);

/* ── Legacy internal function dispatch ───────────────────────────── */

/* uint16_t, not int16_t: signed, any keycode >= 0x8000 (Modified Key)
 * turned negative and was only rejected by accident. */
static bool detect_internal_function(uint16_t keycode)
{
    /* Only capture keycodes that process_matrix_changes actually handles:
     * TO layers (apply_toggle_layer) and BT actions (dispatch_internal_function).
     * Macros (0x1500..0x2800) live in the same span but are handled by
     * expand_macro — capturing them here would starve a co-pressed TO/BT key
     * of the single keypress_internal_function slot. */
    bool is_to = (keycode >= TO_L0 && keycode <= TO_L9);
    /* Whole BT keycode block 0x2900..0x2F00 (0x2D00 is an unused slot — no
     * keymap emits it, so leaving it inside the range is harmless). */
    bool is_bt = (keycode >= K_BT_NEXT && keycode <= BT_TOGGLE);
    if (is_to || is_bt) {
        if (keypress_internal_function == 0) {
            keypress_internal_function = keycode;
            return true;
        }
    }
    return false;
}

static void dispatch_internal_function(void)
{
    switch (keypress_internal_function) {
    case BT_SWITCH_DEVICE:
        if (usb_bl_state == 0 && hid_bluetooth_is_initialized())
            usb_bl_state = 1;
        else
            usb_bl_state = 0;
        save_io_mode(usb_bl_state);
        km_post_display_update();
        break;
    case BT_TOGGLE:
        km_post_bt_toggle();
        break;
    case K_BT_NEXT:
        bt_next_device();
        km_post_display_update();
        break;
    case K_BT_PREV:
        bt_prev_device();
        km_post_display_update();
        break;
    case K_BT_PAIR:
        bt_start_pairing();
        km_post_display_update();
        break;
    case K_BT_DISCONNECT:
        bt_disconnect();
        km_post_display_update();
        break;
    }
}

/* ── Macro expansion ─────────────────────────────────────────────── */

/* Pending macro sequence to play (set by expand_macro, consumed by keyboard_task) */
static int16_t pending_macro_idx = -1;

static uint8_t macro_hold_mods = 0;  /* modifier mask from held no-delay macro */
static uint8_t report_mods = 0;      /* mods (tap-hold/OSM/LM/macro/override) carried
                                        to the modifier byte, SEPARATE from the HID report,
                                        instead of occupying a keycode slot (audit M7) */

static void expand_macro(uint16_t keycode, bool is_new)
{
    if (keycode < MACRO_1 || keycode > MACRO_20) return;
    int16_t idx = (keycode - MACRO_1) / 256;
    if (idx >= MAX_MACROS || macros_list[idx].name[0] == '\0') return;

    const macro_step_t *steps = macros_list[idx].steps;
    if (steps[0].keycode == 0) {
        /* Legacy fallback: simultaneous keys */
        uint8_t j = 0;
        for (uint8_t i = 0; i < 6 && j < 6; i++) {
            if (keycodes[i] == 0)
                keycodes[i] = macros_list[idx].keys[j++];
        }
        return;
    }

    /* Check if macro has any delay steps */
    bool has_delay = false;
    for (int s = 0; s < MACRO_MAX_STEPS && steps[s].keycode != 0; s++) {
        if (steps[s].keycode == MACRO_DELAY_MARKER) { has_delay = true; break; }
    }

    if (has_delay) {
        /* Sequential: queue for keyboard_task playback — only on a new press,
         * otherwise the macro gets re-armed on every scan while the key is held
         * -> replayed in a loop (audit M8). */
        if (is_new)
            pending_macro_idx = idx;
    } else {
        /* Hold: inject keycodes + mods into current report while key is held */
        for (int s = 0; s < MACRO_MAX_STEPS && steps[s].keycode != 0; s++) {
            for (uint8_t i = 0; i < 6; i++) {
                if (keycodes[i] == 0) { keycodes[i] = steps[s].keycode; break; }
            }
            macro_hold_mods |= steps[s].modifier;
        }
    }
}

/* Check if a macro sequence is pending */
bool key_processor_has_pending_macro(void)
{
    return pending_macro_idx >= 0;
}

/* Get and clear the pending macro index */
/* Modifiers to OR into the HID report's modifier byte (carried outside keycodes[], M7). */
uint8_t key_processor_report_mods(void)
{
    return report_mods;
}

int16_t key_processor_consume_macro(void)
{
    int16_t idx = pending_macro_idx;
    pending_macro_idx = -1;
    return idx;
}

/* ── Advanced keycode processing ─────────────────────────────────── */

static bool is_advanced_keycode(uint16_t kc)
{
    if (kc <= 0xFF) return false;
    if (kc >= MO_L0 && kc <= TO_L9) return false;
    if (kc >= MACRO_1 && kc <= MACRO_20) return false;
    if (kc >= K_BT_NEXT && kc <= BT_TOGGLE) return false; /* all BT keycodes: 0x2900..0x2F00 */
    return true;
}

static uint8_t process_advanced_key(uint16_t kc, uint8_t row, uint8_t col)
{
    /* Modified Key: the base key goes into keycodes[] like a normal
     * key, the mod into the modifier byte — never into keycodes[], where it
     * would steal a slot (bug M7, bffdf4ec). No timer: it's not MT, a
     * tap gives the symbol right away. It also bypasses the key
     * override, which only sees the plain-key path: an MK is a final
     * key, not a combination to reinterpret (decision 3). */
    if (K_IS_MK(kc)) {
        mk_mods |= K_MK_MOD(kc);
        return K_MK_KEY(kc);
    }
    if (K_IS_LT(kc) || K_IS_MT(kc) || K_IS_OSM(kc)) {
        tap_hold_on_press(kc, row, col);
        return 0;
    }
    if (K_IS_TD(kc)) {
        tap_dance_on_press(K_TD_INDEX(kc), row, col);
        return 0;
    }
    if (K_IS_OSL(kc))      { osl_arm(K_OSL_LAYER(kc)); return 0; }
    if (kc == K_CAPS_WORD) { caps_word_toggle(); return 0; }
    if (kc == K_REPEAT)    {
        /* After "!", Repeat gives back "!" and not "1": the mod recorded
         * with the last key comes back with it (decision 4). */
        mk_mods |= repeat_key_get_mods();
        return repeat_key_get();
    }
    if (kc == K_LEADER)    { leader_start(); return 0; }
    if (kc == K_AUTO_SHIFT_TOGGLE) { return 0; } /* deprecated, kept for compat */
    if (kc == K_GESC) {
        /* Check if any Shift/GUI is in current keycodes OR tap_hold mods */
        uint8_t mods = tap_hold_get_active_mods();
        for (uint8_t i = 0; i < 6; i++) {
            if (keycodes[i] >= 0xE0 && keycodes[i] <= 0xE7)
                mods |= (1 << (keycodes[i] - 0xE0));
        }
        return grave_esc_resolve(mods);
    }
    /* is_new_press gate: a held K_SEC_CONFIRM must NOT re-authorize on every
     * scan cycle (else one physical press authorizes N chained UIF ops — a
     * host could chain sign+decrypt+auth on a single hold). One tap = one
     * authorization, like the K_TAMA_* actions below. (Pentest 2026-06-25.) */
    if (kc == K_SEC_CONFIRM) {
        /* Left half only (Mae, 2026-09-29): a remote column arrived over the
         * unauthenticated inter-half radio — it confirms nothing. Then a chest
         * op pending takes the press; otherwise the local gate. */
        if (is_new_press(row, col) && sec_confirm_from_local(col, SEC_CONFIRM_LOCAL_COLS, KEYMAP_COLS)
            && !chest_gate_press()) sec_confirm_authorize();
        return 0;
    }
    /* Left half only, like K_SEC_CONFIRM (security scan 2026-12-18, F24): a
     * remote column arrives over the unauthenticated radio, and the mode
     * decides what the chest exposes to the host (storage, PGP keys). */
    if (kc == K_CHEST_NEXT) {
        if (is_new_press(row, col) && sec_confirm_from_local(col, SEC_CONFIRM_LOCAL_COLS, KEYMAP_COLS))
            chest_gate_mode_next();
        return 0;
    }
    /* Not left-only: browsing the accounts and asking for a code carry no
     * authority by themselves (only K_SEC_CONFIRM arms/authorizes) — Mae,
     * 2026-09-29. During a prompt PREV/NEXT cancel it instead (a cancel can
     * only refuse, contract §5) — chest_gate_oath_key decides. */
    if (kc == K_OATH_PREV) { if (is_new_press(row, col)) chest_gate_oath_key(-1); return 0; }
    if (kc == K_OATH_NEXT) { if (is_new_press(row, col)) chest_gate_oath_key(1); return 0; }
    if (kc == K_OATH_CODE) {
        /* A request from either half; TYPING a visible code is left-only, by
         * the same rule as K_SEC_CONFIRM (Mae, 2026-10-01). */
        if (is_new_press(row, col))
            chest_gate_oath_code(sec_confirm_from_local(col, SEC_CONFIRM_LOCAL_COLS, KEYMAP_COLS));
        return 0;
    }
    if (kc == K_LAYER_LOCK){ layer_lock_toggle(); return 0; }
    if (kc == K_DISP_NEXT) { if (is_new_press(row, col)) km_post_display_next(); return 0; }
    /* K_TAMA_* (0x3500-0x3800): keycodes kept (shared with KaSe_soft) but
     * with no effect — the tamagotchi has been removed. They fall through to return 0. */
    return 0;
}

/* ── Release detection for tap/hold ──────────────────────────────── */

static bool is_new_press(uint8_t row, uint8_t col)
{
    for (int i = 0; i < 6; i++) {
        if (prev_press_row[i] == row && prev_press_col[i] == col)
            return false;
    }
    return true;
}

static void detect_releases(void)
{
    for (int i = 0; i < 6; i++) {
        if (prev_press_row[i] == INVALID_KEY_POS) continue;
        bool still_pressed = false;
        for (int j = 0; j < 6; j++) {
            if (current_press_row[j] == prev_press_row[i] &&
                current_press_col[j] == prev_press_col[i]) {
                still_pressed = true;
                break;
            }
        }
        if (!still_pressed) {
            tap_hold_on_release(prev_press_row[i], prev_press_col[i]);
            tap_dance_on_release(prev_press_row[i], prev_press_col[i]);
        }
    }
}

/* ── Main report builder ─────────────────────────────────────────── */

void build_keycode_report(void)
{
    tap_injected_slots = 0;
    macro_hold_mods = 0;
    mk_mods = 0;
    memset(mk_slot_mods, 0, sizeof(mk_slot_mods));

    /* Step 1: detect releases and resolve pending tap/holds */
    detect_releases();

    /* Step 2: first pass — resolve MO layers so active_layer is correct for
     * all keys. Read every key from the layer active at the START of this
     * cycle (base_layer) so the result does not depend on the iteration order
     * of simultaneously-pressed MO keys. */
    uint8_t base_layer = current_layout;
    for (uint8_t i = 0; i < 6; i++) {
        if (current_press_col[i] == INVALID_KEY_POS) continue;
        /* The held changer already did its job. Read again from its own layer,
         * the same MO/LM there would overwrite last_layer with the target
         * layer, and the release at step 10 would never fire. */
        if (current_press_row[i] == current_row_layer_changer &&
            current_press_col[i] == current_col_layer_changer) continue;
        uint16_t kc = keymaps[base_layer][current_press_row[i]][current_press_col[i]];
        apply_momentary_layer(kc, i);
    }

    /* Step 3: determine active layer */
    uint8_t active_layer = current_layout;
    int8_t lt_layer = tap_hold_get_active_layer();
    if (lt_layer >= 0) active_layer = (uint8_t)lt_layer;
    int8_t osl_layer = osl_get_layer();
    if (osl_layer >= 0) active_layer = (uint8_t)osl_layer;

    uint8_t th_mods = tap_hold_get_active_mods();
    bool has_normal_press = false;

    /* Physical modifiers held (Shift/Ctrl/… encoded 0xE0-0xE7 in the keymap)
     * — key overrides must see the real combination, not just th_mods. */
    uint8_t physical_mods = 0;
    for (uint8_t i = 0; i < 6; i++) {
        if (current_press_col[i] == INVALID_KEY_POS) continue;
        uint16_t mkc = keymaps[layer_for_key(current_press_row[i], current_press_col[i], active_layer)]
                              [current_press_row[i]][current_press_col[i]];
        if (mkc >= 0xE0 && mkc <= 0xE7)
            physical_mods |= (uint8_t)(1u << (mkc - 0xE0));
    }
    uint8_t override_add_mods = 0;       /* result_mod of triggered overrides */
    uint8_t override_suppress_mods = 0;  /* trigger_mod to remove from the report */

    /* Step 4: process each pressed key */
    for (uint8_t i = 0; i < 6; i++) {
        if (current_press_col[i] == INVALID_KEY_POS) {
            keycodes[i] = 0;
            extra_keycodes[i] = 0;
            continue;
        }

        uint8_t row = current_press_row[i];
        uint8_t col = current_press_col[i];
        uint16_t kc = keymaps[layer_for_key(row, col, active_layer)][row][col];   /* latched at press */

        /* This slot is rebuilt from scratch: we clear it BEFORE filling it.
         * Without this, an absorbed key (layer changer, held tap-hold,
         * deferred combo, leader…) left keycodes[i] at its value from the
         * previous cycle. Invisible as long as each slot kept the same
         * type of key — but remote fusion REPACKS the slots, and on the
         * release of a local key the remote MO would slide onto a slot that
         * held a character, which it then inherited. Bug "the key does not
         * release under a held remote MO", 2026-09-12. Every emitting branch overwrites this zero. */
        keycodes[i] = 0;
        extra_keycodes[i] = 0;

        /* Check tap/hold resolved state */
        bool is_hold = false;
        tap_hold_get_resolved(row, col, &is_hold);
        if (is_hold) {
            extra_keycodes[i] = kc;
            continue;
        }

        /* Advanced keycodes (LT, MT, OSM, OSL, CapsWord, Repeat) */
        if (is_advanced_keycode(kc)) {
            uint8_t hid_kc = process_advanced_key(kc, row, col);
            if (hid_kc != 0) {
                keycodes[i] = hid_kc;
                if (K_IS_MK(kc)) mk_slot_mods[i] = K_MK_MOD(kc);
                has_normal_press = true;
            } else {
                extra_keycodes[i] = kc;
            }
            continue;
        }

        /* Leader mode: absorb normal keycodes into sequence */
        if (leader_is_active() && kc <= 0xFF && kc != 0) {
            if (is_new_press(row, col))
                leader_feed((uint8_t)kc);
            extra_keycodes[i] = kc;
            continue;
        }

        /* Legacy: macros, BT, internal functions (MO/TO already resolved in first pass) */
        detect_internal_function(kc);
        expand_macro(kc, is_new_press(row, col));

        if (current_row_layer_changer == row && current_col_layer_changer == col) {
            /* Layer changer key — absorbed */
        } else {
            if (kc == K_NO)
                kc = keymaps[last_layer][row][col];
            if (kc > 0xFF) {
                extra_keycodes[i] = kc;
            } else {
                /* Key override: replaces the mod+key combo (physical mods included) */
                uint8_t override_mod = 0, trigger_mod = 0;
                uint8_t override_kc = key_override_check(
                    (uint8_t)kc, (uint8_t)(th_mods | physical_mods),
                    &override_mod, &trigger_mod);
                if (override_kc != 0) {
                    kc = override_kc;
                    override_add_mods |= override_mod;
                    override_suppress_mods |= trigger_mod;
                }

                /* Combo deferral: hold back combo candidate keys */
                if (is_new_press(row, col) && combo_should_defer(row, col)) {
                    combo_defer_key(row, col, (uint8_t)kc);
                    extra_keycodes[i] = kc; /* track as held, not in HID report */
                    continue;
                }
                if (combo_is_suppressed(row, col)) {
                    extra_keycodes[i] = kc; /* deferred or active combo, don't emit */
                    continue;
                }

                keycodes[i] = kc;
                has_normal_press = true;
            }
        }
    }

    /* Step 4: interrupt pending tap/holds + track WPM */
    if (has_normal_press) {
        tap_hold_interrupt();
        wpm_record_keypress();
        /* Re-read mods: tap_hold_interrupt() may have just activated a MT hold */
        th_mods = tap_hold_get_active_mods();
        /* An LT just resolved as a HOLD because of a key pressed THIS cycle: that
         * key belongs to the LT layer ("hold on other key press"), not to the
         * base layer it was read from — before the latch it typed the base
         * character once, then switched. Re-latch this cycle's new presses on
         * the LT layer and re-resolve the plain keycodes already in the report;
         * anything that is not a plain HID code is absorbed this cycle and
         * resolves fully next cycle from the latched layer.
         *
         * Except K_IS_SEC (I2, review 2026-09-29): K_SEC_CONFIRM/K_CHEST_NEXT/
         * K_OATH_* gate their action on is_new_press(row,col), which is only
         * ever true on THIS cycle (prev_press_row/col latch at Step 11, below
         * this loop) — "resolves fully next cycle" does not hold for them,
         * next cycle is_new_press is already false and the action never
         * fires, forever (found via K_OATH_NEXT under a held LT). Call
         * process_advanced_key() here, in the one cycle its is_new_press gate
         * is still open, instead of silently zeroing the slot. */
        int8_t lt_after = tap_hold_get_active_layer();
        if (lt_after >= 0 && lt_after != lt_layer) {
            for (uint8_t i = 0; i < 6; i++) {
                uint8_t row = current_press_row[i], col = current_press_col[i];
                if (col == INVALID_KEY_POS || !is_new_press(row, col) || keycodes[i] == 0) continue;
                press_layer[row][col] = (uint8_t)lt_after;
                uint16_t kc2 = keymaps[lt_after][row][col];
                if (kc2 == K_NO) kc2 = keymaps[last_layer][row][col];
                if (K_IS_SEC(kc2)) {
                    (void)process_advanced_key(kc2, row, col);
                    extra_keycodes[i] = kc2;
                    keycodes[i] = 0;
                } else {
                    keycodes[i] = (kc2 != 0 && kc2 <= 0xFF) ? (uint8_t)kc2 : 0;
                }
            }
        }
    }

    /* Key override: remove from the report the trigger modifiers (e.g. the Shift
     * of "Shift+, -> ;") so they don't combine with the result_key. */
    if (override_suppress_mods) {
        for (uint8_t i = 0; i < 6; i++) {
            uint8_t k = keycodes[i];
            if (k >= 0xE0 && k <= 0xE7 &&
                (override_suppress_mods & (uint8_t)(1u << (k - 0xE0))))
                keycodes[i] = 0;
        }
    }

    /* Step 5: apply modifiers (tap/hold + one-shot + LM + macro hold + override).
     * OSM (QMK logic, M5): consumed only on a real keystroke; a cycle
     * with no keystroke (release/idle) leaves the OSM armed for the next
     * keystroke — same guard as the OSL (has_normal_press). */
    /* An LM's release is the last transition: no cycle follows until the next
     * key, so its mod must leave THIS report or it stays stuck on the host.
     * The layer itself is restored at step 10. */
    if (!layer_changer_held()) lm_active_mods = 0;
    uint8_t osm_mods = has_normal_press ? osm_consume() : 0;
    uint8_t extra_mods = th_mods | osm_mods | lm_active_mods | macro_hold_mods | mk_mods;
    extra_mods = (uint8_t)((extra_mods & ~override_suppress_mods) | override_add_mods);

    /* Step 6: caps word + repeat key tracking */
    for (uint8_t i = 0; i < 6; i++) {
        if (keycodes[i] != 0) {
            caps_word_process(&keycodes[i], &extra_mods);
            repeat_key_record_mk(keycodes[i], mk_slot_mods[i]);
        }
    }

    /* Step 7: modifiers are NO LONGER stacked into keycodes[] (where they
     * stole a slot -> a mod lost if all 6 slots were full, M7). They are
     * carried separately and OR'ed into the modifier byte by send_hid_key via
     * key_processor_report_mods(). A standard report = 6 keys + 8 mods. */
    report_mods = extra_mods;

    /* Step 8: inject resolved taps (key already released) */
    {
        uint8_t tap_kc;
        while ((tap_kc = tap_hold_consume_tap()) != 0) {
            bool injected = false;
            for (uint8_t i = 0; i < 6; i++) {
                if (keycodes[i] == 0) {
                    keycodes[i] = tap_kc;
                    tap_injected_slots |= (1 << i);
                    has_normal_press = true;
                    injected = true;
                    break;
                }
            }
            if (!injected)
                ESP_LOGW(TAG, "Tap 0x%02X dropped (all slots full)", tap_kc);
        }
    }

    /* Step 9: check combos (with deferral) */
    combo_process(current_press_row, current_press_col);
    {
        /* Inject combo results */
        uint8_t combo_kc, r1, c1, r2, c2;
        while ((combo_kc = combo_consume(&r1, &c1, &r2, &c2)) != 0) {
            for (uint8_t i = 0; i < 6; i++) {
                if (keycodes[i] == 0) {
                    keycodes[i] = combo_kc;
                    has_normal_press = true;
                    break;
                }
            }
        }
        /* Inject expired deferred keys (no combo matched within timeout) */
        uint8_t exp_kc;
        while ((exp_kc = combo_consume_expired()) != 0) {
            for (uint8_t i = 0; i < 6; i++) {
                if (keycodes[i] == 0) {
                    keycodes[i] = exp_kc;
                    has_normal_press = true;
                    break;
                }
            }
        }
    }

    /* Step 10: consume one-shot layer after a real keypress */
    if (osl_layer >= 0 && has_normal_press)
        osl_consume();

    /* Step 10: check if momentary layer key was released */
    if (current_layout != last_layer) {
        if (!layer_changer_held()) {
            current_layout = last_layer;
            lm_active_mods = 0;
            layer_changed();
            current_col_layer_changer = INVALID_KEY_POS;
            current_row_layer_changer = INVALID_KEY_POS;
        }
    }

    /* Step 11: save state for next cycle */
    for (uint8_t i = 0; i < 6; i++) {
        prev_press_row[i] = current_press_row[i];
        prev_press_col[i] = current_press_col[i];
    }
}

void process_matrix_changes(void)
{
    if (keypress_internal_function == 0) return;

    bool still_held = false;
    for (uint8_t i = 0; i < 6; i++) {
        if (extra_keycodes[i] == keypress_internal_function) {
            still_held = true;
            extra_keycodes[i] = 0;
            break;
        }
    }

    if (!still_held) {
        dispatch_internal_function();
        apply_toggle_layer(keypress_internal_function);
        keypress_internal_function = 0;
    }
}

bool key_processor_has_tap(void)       { return tap_injected_slots != 0; }

void key_processor_clear_taps(void)
{
    for (uint8_t i = 0; i < 6; i++) {
        if (tap_injected_slots & (1 << i))
            keycodes[i] = 0;
    }
    tap_injected_slots = 0;
}
