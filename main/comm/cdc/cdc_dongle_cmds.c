/*
 * cdc_dongle_cmds.c — CDC binary commands specific to the dongle role.
 *
 * Compiled only when CONFIG_KASE_DEVICE_ROLE_DONGLE=y. Registers a second
 * command table with the binary protocol parser (the standard table lives in
 * cdc_binary_cmds.c).
 *
 * Commands provided here (see cdc_binary_protocol.h for IDs):
 *   - KS_CMD_RF_STATUS      → 27-byte link snapshot for both halves
 *   - KS_CMD_RF_PAIR_LIST   → 13 bytes: paired_count + mac_left + mac_right
 *   - KS_CMD_RF_PAIR_RESET  → 1 byte: paired_count after reset (always 0)
 *   - KS_CMD_BATTERY        → 14 bytes: dV/soc/charging/age_ms per half
 *   - KS_CMD_RF_TRACE       → 7-byte ack [sub][session u32][remaining_s u16];
 *                             trace batches follow, unsolicited
 *
 * All multi-byte integers are little-endian.
 */

#include "cdc_binary_protocol.h"
#include "rf_rx_task.h"
#include "rf_pairing.h"
#include "dongle_engine.h"   /* fusion: left<->dongle config coherence */
#include "hid_transport.h"   /* USB send counters (RF_STATUS) */
#include "rf_trace_dongle.h"  /* rf-scope: KS_CMD_RF_TRACE */

#include <string.h>
#include <stdint.h>
#include "esp_err.h"

/* From dongle_engine_state.c — battery cache accessor */
extern void dongle_cache_get_battery(uint8_t slot,
                                     uint8_t *batt_dV, uint8_t *soc_pct,
                                     uint8_t *charging, uint32_t *age_ms_out);

/* ── Little-endian packers ──────────────────────────────────────── */
static inline void put_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)( v        & 0xFF);
    p[1] = (uint8_t)((v >>  8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* ── KS_CMD_RF_STATUS ───────────────────────────────────────────────
 * Request: no payload.
 * Response (69 bytes):
 *   [0]    flags         bit0=keyboard link, bit1=mouse link,
 *                        bit2=radio 1 PRESENT, bit3=radio 2 PRESENT,
 *                        bits4-7=rsvd
 *                        (present = the module answered the SPI probe; an
 *                         absent radio will never listen, which no link
 *                         bit could distinguish)
 *   [1]    sig_kbd       rf_signal_q255(link_up,age,link_q) — 0..255, 0=down;
 *                        the keyboard SLOT, both halves together
 *   [2]    sig_mouse     idem for the mouse slot, NOT the right half
 *   [3..6]   age_kbd     u32 LE ms since the last keyboard packet
 *   [7..10]  age_mouse   idem for the mouse
 *   [11..14] pkt_rx_kbd  u32 LE accepted keyboard packets
 *   [15..18] pkt_rx_mouse idem for the mouse
 *   [19..22] pkt_dup_kbd u32 LE rejected keyboard duplicates
 *   [23..26] pkt_dup_mouse idem for the mouse
 *   [27..30] transitions_ecrasees u32 LE (fusion): frames that changed a
 *            half's state before the engine had played the previous change
 *            — each one is a tap potentially lost or merged.
 *            0 outside fusion.
 *   [31..34] gap_moteur_max_ms u32 LE (fusion): longest gap between two
 *            engine rounds since the last read (reset to 0). A 70 ms tap is
 *            only overwritten if the engine slept for 70 ms.
 *   [35..36] kb_usb_ok u16 LE, [37..38] kb_usb_refuses u16 LE: USB keyboard
 *            reports sent / refused (silent access point);
 *   [39..40] reprises u16 LE, [41..42] reprises_ratees u16 LE: bus suspended
 *            on send -> remote wake requested / still suspended 100 ms later.
 *   [51..54] age_left_ms, [55..58] age_right_ms u32 LE: since that half's last
 *            frame, 0xFFFFFFFF = not seen since boot;
 *   [59..62] frames_left, [63..66] frames_right u32 LE: its accepted frames;
 *   [67] link_q_left, [68] link_q_right: retransmission % it last reported,
 *            0xFF = no STATUS yet.
 */
static void bin_cmd_rf_status(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    (void)p; (void)l;

    rf_link_status_t st;
    rf_rx_get_status(&st);

    uint8_t buf[69];
    buf[0] = (uint8_t)((st.link_kbd             ? 0x01 : 0) |
                       (st.link_mouse           ? 0x02 : 0) |
                       (st.radio_kbd_present    ? 0x04 : 0) |
                       (st.radio_mouse_present  ? 0x08 : 0));
    buf[1] = rf_signal_q255(st.link_kbd,   st.age_kbd_ms,   st.link_q_kbd);
    buf[2] = rf_signal_q255(st.link_mouse, st.age_mouse_ms, st.link_q_mouse);
    put_u32_le(&buf[3],  st.age_kbd_ms);
    put_u32_le(&buf[7],  st.age_mouse_ms);
    put_u32_le(&buf[11], st.pkt_rx_kbd);
    put_u32_le(&buf[15], st.pkt_rx_mouse);
    put_u32_le(&buf[19], st.pkt_dup_kbd);
    put_u32_le(&buf[23], st.pkt_dup_mouse);
#if CONFIG_KASE_DONGLE_FUSION
    put_u32_le(&buf[27], dongle_engine_transitions_ecrasees());
    put_u32_le(&buf[31], dongle_engine_gap_max_ms());
#else
    put_u32_le(&buf[27], 0);
    put_u32_le(&buf[31], 0);
#endif
    {
        uint32_t ok, ref, rep, rat;
        hid_transport_stats(&ok, &ref, &rep, &rat);
        put_u16_le(&buf[35], (uint16_t)(ok  > 0xFFFF ? 0xFFFF : ok));
        put_u16_le(&buf[37], (uint16_t)(ref > 0xFFFF ? 0xFFFF : ref));
        put_u16_le(&buf[39], (uint16_t)(rep > 0xFFFF ? 0xFFFF : rep));
        put_u16_le(&buf[41], (uint16_t)(rat > 0xFFFF ? 0xFFFF : rat));
    }
#if CONFIG_KASE_DONGLE_FUSION
    put_u32_le(&buf[43], dongle_engine_reappuis());
    { uint8_t h, k; uint16_t d; dongle_engine_dernier_reappui(&h, &k, &d);
      buf[47] = h; buf[48] = k; put_u16_le(&buf[49], d); }
#else
    put_u32_le(&buf[43], 0);
    buf[47] = buf[48] = 0; put_u16_le(&buf[49], 0);
#endif
    put_u32_le(&buf[51], st.age_half_ms[0]);
    put_u32_le(&buf[55], st.age_half_ms[1]);
    put_u32_le(&buf[59], st.frames_half[0]);
    put_u32_le(&buf[63], st.frames_half[1]);
    buf[67] = st.link_q_half[0];
    buf[68] = st.link_q_half[1];

    ks_respond(cmd, KS_STATUS_OK, buf, sizeof(buf));
}

/* ── KS_CMD_RF_PAIR_LIST ────────────────────────────────────────────
 * Request: no payload.
 * Response (13 bytes):
 *   [0]      paired_count  0..2
 *   [1..6]   mac_left      6 bytes (00:00:00:00:00:00 if not paired)
 *   [7..12]  mac_right     6 bytes (00:00:00:00:00:00 if not paired)
 */
static void bin_cmd_rf_pair_list(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    (void)p; (void)l;

    uint8_t mac_left[6]  = {0};
    uint8_t mac_right[6] = {0};
    uint8_t paired = 0;
    rf_pairing_load_peers_dongle(mac_left, mac_right, &paired);

    uint8_t buf[13];
    buf[0] = paired;
    memcpy(&buf[1], mac_left,  6);
    memcpy(&buf[7], mac_right, 6);

    ks_respond(cmd, KS_STATUS_OK, buf, sizeof(buf));
}

/* ── KS_CMD_RF_PAIR_RESET ───────────────────────────────────────────
 * Request: no payload.
 * Response (1 byte): paired_count after reset (always 0 on success).
 * Clears all pairing state from NVS namespace "rf". The dongle keeps
 * running on the current radio config; new halves can be paired via
 * KS_CMD_RF_PAIR_START. Existing halves will time out their heartbeat
 * but cannot reconnect until they re-pair. */
static void bin_cmd_rf_pair_reset(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    (void)p; (void)l;

    /* The error code is carried back in the payload: without a console, a
     * bare KS_STATUS_ERR_UNKNOWN says nothing about what the NVS is
     * complaining about. Observed at the bench on 2026-08-26 — this command
     * was failing, the dongle recorded no pairing, and there was no way to
     * know why from the outside. */
    esp_err_t e = rf_pairing_reset_dongle();
    if (e != ESP_OK) {
        uint8_t err[4];
        put_u32_le(err, (uint32_t)e);
        ks_respond(cmd, KS_STATUS_ERR_UNKNOWN, err, sizeof(err));
        return;
    }
    uint8_t paired = 0;
    ks_respond(cmd, KS_STATUS_OK, &paired, 1);
}

/* ── KS_CMD_BATTERY ─────────────────────────────────────────────────
 * Request: no payload.
 * Response (14 bytes): two records, slot 0=LEFT then slot 1=RIGHT.
 *   per slot (7 bytes):
 *     [0]    batt_dV      voltage × 10 (0xFF = never reported)
 *     [1]    soc_pct      0..100 (0xFF = unknown)
 *     [2]    charging     0=no, 1=yes (0xFF = unknown)
 *     [3..6] age_ms       u32 LE ms since the sample was received
 *                          (0xFFFFFFFF = never received)
 *
 * The controller should treat any 0xFF in the first three fields, or
 * age_ms above ~30 s, as "stale". Halves emit battery only when the
 * value changes (rate-limited), so age can grow legitimately. */
static void bin_cmd_battery(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    (void)p; (void)l;

    uint8_t buf[14];
    for (uint8_t slot = 0; slot < 2; slot++) {
        uint8_t  dV, soc, chg;
        uint32_t age;
        dongle_cache_get_battery(slot, &dV, &soc, &chg, &age);
        uint8_t *r = &buf[slot * 7];
        r[0] = dV;
        r[1] = soc;
        r[2] = chg;
        put_u32_le(&r[3], age);
    }
    ks_respond(cmd, KS_STATUS_OK, buf, sizeof(buf));
}

/* ── KS_CMD_CONFIG_COHERENCE ────────────────────────────────────────
 * Sync safeguard (fusion): wirelessly, the dongle types with ITS OWN keymap. If
 * it diverges from the one set on the left half, it silently types something else.
 * The left half announces its fingerprint over RF (STATUS/config_fp); the dongle
 * compares it and exposes it here to the controller, which can warn the user.
 * Request: no payload.
 * Response (13 bytes):
 *   [0..3]   own_fp   u32 LE — fingerprint of the dongle's keymap (0 = outside fusion)
 *   [4..7]   left_fp  u32 LE — last fingerprint announced by the left half (0 = never)
 *   [8..11]  age_ms   u32 LE — age of the announcement (0xFFFFFFFF = never)
 *   [12]     match    u8 — 1 = coherent (equal and non-zero), 0 otherwise
 */
static void bin_cmd_config_coherence(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    (void)p; (void)l;
    uint32_t own = 0, left = 0, age = 0xFFFFFFFFu;
    bool match = false;
#if CONFIG_KASE_DONGLE_FUSION
    dongle_engine_get_coherence(&own, &left, &age, &match);
#endif
    uint8_t buf[13];
    put_u32_le(&buf[0], own);
    put_u32_le(&buf[4], left);
    put_u32_le(&buf[8], age);
    buf[12] = match ? 1 : 0;
    ks_respond(cmd, KS_STATUS_OK, buf, sizeof(buf));
}

/* ── KS_CMD_RF_TRACE (rf-scope) ─────────────────────────────────────
 * Request: [0x00] stop | [0x01] start, default 600 s | [0x01][duration_s:u16 LE]
 * (0 = default). A start while on restarts with the new duration.
 * Response: KR with the 7-byte ack [sub][session u32 LE][remaining_s u16 LE]
 * (rf_trace_ctl.h). While on, unsolicited KR frames of the same command carry
 * record batches (rf_trace.h, payload >= 16 bytes), from the CDC task's pump.
 * ERR_INVALID: malformed payload. ERR_UNKNOWN: no radio, no rx task (errors
 * carry no payload). */
static void bin_cmd_rf_trace(uint8_t cmd, const uint8_t *p, uint16_t l)
{
    rf_trace_ctl_cmd_t c;
    if (rf_trace_ctl_parse(p, l, &c) != RF_TRACE_CTL_OK) {
        ks_respond_err(cmd, KS_STATUS_ERR_INVALID);
        return;
    }
    uint32_t session = 0; uint16_t remaining = 0;
    if (!rf_trace_dongle_request(&c, &session, &remaining)) {
        ks_respond_err(cmd, KS_STATUS_ERR_UNKNOWN);
        return;
    }
    uint8_t ack[RF_TRACE_ACK_LEN];
    size_t n = rf_trace_ack_encode(ack, sizeof ack, c.start ? RF_TRACE_SUB_START : RF_TRACE_SUB_STOP,
                                   session, remaining);
    ks_respond(cmd, KS_STATUS_OK, ack, (uint16_t)n);
}

/* ── Command table + init ──────────────────────────────────────── */

static const ks_bin_cmd_entry_t dongle_cmd_table[] = {
    { KS_CMD_RF_STATUS,        bin_cmd_rf_status        },
    { KS_CMD_RF_PAIR_LIST,     bin_cmd_rf_pair_list     },
    { KS_CMD_RF_PAIR_RESET,    bin_cmd_rf_pair_reset    },
    { KS_CMD_BATTERY,          bin_cmd_battery          },
    { KS_CMD_CONFIG_COHERENCE, bin_cmd_config_coherence },
    { KS_CMD_RF_TRACE,         bin_cmd_rf_trace         },
};

void cdc_dongle_cmds_init(void)
{
    ks_register_binary_commands(dongle_cmd_table,
                                sizeof(dongle_cmd_table) / sizeof(dongle_cmd_table[0]));
}

/* Silence unused warnings on the put_u16_le helper — reserved for future cmds. */
static inline void __attribute__((unused)) cdc_dongle_keep_helpers(void)
{
    uint8_t tmp[2]; put_u16_le(tmp, 0);
}
