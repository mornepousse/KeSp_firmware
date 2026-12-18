/* Keystroke statistics and bigram tracking with NVS persistence.
   Reusable — depends only on keyboard_config.h for matrix dimensions. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "keyboard_config.h"

/* key_stats_total stays declared on every role: the CDC monitor exposes it,
 * and the dongle keeps it at zero (comm/rf/dongle_state.c) rather than
 * amputating the frame format. */
extern uint32_t key_stats_total;

/* Neither the dongle nor the mouse has a matrix: no keymap, no per-position
 * statistics, no matrix state. Declaring these symbols for them would force
 * their board to invent dimensions — which their board.h does not do. */
#if !CONFIG_KASE_NO_KEYMAP_ENGINE
/* Columns counted: the scanned matrix, unless the board counts more (the
 * dongle sees both halves through the engine, boards/kase_dongle/board.h). */
#ifndef KEY_STATS_COLS
#define KEY_STATS_COLS MATRIX_COLS
#endif

/* Key press counts per position */
extern uint32_t key_stats[MATRIX_ROWS][KEY_STATS_COLS];

/* Sequential key pair (bigram) counts */
#define NUM_KEYS (MATRIX_ROWS * KEY_STATS_COLS)
extern uint16_t bigram_stats[NUM_KEYS][NUM_KEYS];
extern uint32_t bigram_total;
#endif

/* Record a new keypress at (row, col) — updates stats + bigrams */
void key_stats_record_press(uint8_t row, uint8_t col);

/* Query */
uint32_t get_key_stats_val(uint8_t row, uint8_t col);
uint32_t get_key_stats_max(void);
uint16_t get_bigram_stats_max(void);

/* Reset */
void reset_key_stats(void);
void reset_bigram_stats(void);

/* NVS persistence */
void save_key_stats(void);
void load_key_stats(void);
void save_bigram_stats(void);
void load_bigram_stats(void);
void key_stats_check_save(void);

/* Saving between keystrokes, for a device that must not stall while typing (the
 * dongle: an NVS write stops the cache, so the radio task and the engine).
 * Pure rule, then its application; idle_ms = time since the last keystroke. */
#define KEY_STATS_IDLE_SAVE_MS 10000u
#ifndef KEY_STATS_SAVE_INTERVAL_MS
#define KEY_STATS_SAVE_INTERVAL_MS 60000
#endif
bool key_stats_idle_save_due(uint32_t unsaved, uint32_t idle_ms, uint32_t since_save_ms);
void key_stats_save_when_idle(uint32_t idle_ms);
