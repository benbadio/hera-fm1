/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdint.h>

/* HERA: a J-6-style chord groovebox for the M-VAVE FM-1 (chord sets, phrase styles, a 64-pattern step
 * sequencer, a Juno-style synth). Juno's Greek counterpart is Hera.
 *
 * One translation unit: platform.c (the Felucca / Dinghy platform: USB, MIDI, keys, screen, updates), the
 * engine (firmware/src/j6: chord, phrase, sequencer, synth, glue; host-tested in tests/j6), the screen
 * (hera_ui.c) and this file: the FM-1 controls, storage and the main loop.
 *
 *   PLAY        tap: play / stop          hold 0.6 s: full stop (all sound off)    GLO+PLAY: play from step
 *   REC         record                    SEL tap: CHORD on/off   hold (or GLO+SEL): the chord map
 *   ARP tap     STYLE (phrase) on/off     hold: the phrase page    ENV: HOLD (in step edit: tie)
 *   HOME        play page   SEQ: sequencer, again: patterns   LFO: sounds   FX: effects   EDIT: settings
 *   SAVE        write the pattern (GLO+SAVE: all)                OCT -/+: octave (GLO: key; sequencer: page)
 *   K1..K4      filter, envelope, delay, reverb (GLO: resonance, attack, delay time, reverb time)
 *   SELECT      style 1..9     ALGORITHM: variation 1..12    PRESETS: tempo, or what the page browses
 *   keys        notes / chords; on the sequencer page the white keys pick steps
 * Owner decisions: docs/J6_DECISIONS.md. */
#ifndef APP_NAME
#define APP_NAME "HERA"
#endif
#ifndef FELUCCA_ID
#define FELUCCA_ID "FM-1_4310100"
#endif

/* storage: 66 sectors of 4 KiB in Felucca's data area (patterns 0..63, globals, user chord sets) */
#define APP_STORE_LO 0x00097000u
#define APP_STORE_HI (APP_STORE_LO + 66u * 0x1000u)
#if !defined(DINGHY_HOST) && !defined(DINGHY_WEB)
static int hera_sysex(const uint8_t *p, uint32_t n);
#define APP_SYSEX_HOOK hera_sysex
#endif
#include "hera_wordmark.h"
#include "platform.c"

#ifndef DINGHY_HOST
#define J6E_PUBLISH() RING_PUBLISH()
#define J6E_SEQ_SECTION __attribute__((section(".pool")))
#endif

#include "j6/j6_chord.c"
#include "j6/j6_phrase.c"
#include "j6/j6_phrase_held.c"
#include "j6/j6_seq.c"
#include "j6/j6_seq_clock.c"
#include "j6/j6_seq_pattern.c"
#include "j6/j6_synth.c"
#include "j6/j6_synth_fx.c"
#include "j6/j6_synth_sounds.c"
#include "j6/j6_engine.c"
#include "hera_ui.c"

static int16_t hera_fx[J6_FX_MEM_LEN] __attribute__((section(".pool")));

#ifndef DINGHY_HOST
static volatile uint8_t flash_mute_req;   /* 0 = normal, 1 = ramp down, 2 = silent */
static int32_t flash_gain_q12 = 4096;
static void hera_flash_mute(void)
{
    j6_status_t st;
    uint32_t t0;
    j6_engine_status(&st);
    if (!st.voices && st.fx_idle) return;
    t0 = fm1_ms;
    flash_mute_req = 1;
    RING_PUBLISH();
    while (flash_mute_req != 2u && (uint32_t)(fm1_ms - t0) < 20u)
        fm1_wdt_feed();
}
static void hera_flash_unmute(void)
{
    if (flash_mute_req) {
        flash_mute_req = 0;
        RING_PUBLISH();
    }
}
#else
static void hera_flash_mute(void) {}
static void hera_flash_unmute(void) {}
#endif

static void hera_save_globals(void)
{
    hera_flash_mute();
    j6_engine_save_globals();
    hera_flash_unmute();
}

/* ---- audio (the ISR): the engine renders, the scope samples it --------------------------------- */
static void app_audio(int32_t *out, uint32_t n)
{
    uint32_t i, w = scope_w;
#ifndef DINGHY_HOST
    if (flash_mute_req == 2u) {
        flash_gain_q12 = 0;
        return;                           /* platform.c already zeroed out */
    }
#endif
    j6_engine_render(out, n);
#ifndef DINGHY_HOST
    if (flash_mute_req == 1u) {
        int32_t g = flash_gain_q12;
        int32_t step = n ? (g + (int32_t)n - 1) / (int32_t)n : g;
        for (i = 0; i < n; i++) {
            g = g > step ? g - step : 0;
            out[2u * i] = (out[2u * i] * g) >> 12;
            out[2u * i + 1u] = (out[2u * i + 1u] * g) >> 12;
        }
        flash_gain_q12 = 0;
        RING_PUBLISH();
        flash_mute_req = 2;
    } else if (flash_gain_q12 < 4096) {
        int32_t g = flash_gain_q12;
        int32_t step = n ? (4096 - g + (int32_t)n - 1) / (int32_t)n : 4096;
        for (i = 0; i < n; i++) {
            g += step;
            if (g > 4096) g = 4096;
            out[2u * i] = (out[2u * i] * g) >> 12;
            out[2u * i + 1u] = (out[2u * i + 1u] * g) >> 12;
        }
        flash_gain_q12 = g;
    }
#endif
    for (i = 0; i < n; i += 4u) {
        int32_t v = (out[2u * i] + out[2u * i + 1u]) >> 1;
        scope[w] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
        w = w + 1u < SCOPE_N ? w + 1u : 0u;
    }
    scope_w = w;
}

/* ---- storage: one sector per slot: {magic, length, crc32} then the data --------------------------- */
#define HERA_MAGIC 0x41524548u               /* "HERA" */
#ifdef DINGHY_HOST
static uint8_t host_flash[66][4096];
static int hs_read(uint32_t off, void *d, uint32_t n)
{
    uint32_t s = (off - APP_STORE_LO) / 4096u, o = (off - APP_STORE_LO) % 4096u;
    memcpy(d, &host_flash[s][o], n);
    return 0;
}
static int hs_erase(uint32_t off)
{
    memset(host_flash[(off - APP_STORE_LO) / 4096u], 0xFF, 4096u);
    return 0;
}
static int hs_write(uint32_t off, const void *p, uint32_t n)
{
    uint32_t s = (off - APP_STORE_LO) / 4096u, o = (off - APP_STORE_LO) % 4096u;
    memcpy(&host_flash[s][o], p, n);
    return 0;
}
#define flash_ok 1
static uint32_t crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu, k;
    while (n--) {
        c ^= *p++;
        for (k = 0; k < 8u; k++) c = c & 1u ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}
#else
static int hs_read(uint32_t off, void *d, uint32_t n) { return st_read(off, d, n); }
static int hs_erase(uint32_t off)
{
    uint32_t took;
    return fl_erase4k(off, &took);
}
static int hs_write(uint32_t off, const void *p, uint32_t n) { return fl_write(off, p, n); }
#endif

static uint8_t store_tmp[J6_PAT_BYTES + 16u];

static int store_is_ff(const uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        if (p[i] != 0xFFu) return 0;
    return 1;
}

static int store_read(void *ctx, uint32_t slot, uint8_t *buf, uint32_t len)
{
    uint32_t h[3], base = APP_STORE_LO + slot * 0x1000u, rec = (12u + len + 3u) & ~3u, pos;
    int found = 0;
    (void)ctx;
    if (!flash_ok || slot > J6_SLOT_USER_CHORDS || !len || len > J6_PAT_BYTES || rec > sizeof store_tmp) return -1;
    for (pos = 0; pos + rec <= 4096u; pos += rec) {
        if (hs_read(base + pos, h, sizeof h)) return found ? 0 : -1;
        if (h[0] == 0xFFFFFFFFu && h[1] == 0xFFFFFFFFu && h[2] == 0xFFFFFFFFu) break;
        if (h[0] == HERA_MAGIC && h[1] == len &&
            hs_read(base + pos + sizeof h, store_tmp, len) == 0 &&
            crc32(store_tmp, len) == h[2]) {
            memcpy(buf, store_tmp, len);
            found = 1;
        }
    }
    return found ? 0 : -1;
}
static int store_write(void *ctx, uint32_t slot, const uint8_t *buf, uint32_t len)
{
    uint32_t h[3], base = APP_STORE_LO + slot * 0x1000u, rec = (12u + len + 3u) & ~3u, pos;
    uint32_t crc, last_pos = 4096u, last_crc = 0, next_pos = 0;
    int rc;
    (void)ctx;
    if (!flash_ok || slot > J6_SLOT_USER_CHORDS || !len || len > J6_PAT_BYTES || rec > sizeof store_tmp) return -1;
#ifndef DINGHY_HOST
    fm1_wdt_feed();
#endif
    crc = crc32(buf, len);
    for (pos = 0; pos + rec <= 4096u; pos += rec) {
        if (hs_read(base + pos, h, sizeof h)) break;
        if (h[0] == 0xFFFFFFFFu && h[1] == 0xFFFFFFFFu && h[2] == 0xFFFFFFFFu) break;
        if (h[0] == HERA_MAGIC && h[1] == len) {
            last_pos = pos;
            last_crc = h[2];
        }
        next_pos = pos + rec;
    }
    /* Already stored with identical contents: avoid unnecessary flash wear and erase latency. */
    if (last_pos < 4096u && last_crc == crc &&
        hs_read(base + last_pos + sizeof h, store_tmp, len) == 0 &&
        memcmp(store_tmp, buf, len) == 0)
        return 0;
    /* Append into the next erased slot when available; erase the sector only when full or dirty. */
    if (next_pos + rec > 4096u || hs_read(base + next_pos, store_tmp, rec) != 0 || !store_is_ff(store_tmp, rec)) {
        if ((rc = hs_erase(base)) != 0) return rc;
#ifndef DINGHY_HOST
        fm1_wdt_feed();
#endif
        next_pos = 0;
    }
    h[0] = HERA_MAGIC;
    h[1] = len;
    h[2] = crc;
    if ((rc = hs_write(base + next_pos + sizeof h, buf, len)) != 0) return rc;
    return hs_write(base + next_pos, h, sizeof h);   /* the header last: a cut write stays invalid */
}
static const j6_store_t hera_store = {store_read, store_write, NULL};

/* ---- the controls -------------------------------------------------------------------------------- */
#define LONG_MS 600u
#define BTN(b) (1u << (b))
static const int8_t WHITE_STEP[27] = {      /* FM-1 key (0 = F3) -> white key index 0..15, -1 black */
    0, -1, 1, -1, 2, -1, 3, 4, -1, 5, -1, 6, 7, -1, 8, -1, 9, -1, 10, 11, -1, 12, -1, 13, 14, -1, 15};
static uint32_t prev_notes, consumed, btn_t0[14], btn_long;

static int32_t clampi(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

static void set_popup_param(const char *label, uint32_t id)
{
    char b[24];
    h_value(b, id, j6_engine_get(id));
    ui_popup(label, b);
}
static void popup_num(const char *label, int32_t v)
{
    char b[12];
    h_num(b, v);
    ui_popup(label, b);
}

static void settings_move(int32_t d)
{
    int32_t c = ui.set_cursor;
    while (d) {
        int32_t step = d > 0 ? 1 : -1, n = c + step;
        while (n >= 0 && n < (int32_t)SET_N && SET_ITEMS[n].id < 0) n += step;
        if (n < 0 || n >= (int32_t)SET_N) break;
        c = n;
        d -= step;
    }
    ui.set_cursor = (uint8_t)c;
    if (ui.set_cursor < ui.set_top + 1u) ui.set_top = (uint8_t)(ui.set_cursor > 0 ? ui.set_cursor - 1u : 0u);
    if (ui.set_cursor >= ui.set_top + SET_ROWS) ui.set_top = (uint8_t)(ui.set_cursor - SET_ROWS + 1u);
}

static void enc_presets(int32_t d, const j6_status_t *s)
{
    uint32_t pg = ui.page;
    if (pg == PG_SETTINGS) {
        settings_move(d);
    } else if (pg == PG_CHORDS) {
        int32_t cur = j6_engine_get(J6_P_CHORD_SET), v;
        if (ui.glo) {
            if (cur >= (int32_t)J6_CHORD_SETS) v = d > 0 ? 0 : (int32_t)j6_chord_next_genre(J6_CHORD_SETS - 1u, -1);
            else if (d > 0 && cur >= 95) v = (int32_t)J6_CHORD_SETS;   /* jump to User sets */
            else v = (int32_t)j6_chord_next_genre((uint32_t)cur, d);
        } else {
            v = (cur + d + (int32_t)J6_TOTAL_CHORD_SETS * 10) % (int32_t)J6_TOTAL_CHORD_SETS;
        }
        j6_engine_set(J6_P_CHORD_SET, v);
        if (v >= (int32_t)J6_CHORD_SETS) {
            char ub[8];
            ub[0] = 'U';
            ub[1] = (char)('1' + (v - (int32_t)J6_CHORD_SETS));
            ub[2] = 0;
            ui_popup("User set", ub);
        } else if (ui.glo) {
            ui_popup("Genre", j6_chord_genre((uint32_t)v));
        } else {
            popup_num("Chord set", v + 1);
        }
    } else if (pg == PG_SOUNDS) {              /* a sound a detent, GLO a bank */
        j6_engine_set(J6_P_SOUND, clampi(j6_engine_get(J6_P_SOUND) + d * (ui.glo ? 8 : 1), 0, (int32_t)J6_SOUNDS - 1));
    } else if (pg == PG_SOUND_EDIT) {          /* switch DCO / ENV / LFO edit bank */
        ui.snd_bank = (uint8_t)(((int32_t)ui.snd_bank + d + 30) % 3);
    } else if (pg == PG_PATTERNS) {
        if (ui.pat_copy_dst < J6_PATTERNS) {
            ui.pat_copy_dst = (uint8_t)clampi((int32_t)ui.pat_copy_dst + d * (ui.glo ? 8 : 1), 0, (int32_t)J6_PATTERNS - 1);
        } else {
            int32_t q = s->queued != J6_NONE ? (int32_t)s->queued : (int32_t)s->pattern;   /* a pattern a detent, GLO a bank */
            j6_engine_cmd(J6_CMD_PATTERN, clampi(q + d * (ui.glo ? 8 : 1), 0, (int32_t)J6_PATTERNS - 1));
        }
    } else if (pg == PG_SEQ && !ui.glo) {      /* the step: the first turn picks the page's first step */
        int32_t n = s->sel_step != J6_NONE ? clampi((int32_t)s->sel_step + d, 0, (int32_t)J6_STEPS - 1)
                                           : (int32_t)ui.seq_page * 16;
        j6_engine_cmd(J6_CMD_STEP_SELECT, n);
        ui.seq_page = (uint8_t)(n / 16);
    } else {                                   /* tempo: 1 BPM a detent, GLO 0.1 */
        j6_engine_set(J6_P_TEMPO10, j6_engine_get(J6_P_TEMPO10) + d * (ui.glo ? 1 : 10));
        set_popup_param("Tempo", J6_P_TEMPO10);
    }
}

static void encoders(const j6_status_t *s)
{
    int32_t d;
    uint32_t k;
    for (k = 0; k < 4u; k++) {
        if (!(d = fm1_enc_take(ENC_KNOB1 + k))) continue;
        if (ui.page == PG_SETTINGS) {
            if (k == 0u && !is_act(SET_ITEMS[ui.set_cursor].id)) {
                uint32_t id = (uint32_t)SET_ITEMS[ui.set_cursor].id;
                j6_engine_set(id, j6_engine_get(id) + d * set_step(id, ui.glo));
                set_popup_param(SET_ITEMS[ui.set_cursor].label, id);
            }
            continue;
        }
        if (ui.page == PG_SOUND_EDIT) {
            uint32_t row = se_row(), pid = SE_PARAM[row][k];
            int32_t step = (pid == J6_P_HPF || pid == J6_P_CHORUS) ? 1 : 3;
            int32_t mx = (pid == J6_P_HPF || pid == J6_P_CHORUS) ? 3 : 127;
            int32_t v = clampi(j6_engine_get(pid) + d * step, 0, mx);
            j6_engine_set(pid, v);
            popup_num(SE_LABEL[row][k], v);
            continue;
        }
        {
            uint32_t pi = knob_param(k, ui.glo);
            int32_t v = clampi(j6_engine_get(J6_P_KNOB0 + pi) + d * 2, 0, 127);
            j6_engine_set(J6_P_KNOB0 + pi, v);
            popup_num(KNOB_LONG[pi], v);
        }
    }
    if ((d = fm1_enc_take(ENC_SELECT)) != 0) {
        int32_t v = clampi(j6_engine_get(J6_P_STYLE) + d, 1, (int32_t)J6_STYLES);
        j6_engine_set(J6_P_STYLE, v);
        ui_popup("Style", hera_style_name((uint32_t)v));
    }
    if ((d = fm1_enc_take(ENC_ALGORITHM)) != 0) {
        int32_t sty = j6_engine_get(J6_P_STYLE), v = clampi(j6_engine_get(J6_P_VAR) + d, 1, (int32_t)J6_VARS);
        j6_engine_set(J6_P_VAR, v);
        ui_popup("Variation", hera_var_name((uint32_t)(sty >= 1 && sty <= (int32_t)J6_STYLES ? sty : 1), (uint32_t)v));
    }
    if ((d = fm1_enc_take(ENC_PRESETS)) != 0) enc_presets(d, s);
}

/* a white key on a page that uses them for choosing (1 = consumed) */
static uint32_t page_key(uint32_t key, const j6_status_t *s)
{
    int32_t w = WHITE_STEP[key];
    if (ui.page == PG_SEQ) {                   /* the keys play, or enter notes in the selected step */
        if (s->sel_step != J6_NONE && ui.glo) {   /* step tools */
            static const uint8_t TOOL[7] = {J6_CMD_STEP_COPY, J6_CMD_STEP_PASTE, J6_CMD_STEP_INSERT,
                                            J6_CMD_STEP_CLEAR, J6_CMD_PATTERN_DUPL, J6_CMD_STEP_DELETE, J6_CMD_UNDO};
            static const char *const TN[7] = {"Step copied", "Step pasted", "Step inserted", "Step cleared",
                                              "Pattern doubled", "Step deleted", "Undo / Redo"};
            if (w >= 0 && w < 7) {
                j6_engine_cmd(TOOL[w], 0);
                ui_popup(TN[w], "");
            } else if (w == 7) {
                /* GLO + F4: cycle selected step play probability 100 -> 70 -> 50 -> 30 -> 100 % */
                const j6_pattern_t *pat = j6_engine_pattern(s->pattern);
                uint32_t curp = j6_step_prob_pct(&pat->step[s->sel_step]);
                uint32_t nxt = curp >= 100u ? 70u : curp >= 70u ? 50u : curp >= 50u ? 30u : 100u;
                char pb[12];
                j6_step_set_prob((j6_pattern_t *)pat, s->sel_step, nxt);
                h_cat(h_num(pb, (int32_t)nxt), "%");
                ui_popup("Step prob", pb);
            }
            return 1;
        }
        if (s->sel_step == J6_NONE && ui.glo && w >= 0 && w < 7) {
            /* Direct J-6 pattern parameter shortcuts without menu diving */
            if (w == 0 || w == 1) {
                int32_t v = clampi(j6_engine_get(J6_P_LAST) + (w == 1 ? 1 : -1), 1, (int32_t)J6_STEPS);
                j6_engine_set(J6_P_LAST, v);
                popup_num("Last step", v);
            } else if (w == 2 || w == 3) {
                int32_t v = clampi(j6_engine_get(J6_P_BEAT) + (w == 3 ? 1 : -1), 0, J6_BEAT_COUNT - 1);
                j6_engine_set(J6_P_BEAT, v);
                set_popup_param("Step length", J6_P_BEAT);
            } else if (w == 4 || w == 5) {
                int32_t v = clampi(j6_engine_get(J6_P_SHUFFLE) + (w == 5 ? 5 : -5), J6_SHUFFLE_MIN, J6_SHUFFLE_MAX);
                j6_engine_set(J6_P_SHUFFLE, v);
                set_popup_param("Shuffle", J6_P_SHUFFLE);
            } else if (w == 6) {
                j6_engine_cmd(J6_CMD_UNDO, 0);
                ui_popup("Undo / Redo", "");
            }
            return 1;
        }
    } else if (ui.page == PG_PATTERNS && ui.glo && w >= 0 && w < 6) {
        if (w == 0) {                          /* GLO + F3: arm/cancel pattern copy */
            if (ui.pat_copy_dst < J6_PATTERNS) {
                ui.pat_copy_dst = 0xFFu;
                ui_popup("Copy", "cancelled");
            } else {
                ui.pat_copy_dst = (uint8_t)((s->pattern + 1u) % J6_PATTERNS);
                ui_popup("Copy target", "PRESETS + GLO+G3");
            }
        } else if (w == 1) {                   /* GLO + G3: execute pattern copy (SQ-45) */
            if (ui.pat_copy_dst < J6_PATTERNS) {
                char pbuf[8];
                h_pat(pbuf, ui.pat_copy_dst);
                j6_engine_cmd(J6_CMD_PATTERN_COPY, (int32_t)ui.pat_copy_dst);
                ui.pat_copy_dst = 0xFFu;
                ui_popup("Copied to", pbuf);
            }
        } else if (w == 2) {                   /* GLO + A3: append current pattern to song chain */
            char pbuf[8];
            h_pat(pbuf, s->pattern);
            if (j6_engine_chain_add(s->pattern, 1u) > 0) ui_popup("Chain +", pbuf);
            else ui_popup("Chain", "full (16 max)");
        } else if (w == 3) {                   /* GLO + B3: pop last chain entry */
            j6_engine_chain_pop();
            ui_popup("Chain", "removed last");
        } else if (w == 4) {                   /* GLO + C4: toggle chain mode */
            uint32_t next = !j6_engine_chain_on();
            j6_engine_chain_enable(next);
            ui_popup("Song chain", j6_engine_chain_on() ? "on" : "off");
        } else if (w == 5) {                   /* GLO + D4: clear chain */
            j6_engine_chain_clear();
            ui_popup("Song chain", "cleared");
        }
        return 1;
    }
    return 0;                                  /* every other page: keys play, so you hear what you pick */
}

static void keys(const j6_status_t *s)
{
    uint32_t now = fm1_in.notes, ch = now ^ prev_notes, k;
    for (k = 0; k < 27u; k++) {
        uint32_t bit = 1u << k;
        if (!(ch & bit)) continue;
        if (now & bit) {
            if (page_key(k, s)) {
                consumed |= bit;
                continue;
            }
            j6_engine_key((int32_t)k + J6_KEY_MIN, 1);
        } else {
            if (consumed & bit) {
                consumed &= ~bit;
                continue;
            }
            j6_engine_key((int32_t)k + J6_KEY_MIN, 0);
        }
    }
    prev_notes = now;
}

static void buttons(const j6_status_t *s)
{
    uint32_t rel = 0, pr = fm1_input_edges(&rel), held = fm1_in.buttons, b;
    ui.glo = (held & BTN(BTN_GLO)) ? 1u : 0u;
    for (b = 0; b < 14u; b++)
        if (pr & BTN(b)) btn_t0[b] = fm1_ms, btn_long &= ~BTN(b);
    /* long presses fire while held */
    if ((held & BTN(BTN_PLAY)) && !(btn_long & BTN(BTN_PLAY)) && fm1_ms - btn_t0[BTN_PLAY] >= LONG_MS && !ui.glo) {
        btn_long |= BTN(BTN_PLAY);
        j6_engine_cmd(J6_CMD_STOP, 0);
        j6_engine_cmd(J6_CMD_PANIC, 0);        /* D2: full stop, all sound off (6 ms fade) */
        ui_popup("Full stop", "all sound off");
    }
    if ((held & BTN(BTN_SEL)) && !(btn_long & BTN(BTN_SEL)) && fm1_ms - btn_t0[BTN_SEL] >= LONG_MS) {
        btn_long |= BTN(BTN_SEL);
        ui_page(PG_CHORDS);
    }
    if ((held & BTN(BTN_ARP)) && !(btn_long & BTN(BTN_ARP)) && fm1_ms - btn_t0[BTN_ARP] >= LONG_MS) {
        btn_long |= BTN(BTN_ARP);
        ui_page(PG_PHRASE);
    }
    /* taps act on release (so a long press is not also a tap) */
    if ((rel & BTN(BTN_PLAY)) && !(btn_long & BTN(BTN_PLAY))) {
        if (ui.glo) j6_engine_cmd(J6_CMD_PLAY_FROM, s->sel_step != J6_NONE ? s->sel_step : 0);
        else j6_engine_cmd(J6_CMD_PLAY, 0);
    }
    if ((rel & BTN(BTN_SEL)) && !(btn_long & BTN(BTN_SEL))) {
        if (ui.glo) ui_page(PG_CHORDS);
        else {
            j6_engine_set(J6_P_CHORD, !s->chord);
            ui_popup("Chord mode", s->chord ? "off" : "on");
        }
    }
    if ((rel & BTN(BTN_ARP)) && !(btn_long & BTN(BTN_ARP))) {
        if (ui.glo) {
            int32_t inv = (j6_engine_get(J6_P_INVERSION) + 1) & 3;
            j6_engine_set(J6_P_INVERSION, inv);
            set_popup_param("Inversion", J6_P_INVERSION);
        } else {
            j6_engine_cmd(J6_CMD_STYLE, 0);
            ui_popup("Phrase", s->style_on ? "off" : "on");
        }
    }
    if (pr & BTN(BTN_REC)) {
        uint32_t cset = (uint32_t)j6_engine_get(J6_P_CHORD_SET);
        if (ui.page == PG_CHORDS && (ui.glo || cset >= J6_CHORD_SETS)) {
            uint32_t uset = cset >= J6_CHORD_SETS ? cset - J6_CHORD_SETS : 0u;
            uint32_t slot = s->last_chord != J6_NO_CHORD ? j6_chord_tag_idx(s->last_chord)
                            : s->last_note != J6_NO_NOTE ? (uint32_t)(s->last_note % 12u) : 0u;
            if (j6_engine_capture_chord(uset, slot) > 0u) {
                char msg[16], *mp = h_cat(msg, "U");
                mp = h_num(mp, (int32_t)uset + 1);
                mp = h_cat(mp, " ");
                h_cat(mp, NOTE_NM[slot]);
                ui_popup("Captured chord", msg);
            } else {
                ui_popup("Hold notes", "then press REC");
            }
            return;
        }
        if (s->seq_state == J6_SEQ_STOPPED) ui_popup("Record ready", "press PLAY");
        else if (s->seq_state == J6_SEQ_PLAYING) ui_popup(s->recording ? "Recording off" : "Recording on", s->recording ? "still playing" : "");
        else ui_popup("Record off", "");
        j6_engine_cmd(J6_CMD_REC, 0);
    }
    if (pr & BTN(BTN_ENV)) {
        if (ui.glo && s->sel_step == J6_NONE) {
            int32_t vm = (j6_engine_get(J6_P_VOICING) + 1) % (int32_t)J6_VOICE_COUNT;
            j6_engine_set(J6_P_VOICING, vm);
            set_popup_param("Voicing", J6_P_VOICING);
        } else {
            j6_engine_cmd(J6_CMD_HOLD, 0);
            if (s->sel_step == J6_NONE) ui_popup("Hold", s->hold ? "off" : "on");
        }
    }
    if (pr & BTN(BTN_HOME)) ui_page(PG_PLAY);
    if (pr & BTN(BTN_SEQ)) {
        if (ui.page == PG_SEQ && s->sel_step != J6_NONE) j6_engine_cmd(J6_CMD_STEP_SELECT, -1);
        else if (ui.page == PG_SEQ || ui.glo) ui_page(PG_PATTERNS);   /* SEQ again: the pattern grid */
        else ui_page(PG_SEQ);
    }
    if (pr & BTN(BTN_LFO)) ui_page((ui.page == PG_SOUNDS || ui.glo) ? PG_SOUND_EDIT : PG_SOUNDS);
    if (pr & BTN(BTN_FX)) ui_page(PG_FX);
    if (pr & BTN(BTN_EDIT)) ui_page(ui.page == PG_SETTINGS ? PG_PLAY : PG_SETTINGS);
    {                                          /* the settings actions: hold SAVE to confirm (a tap does nothing there) */
        int32_t act = ui.page == PG_SETTINGS && is_act(SET_ITEMS[ui.set_cursor].id) ? SET_ITEMS[ui.set_cursor].id : -1;
        uint32_t held_ms = (held & BTN(BTN_SAVE)) && act >= 0 && !(btn_long & BTN(BTN_SAVE)) ? fm1_ms - btn_t0[BTN_SAVE] : 0;
        ui.act_pct = (uint8_t)(held_ms >= HERA_HOLD_MS ? 100u : held_ms * 100u / HERA_HOLD_MS);
        if ((pr & BTN(BTN_SAVE)) && act >= 0) ui_popup("Keep holding SAVE", "to confirm");
        if (held_ms >= HERA_HOLD_MS) {
            btn_long |= BTN(BTN_SAVE);
            ui.act_pct = 0;
            if (act == HERA_ACT_CLEAR) {
                j6_engine_cmd(J6_CMD_PATTERN_CLEAR, 0);
                ui_popup("Pattern cleared", "SAVE to keep it");
            } else if (act == HERA_ACT_INIT) {
                j6_engine_cmd(J6_CMD_PATTERN_INIT, 0);
                ui_popup("Pattern init", "SAVE to keep it");
            } else {
                hera_flash_mute();
                j6_engine_factory_reset();
                hera_flash_unmute();
                ui.seq_page = 0;
                ui.set_cursor = 1;
                ui.set_top = 0;
                ui_popup("Factory reset", "everything erased");
            }
        }
    }
    if ((pr & BTN(BTN_SAVE)) && !(ui.page == PG_SETTINGS && is_act(SET_ITEMS[ui.set_cursor].id))) {
        char b[12];
        int32_t rc;
        h_pat(b, s->pattern);
        hera_flash_mute();
        rc = j6_engine_write(ui.glo ? 1u : 0u);
        hera_flash_unmute();
        if (rc == 0) ui_popup("Saved", ui.glo ? "all patterns" : b);
        else ui_popup("Save failed", "");
    }
    if (pr & (BTN(BTN_OCT_DOWN) | BTN(BTN_OCT_UP))) {
        int32_t d = (pr & BTN(BTN_OCT_UP)) ? 1 : -1;
        if (ui.page == PG_SEQ && s->sel_step == J6_NONE) {
            ui.seq_page = (uint8_t)clampi((int32_t)ui.seq_page + d, 0, 3);
        } else if (ui.glo) {
            j6_engine_set(J6_P_KEY, j6_engine_get(J6_P_KEY) + d);
            set_popup_param("Key", J6_P_KEY);
        } else {
            j6_engine_set(J6_P_OCT, j6_engine_get(J6_P_OCT) + d);
            set_popup_param("Octave", J6_P_OCT);
        }
    }
}

static void leds(const j6_status_t *s)
{
    uint32_t k, blink = (fm1_ms / 250u) & 1u;
    static uint32_t flash_step = J6_NONE, flash_t0;
    uint32_t flash = 0;
    if (s->step_now != flash_step) {           /* the playing step flashes to the tempo: lit for the first half of its length */
        flash_step = s->step_now;
        flash_t0 = fm1_ms;
    }
    if (s->step_now != J6_NONE) {
        uint32_t len_ms = j6_pattern_step_ticks(j6_engine_pattern(s->pattern)) * 6250u / (s->tempo10 ? s->tempo10 : 1200u);
        flash = (fm1_ms - flash_t0) < len_ms / 2u;
    }
    uint32_t rec = s->recording || s->seq_state == J6_SEQ_STANDBY || s->seq_state == J6_SEQ_COUNTIN;
    uint16_t compass = 0;
    if (ui.page != PG_SEQ && !rec && s->chord && s->last_chord != J6_NO_CHORD && j6_engine_get(J6_P_COMPASS)) {
        compass = j6_chord_suggest((uint32_t)j6_engine_get(J6_P_CHORD_SET), j6_chord_tag_idx(s->last_chord), 3u);
    }
    for (k = 0; k < 27u; k++) {
        uint32_t on = (s->keys_lit >> k) & 1u;
        uint32_t dim = (s->keys_dim >> k) & 1u;   /* SQ-14: out-of-octave step notes glow dimly */
        if (ui.page == PG_SEQ || rec) {        /* the white keys' lights are the steps of this page (and while recording, on any page: the step that takes your notes flashes) */
            on = (fm1_in.notes >> k) & 1u;
            if (s->sel_step != J6_NONE) on |= (s->keys_lit >> k) & 1u;
            if (WHITE_STEP[k] >= 0) {
                uint32_t step = ui.seq_page * 16u + (uint32_t)WHITE_STEP[k];
                const j6_pattern_t *p = j6_engine_pattern(s->pattern);
                uint32_t filled = step < p->last && (p->step[step].note[0] != J6_NO_NOTE || p->step[step].chord != J6_NO_CHORD);
                if (s->step_now == step) on |= filled ? !flash : flash;   /* the playhead flips the light, empty or filled */
                else if (s->sel_step == step) on |= blink;                /* the step being edited blinks */
                else on |= filled;
            }
        } else if (compass) {
            uint32_t ci = j6_key_chord_idx((int32_t)k + J6_KEY_MIN);
            if (!on && (compass & (1u << ci))) dim = 1;
        }
        fm1_led_key(KEY_LED(k), (int)on);
        fm1_led_key_dim(KEY_LED(k), (int)(on ? 0u : dim));
    }
    fm1_led_key(BTN_PLAY, s->seq_state == J6_SEQ_PLAYING || (s->seq_state == J6_SEQ_STANDBY && blink));
    fm1_led_key(BTN_REC, s->recording || s->seq_state == J6_SEQ_STANDBY);
    fm1_led_key(BTN_SEL, s->chord);
    fm1_led_key(BTN_ARP, s->style_on);
    fm1_led_key(BTN_ENV, s->hold);
    fm1_led_key(BTN_HOME, ui.page == PG_PLAY);
    fm1_led_key(BTN_SEQ, ui.page == PG_SEQ || ui.page == PG_PATTERNS);
    fm1_led_key(BTN_LFO, ui.page == PG_SOUNDS || ui.page == PG_SOUND_EDIT);
    fm1_led_key(BTN_FX, ui.page == PG_FX);
    fm1_led_key(BTN_EDIT, ui.page == PG_SETTINGS);
    fm1_led_key(BTN_GLO, ui.glo);
}

/* the name on the splash: a bold high-contrast serif wordmark (Playfair Display Black), drawn from a 4-bit
 * coverage bitmap (firmware/gen/hera_wordmark.h, made by tools/gen_wordmark.py) blended from the background to blue */
static uint16_t blend565(uint16_t bg, uint16_t fg, uint32_t t)   /* t 0..15 */
{
    uint32_t r = ((bg >> 11) * (15u - t) + (fg >> 11) * t) / 15u;
    uint32_t g = (((bg >> 5) & 63u) * (15u - t) + ((fg >> 5) & 63u) * t) / 15u;
    uint32_t b = ((bg & 31u) * (15u - t) + (fg & 31u) * t) / 15u;
    return (uint16_t)(r << 11 | g << 5 | b);
}

static void wordmark(int32_t x0, int32_t y0)
{
    uint16_t col[16];
    uint32_t t, y, x;
    for (t = 0; t < 16u; t++) col[t] = blend565(H_BG, H_ACC, t);
    for (y = 0; y < HERA_WM_H; y++) {
        const unsigned char *row = &hera_wordmark[y * HERA_WM_STRIDE];
        for (x = 0; x < HERA_WM_W;) {           /* runs of one coverage value are one rectangle */
            uint32_t a = (x & 1u) ? row[x >> 1] & 15u : row[x >> 1] >> 4, n = 1;
            while (x + n < HERA_WM_W && (((x + n) & 1u) ? row[(x + n) >> 1] & 15u : row[(x + n) >> 1] >> 4) == a) n++;
            if (a) cv_rect(x0 + (int32_t)x, y0 + (int32_t)y, (int32_t)n, 1, col[a]);
            x += n;
        }
    }
}

static void splash(void)
{
    cv_oy = 0;
    lcd_fill(0, 0, 240, 240, H_BG);
    cv_begin(240, 90, H_BG);
    wordmark((240 - HERA_WM_W) / 2, 10);
    h_text_c(120, 76, "chord groovebox", H_DIM, H_BG, 1u);
    cv_blit(0, 56);
    cv_begin(240, 20, H_BG);
    h_text_c(120, 2, "v" APP_VER, H_LINE, H_BG, 1u);
    cv_blit(0, 200);
}

static uint32_t t_ui, t_led, t_splash;

#if !defined(DINGHY_HOST) && !defined(DINGHY_WEB)
static int hera_sysex(const uint8_t *p, uint32_t n)
{
    uint8_t reply[J6_SYSEX_MAX_REPLY];
    int32_t rn = j6_sysex_handle(p, n, reply, sizeof reply);
    if (rn <= 0) return 0;
    (void)ota_wire_send(reply, (uint32_t)rn);
    ui_popup("USB Sync", p[3] == 0x04u ? "saved to flash" : p[3] == 0x03u ? "receiving..." : "connected");
    return 1;
}
#endif

static void hera_setup(void)
{
    j6_engine_init(hera_fx, J6_FX_MEM_LEN, &hera_store);
    ui.page = PG_PLAY;
    ui.chord_key = 0xFFu;
    ui.pat_copy_dst = 0xFFu;
    ui.set_cursor = 1;
    splash();
    t_splash = fm1_ms + 1200u;
}

/* one pass of the main loop (the browser build calls it from requestAnimationFrame) */
static void hera_step(void)
{
    j6_status_t s;
    uint8_t a, b, c;
    j6_engine_status(&s);
    buttons(&s);
    if (s.recording && s.step_now != J6_NONE && s.sel_step == J6_NONE) ui.seq_page = (uint8_t)(s.step_now / 16u);   /* the lights follow the recording */
    keys(&s);
    encoders(&s);
    while (j6_engine_cmd_space() && midi_get(&a, &b, &c))
        j6_engine_midi_in(J6_PORT_USB, a, b, c);
    while (j6_engine_midi_out(&a, &b, &c))
        midi_send(a, b, c);
#ifndef DINGHY_HOST
    {
        int32_t usbd = j6_engine_get(J6_P_USBD);
        uac_gain_q12 = usbd ? (usbd * usbd * 4096 + 16128) / 16129 : -1;
    }
#endif
    j6_engine_poll();
    if ((int32_t)(fm1_ms - t_led) >= 20) {
        t_led = fm1_ms;
        leds(&s);
    }
    if ((int32_t)(fm1_ms - t_splash) >= 0 && (int32_t)(fm1_ms - t_ui) >= 33) {
        if (t_splash) {
            t_splash = 0;
            ui.force = 1;
        }
        t_ui = fm1_ms;
        ui_draw();
    }
}

#ifndef DINGHY_WEB
static void app_main(void)
{
    hera_setup();
    for (;;) {
        platform_poll();
        hera_step();
    }
}
#endif

#ifdef DINGHY_WEB
/* the browser build's extra exports (web/src/web_platform.c has the panel and the audio) */
uint8_t *web_store(void) { return &host_flash[0][0]; }
uint32_t web_store_len(void) { return (uint32_t)sizeof host_flash; }
void web_reload(void)                            /* after the page restored web_store(): load it */
{
    j6_engine_init(hera_fx, J6_FX_MEM_LEN, &hera_store);
    ui.force = 1;
}
static j6_status_t web_st;
const j6_status_t *web_status(void)
{
    j6_engine_status(&web_st);
    return &web_st;
}
const char *web_style_name(uint32_t s) { return hera_style_name(s); }
const char *web_var_name(uint32_t s, uint32_t v) { return hera_var_name(s, v); }
const char *web_sound_name(uint32_t i) { return j6_sounds[i % J6_SOUNDS].name; }
const char *web_param_label(uint32_t id)         /* the settings page's words, "" if not listed there */
{
    uint32_t i;
    for (i = 0; i < SET_N; i++)
        if (SET_ITEMS[i].id == (int16_t)id) return SET_ITEMS[i].label;
    return "";
}
static char web_vbuf[32];
const char *web_param_value(uint32_t id, int32_t v)
{
    h_value(web_vbuf, id, v);
    return web_vbuf;
}
uint32_t web_page(void) { return ui.page; }
static uint8_t web_scratch_buf[J6_PAT_BYTES];
uint8_t *web_scratch(void) { return web_scratch_buf; }   /* out buffer for j6_chord_raw, slot sync */
uint32_t web_status_size(void) { return (uint32_t)sizeof(j6_status_t); }
#endif
