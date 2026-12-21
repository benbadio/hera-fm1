/* SPDX-License-Identifier: GPL-3.0-only */
/* hera_ui.c - the Hera screen: pages, layout and drawing (included by hera_app.c after platform.c and the
 * engine). The screen is 240 x 240 RGB565; nothing keeps a framebuffer, so every region is drawn into the
 * canvas strip (gfx.c cv_*) and sent only when what it shows has changed (a key of its contents).
 *
 *   top bar    0..19    pattern, page title, tempo, transport
 *   body      20..199   the page (drawn in two 90-row halves)
 *   bottom   200..239   the four knob cells (K1..K4), or a short pop-up after a change
 *
 * Text: FONT_S (Terminus 16 px, 8 px a character, 30 to a line), and twice that size for the hero line. */
#include "hera_tables.h"

/* ---- colours ------------------------------------------------------------------------------------- */
#define H_BG RGB(8, 8, 12)
#define H_PANEL RGB(24, 24, 32)
#define H_PANEL2 RGB(36, 36, 46)
#define H_LINE RGB(56, 56, 70)
#define H_DIM RGB(120, 120, 136)
#define H_TXT RGB(236, 236, 242)
/* the colours: the J-6's blue leads; the rest are the Juno-60 panel's muted section and button colours */
#define H_ACC RGB(0, 160, 232)           /* J-6 blue: selection, the current thing */
#define H_ACCD RGB(52, 76, 132)          /* Juno DCO/chorus blue: pop-ups */
#define H_OK RGB(216, 192, 92)           /* Juno yellow button: playing, playhead, queued, external clock */
#define H_JORG RGB(216, 128, 16)         /* Juno orange button (ARPEGGIO): phrases */
#define H_JRED RGB(196, 62, 48)          /* Juno VCF/ENV red: filter and envelope, unsaved */
#define H_CREAM RGB(216, 208, 168)       /* Juno cream button (KEY HOLD), the keys */
#define H_REC H_JRED
#define H_BLACKKEY RGB(18, 18, 22)
#define H_WHITEKEY RGB(52, 52, 62)

enum { PG_PLAY = 0, PG_CHORDS, PG_PHRASE, PG_SEQ, PG_PATTERNS, PG_SOUNDS, PG_SOUND_EDIT, PG_FX, PG_SETTINGS, PG_COUNT };
static const char *const PAGE_TITLE[PG_COUNT] = {"Play", "Chord map", "Phrase", "Sequencer", "Patterns",
                                                 "Sounds", "Sound edit", "Effects", "Settings"};

typedef struct {
    uint8_t page;
    uint8_t glo;                         /* GLO (SHIFT) held */
    uint8_t seq_page;                    /* sequencer page 0..3 (16 steps each) */
    uint8_t set_cursor;                  /* settings list cursor */
    uint8_t set_top;                     /* first visible settings row */
    uint8_t snd_bank;                    /* Sound Edit bank 0..2: 0=DCO, 1=ENV, 2=LFO */
    uint8_t force;                       /* redraw everything */
    uint8_t chord_key;                   /* last chord key 0..11 (for the map highlight), 0xFF none */
    uint8_t pat_copy_dst;                /* PG_PATTERNS copy-target cursor (0..63), 0xFF = inactive */
    uint32_t popup_until;                /* ms */
    char popup[40];
    uint8_t act_pct;                     /* a settings action being confirmed: 0..100 % of the hold */
    uint32_t key_top, key_body, key_bot, key_scope;
} hera_ui_t;
static hera_ui_t ui;

/* the scope: app_audio writes one point every 4 frames (240 px displayed + 120-sample trigger search) */
#define SCOPE_W 240u
#define SCOPE_N 360u
static volatile int16_t scope[SCOPE_N];
static volatile uint32_t scope_w;

/* ---- small text helpers (no libc printf on the chip) --------------------------------------------- */
static char *h_num(char *b, int32_t v)
{
    char t[12];
    uint32_t n = 0, u = v < 0 ? (uint32_t)(-v) : (uint32_t)v;
    char *p = b;
    if (v < 0) *p++ = '-';
    do {
        t[n++] = (char)('0' + u % 10u);
        u /= 10u;
    } while (u && n < sizeof t);
    while (n) *p++ = t[--n];
    *p = 0;
    return p;
}
static char *h_signed(char *b, int32_t v)
{
    if (v > 0) *b++ = '+';
    return h_num(b, v);
}
static char *h_fix1(char *b, int32_t v10)           /* 1205 -> "120.5" */
{
    char *p = h_num(b, v10 / 10);
    *p++ = '.';
    *p++ = (char)('0' + (v10 < 0 ? -v10 : v10) % 10);
    *p = 0;
    return p;
}
static char *h_cat(char *b, const char *s)
{
    while (*s) *b++ = *s++;
    *b = 0;
    return b;
}
static const char *const NOTE_NM[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static char *h_note(char *b, uint32_t n)            /* 61 -> "C#4" */
{
    if (n > 127u) return h_cat(b, "-");
    b = h_cat(b, NOTE_NM[n % 12u]);
    return h_num(b, (int32_t)(n / 12u) - 1);
}
static char *h_pat(char *b, uint32_t p)             /* 0..63 -> "A1".."H8" */
{
    *b++ = (char)('A' + p / 8u);
    *b++ = (char)('1' + p % 8u);
    *b = 0;
    return b;
}
static uint32_t h_mix(uint32_t h, uint32_t v) { return (h ^ v) * 16777619u; }
static uint32_t h_mixs(uint32_t h, const char *s)
{
    while (*s) h = h_mix(h, (uint8_t)*s++);
    return h;
}

/* ---- drawing on the canvas ----------------------------------------------------------------------- */
/* text blended between bg and fg (gfx.c's cv_text blends onto black only) */
static int32_t h_text_s(int32_t x, int32_t y, const char *s, uint16_t fg, uint16_t bg, uint32_t scale)
{
    const felucca_font_t *f = &FONT_S;
    uint16_t ramp[16];
    uint32_t a;
    int32_t fr = fg >> 11, fg6 = (fg >> 5) & 63, fb = fg & 31, br = bg >> 11, bg6 = (bg >> 5) & 63, bb = bg & 31;
    for (a = 0; a < 16u; a++)
        ramp[a] = (uint16_t)(((br + (fr - br) * (int32_t)a / 15) << 11) | ((bg6 + (fg6 - bg6) * (int32_t)a / 15) << 5) |
                             (bb + (fb - bb) * (int32_t)a / 15));
    for (; *s; s++) {
        uint32_t gi = glyph(f, (uint8_t)*s), gx, gy, w = f->bw[gi], bpr = (w + 1u) / 2u;
        const uint8_t *gd = f->data + f->off[gi];
        for (gy = 0; gy < f->h; gy++)
            for (gx = 0; gx < w; gx++) {
                uint32_t v = gd[gy * bpr + gx / 2u];
                v = (gx & 1u) ? (v & 15u) : (v >> 4);
                if (v) {
                    int32_t px = x + ((int32_t)gx - f->pad) * (int32_t)scale, py = y + (int32_t)gy * (int32_t)scale;
                    if (scale == 1u) cv_pset(px, py, ramp[v]);
                    else cv_rect(px, py, (int32_t)scale, (int32_t)scale, ramp[v]);
                }
            }
        x += f->adv[gi] * (int32_t)scale;
    }
    return x;
}
static int32_t h_text(int32_t x, int32_t y, const char *s, uint16_t fg, uint16_t bg)
{
    return h_text_s(x, y, s, fg, bg, 1u);
}
static int32_t h_tw(const char *s, uint32_t scale) { return text_w(&FONT_S, s) * (int32_t)scale; }
static void h_text_c(int32_t cx, int32_t y, const char *s, uint16_t fg, uint16_t bg, uint32_t scale)
{
    h_text_s(cx - h_tw(s, scale) / 2, y, s, fg, bg, scale);
}
static void h_text_r(int32_t rx, int32_t y, const char *s, uint16_t fg, uint16_t bg)
{
    h_text(rx - h_tw(s, 1u), y, s, fg, bg);
}
static void h_frame(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t c)
{
    cv_rect(x, y, w, 1, c);
    cv_rect(x, y + h - 1, w, 1, c);
    cv_rect(x, y, 1, h, c);
    cv_rect(x + w - 1, y, 1, h, c);
}
/* a rounded-ish pill with text: lit = accent fill */
static int32_t h_pill(int32_t x, int32_t y, const char *s, uint32_t lit, uint16_t col)
{
    int32_t w = h_tw(s, 1u) + 10;
    uint16_t bg = lit ? col : H_PANEL2, fg = lit ? H_BG : H_DIM;
    cv_rect(x + 1, y, w - 2, 18, bg);
    cv_rect(x, y + 1, w, 16, bg);
    h_text(x + 5, y + 1, s, fg, bg);
    return x + w + 4;
}
static void h_bar(int32_t x, int32_t y, int32_t w, int32_t h, int32_t v, int32_t max, uint16_t c)
{
    int32_t f = max > 0 ? v * w / max : 0;
    cv_rect(x, y, w, h, H_LINE);
    if (f > 0) cv_rect(x, y, f, h, c);
}

/* ---- what the knobs do --------------------------------------------------------------------------- */
static const char *const KNOB_LABEL[2][4] = {{"Filter", "Env", "Delay", "Reverb"},
                                             {"Reso", "Attack", "D.time", "R.time"}};
static const char *const KNOB_LONG[8] = {"Cutoff", "Resonance", "Release", "Attack", "Delay level", "Delay time",
                                         "Reverb level", "Reverb time"};
static uint32_t knob_param(uint32_t k, uint32_t glo)   /* K1..K4 (0..3) -> J6_KNOB_* */
{
    static const uint8_t m[2][4] = {{J6_KNOB_CUTOFF, J6_KNOB_RELEASE, J6_KNOB_DLY_LEVEL, J6_KNOB_REV_LEVEL},
                                    {J6_KNOB_RESO, J6_KNOB_ATTACK, J6_KNOB_DLY_TIME, J6_KNOB_REV_TIME}};
    return m[glo ? 1 : 0][k & 3u];
}

static void ui_popup(const char *label, const char *value)
{
    uint32_t n = 0, max = sizeof ui.popup - 1u;
    const char *s;
    for (s = label; s && *s && n < max; s++) ui.popup[n++] = *s;
    if (value && *value) {
        if (n < max) ui.popup[n++] = ' ';
        if (n < max) ui.popup[n++] = ' ';
        for (s = value; *s && n < max; s++) ui.popup[n++] = *s;
    }
    ui.popup[n] = 0;
    ui.popup_until = fm1_ms + 1200u;
}

static const char *hera_style_name(uint32_t s)
{
    if (s == J6_STYLE_EUCLID) return "Euclidean";
    return HERA_STYLE_NAME[s <= 9u ? s : 0];
}
static const char *hera_var_name(uint32_t s, uint32_t v)
{
    static const char *const EU[13] = {"", "E(2,16)", "E(3,16)", "E(4,16)", "E(5,16)", "E(6,16)", "E(7,16)",
                                       "E(8,16)", "E(9,16)", "E(10,16)", "E(11,16)", "E(13,16)", "E(15,16)"};
    if (s == J6_STYLE_EUCLID) return EU[v <= 12u ? v : 0];
    return HERA_VAR_NAME[s <= 9u ? s : 0][v <= 12u ? v : 0];
}

/* ---- settings list (human-readable, grouped) ----------------------------------------------------- */
typedef struct {
    int16_t id;                          /* J6_P_*, -1 for a group header, or HERA_ACT_* for an action */
    const char *label;
} hera_item_t;
#define HERA_ACT_CLEAR 1000              /* actions: held SAVE confirms */
#define HERA_ACT_INIT 1001
#define HERA_ACT_FACTORY 1002
#define HERA_HOLD_MS 1500u
static int is_act(int32_t id) { return id >= HERA_ACT_CLEAR; }
static const hera_item_t SET_ITEMS[] = {
    {-1, "PATTERN"},
    {J6_P_TEMPO10, "Tempo"},
    {J6_P_LAST, "Last step"},
    {J6_P_BEAT, "Step length"},
    {J6_P_SHUFFLE, "Shuffle"},
    {J6_P_VOL, "Pattern volume"},
    {J6_P_TRAN, "Transpose"},
    {J6_P_AVEL, "Accent velocity"},
    {J6_P_PHR_GATE, "Phrase gate"},
    {J6_P_PCHG, "Pattern change"},
    {J6_P_DSYNC, "Delay tempo sync"},
    {-1, "KEYS AND CHORDS"},
    {J6_P_VELO, "Key velocity"},
    {J6_P_KEY, "Key (transpose)"},
    {J6_P_HOLDE, "Hold on step edit"},
    {J6_P_CHDL, "Chord legato"},
    {J6_P_VOICING, "Chord voicing"},
    {J6_P_INVERSION, "Chord inversion"},
    {J6_P_COMPASS, "Chord compass"},
    {J6_P_CNTI, "Count-in"},
    {-1, "MIDI"},
    {J6_P_CH, "MIDI channel"},
    {J6_P_THRU, "MIDI thru"},
    {J6_P_TXPC, "Send prog. change"},
    {J6_P_RXPC, "Receive prog. ch."},
    {J6_P_PCCH, "Prog. change ch."},
    {J6_P_CHORD_TX, "Chord MIDI out"},
    {J6_P_MIDI_CHORD, "MIDI in -> chords"},
    {J6_P_MIDI_CC, "Knob MIDI CC"},
    {-1, "SYNC"},
    {J6_P_SYNC, "Clock source"},
    {J6_P_SCLK, "Sync pulses/beat"},
    {-1, "SYSTEM"},
    {J6_P_TUNE10, "Tune"},
    {J6_P_USBD, "USB audio level"},
    {-1, "RESET"},
    {HERA_ACT_CLEAR, "Clear pattern"},
    {HERA_ACT_INIT, "Init pattern"},
    {HERA_ACT_FACTORY, "Factory reset"},
};
#define SET_N (sizeof SET_ITEMS / sizeof SET_ITEMS[0])

static void h_value(char *b, uint32_t id, int32_t v)
{
    static const char *const SYNC[4] = {"Auto", "Internal", "MIDI only", "USB only"};
    switch (id) {
    case J6_P_TEMPO10: h_cat(h_fix1(b, v), " BPM"); return;
    case J6_P_TUNE10: h_cat(h_fix1(b, v), " Hz"); return;
    case J6_P_BEAT:
        if (v == J6_BEAT_1_4) h_cat(b, "1/16");
        else if (v == J6_BEAT_1_3) h_cat(b, "1/8 triplet");
        else if (v == J6_BEAT_1_2) h_cat(b, "1/8");
        else h_cat(h_num(b, v - J6_BEAT_1 + 1), v == J6_BEAT_1 ? " beat" : " beats");
        return;
    case J6_P_SHUFFLE: h_cat(h_signed(b, v), v ? "%" : ""); return;
    case J6_P_PHR_GATE: h_cat(h_num(b, v), "%"); return;
    case J6_P_TRAN: case J6_P_KEY: case J6_P_OCT: h_signed(b, v); return;
    case J6_P_PCHG: if (v == 0) h_cat(b, "Next step"); else h_cat(h_cat(h_num(b, v), v == 1 ? " beat" : " beats"), ""); return;
    case J6_P_DSYNC: case J6_P_THRU: case J6_P_TXPC: case J6_P_RXPC: case J6_P_CHDL:
    case J6_P_COMPASS:
    case J6_P_CHORD_TX: case J6_P_MIDI_CHORD: case J6_P_MIDI_CC:
        h_cat(b, v ? "On" : "Off");
        return;
    case J6_P_HOLDE: h_cat(b, v ? "Keep" : "Release"); return;
    case J6_P_VOICING: {
        static const char *const VN[J6_VOICE_COUNT] = {"Raw", "Smooth", "Drop-2", "Bass-8"};
        h_cat(b, VN[v >= 0 && v < (int32_t)J6_VOICE_COUNT ? v : 0]);
        return;
    }
    case J6_P_INVERSION: {
        static const char *const IN[4] = {"Root", "1st", "2nd", "3rd"};
        h_cat(b, IN[v & 3]);
        return;
    }
    case J6_P_CNTI: if (!v) h_cat(b, "Off"); else h_cat(h_num(b, v), " beats"); return;
    case J6_P_SYNC: h_cat(b, SYNC[v & 3]); return;
    case J6_P_SCLK: h_num(b, (int32_t)j6_sclk_ppb((uint32_t)v)); return;
    case J6_P_USBD: if (!v) h_cat(b, "= Volume knob"); else h_num(b, v); return;
    default: h_num(b, v); return;
    }
}
static int32_t set_step(uint32_t id, uint32_t glo)   /* one detent; GLO: fine tempo, coarse wide ranges */
{
    switch (id) {
    case J6_P_TEMPO10: return glo ? 1 : 10;
    case J6_P_LAST: return glo ? 8 : 1;
    case J6_P_SHUFFLE:
    case J6_P_VOL:
    case J6_P_AVEL:
    case J6_P_VELO:
    case J6_P_TUNE10:
    case J6_P_USBD: return glo ? 10 : 1;
    case J6_P_PHR_GATE: return 5;
    default: return 1;
    }
}

/* ---- regions ------------------------------------------------------------------------------------- */
static j6_status_t st;
static int32_t knobv[8];

static void draw_top(void)
{
    char b[24];
    int32_t x;
    uint32_t dirty = (st.dirty[st.pattern / 32u] >> (st.pattern % 32u)) & 1u;
    cv_oy = 0;
    cv_begin(240, 20, H_PANEL);
    if (dirty) h_cat(h_pat(b, st.pattern), "*");
    else h_pat(b, st.pattern);
    x = h_text(6, 2, b, H_ACC, H_PANEL);
    if (st.queued != J6_NONE) {
        char q[8];
        h_cat(h_pat(q + 1, st.queued), "");
        q[0] = '>';
        x = h_text(x + 2, 2, q, H_DIM, H_PANEL);
    }
    if (st.seq_state == J6_SEQ_STANDBY) {          /* record: say what it is waiting for, as the J-6's blinking PLAY does */
        h_pill(x + 4, 1, "Press PLAY", 1, H_REC);
    } else if (st.seq_state == J6_SEQ_COUNTIN) {
        char c[16];
        h_cat(h_num(h_cat(c, "Count-in "), (int32_t)st.countin_left), "");
        h_pill(x + 4, 1, c, 1, H_REC);
    } else if (st.recording) {
        char c[16];
        h_cat(h_num(h_cat(c, "REC step "), st.step_now == J6_NONE ? 1 : (int32_t)st.step_now + 1), "");
        h_pill(x + 4, 1, c, 1, H_REC);
    } else {
        h_text(x + 8, 2, PAGE_TITLE[ui.page], H_TXT, H_PANEL);
    }
    {
        int32_t batt = platform_batt_pct();
        h_fix1(b, st.tempo10);
        h_text_r(batt >= 0 ? 202 : 212, 2, b, st.ext_clock ? H_OK : H_TXT, H_PANEL);
        if (batt >= 0) {
            int32_t fill = (batt * 9 + 50) / 100;
            uint16_t col = batt <= 20 ? H_JRED : batt <= 40 ? H_OK : H_TXT;
            h_frame(206, 6, 11, 8, H_DIM);
            cv_rect(217, 8, 2, 4, H_DIM);
            if (fill > 9) fill = 9;
            if (fill > 0) cv_rect(207, 7, fill, 6, col);
        }
    }
    /* transport glyph */
    if (st.recording || st.seq_state == J6_SEQ_STANDBY || st.seq_state == J6_SEQ_COUNTIN) {
        int32_t i;
        for (i = 0; i < 10; i++) cv_rect(222 + (i < 5 ? 5 - i : i - 4) / 2, 5 + i, 10 - (i < 5 ? 5 - i : i - 4), 1, H_REC);
        if (st.seq_state == J6_SEQ_COUNTIN) {
            b[0] = (char)('0' + st.countin_left % 10u);
            b[1] = 0;
            h_text(224, 2, b, H_TXT, H_REC);
        }
    } else if (st.seq_state == J6_SEQ_PLAYING) {
        int32_t i;
        for (i = 0; i < 12; i++) cv_rect(223, 4 + i, i < 6 ? i + 1 : 12 - i, 1, H_OK);
    } else {
        cv_rect(222, 5, 10, 10, H_DIM);
    }
    cv_blit(0, 0);
}

/* Sound Edit page: 3 banks x 4 knobs (plus GLO bank on DCO for Noise/Detune/HPF/Chorus) */
static const uint16_t SE_PARAM[4][4] = {
    {J6_P_SAW, J6_P_PULSE, J6_P_SUB, J6_P_PW},             /* 0: DCO */
    {J6_P_DECAY, J6_P_SUSTAIN, J6_P_ENV_AMT, J6_P_KEY_TRACK}, /* 1: ENV */
    {J6_P_LFO_RATE, J6_P_LFO_PWM, J6_P_LFO_VCF, J6_P_LFO_PITCH}, /* 2: LFO */
    {J6_P_NOISE, J6_P_DETUNE, J6_P_HPF, J6_P_CHORUS},      /* 3: GLO+DCO (Mix/HPF/Chorus) */
};
static const char *const SE_LABEL[4][4] = {
    {"Saw", "Pulse", "Sub", "PW"},
    {"Decay", "Sust", "Env", "KTrk"},
    {"Rate", "PWM", "VCF", "Pitch"},
    {"Noise", "Detun", "HPF", "Chor"},
};
static uint32_t se_row(void) { return (ui.snd_bank == 0u && ui.glo) ? 3u : (ui.snd_bank % 3u); }

static void draw_bottom(void)
{
    uint32_t k;
    cv_oy = 0;
    cv_begin(240, 40, H_BG);
    cv_rect(0, 0, 240, 1, H_LINE);
    if (ui.popup_until && (int32_t)(ui.popup_until - fm1_ms) > 0) {
        cv_rect(0, 1, 240, 39, H_ACCD);
        h_text_c(120, 12, ui.popup, H_TXT, H_ACCD, 1u);
        cv_blit(0, 200);
        return;
    }
    if (ui.page == PG_SETTINGS) {
        if (is_act(SET_ITEMS[ui.set_cursor].id)) {
            int32_t aid = SET_ITEMS[ui.set_cursor].id;
            const char *desc = aid == HERA_ACT_FACTORY ? "Erases ALL patterns + settings"
                             : aid == HERA_ACT_INIT    ? "Resets steps, sound and tempo"
                                                       : "Empties this pattern's steps";
            h_text_c(120, 4, desc, H_DIM, H_BG, 1u);
            h_text_c(120, 22, "Hold SAVE to confirm", H_JRED, H_BG, 1u);
        } else {
            h_text_c(120, 4, "PRESETS: choose   K1: change", H_DIM, H_BG, 1u);
            h_text_c(120, 22, "Leave the page to save", H_DIM, H_BG, 1u);
        }
        cv_blit(0, 200);
        return;
    }
    if (ui.page == PG_SOUND_EDIT) {
        uint32_t row = se_row();
        for (k = 0; k < 4u; k++) {
            int32_t x = (int32_t)k * 60;
            uint32_t pid = SE_PARAM[row][k];
            int32_t v = j6_engine_get(pid), mx = (pid == J6_P_HPF || pid == J6_P_CHORUS) ? 3 : 127;
            cv_rect(x + 8, 1, 44, 2, row == 2u ? H_JORG : H_ACC);
            h_text_c(x + 30, 4, SE_LABEL[row][k], ui.glo ? H_ACC : H_DIM, H_BG, 1u);
            h_bar(x + 8, 26, 44, 6, v, mx, ui.glo ? H_ACC : H_TXT);
            if (k) cv_rect(x, 4, 1, 32, H_LINE);
        }
        cv_blit(0, 200);
        return;
    }
    for (k = 0; k < 4u; k++) {
        int32_t x = (int32_t)k * 60;
        uint32_t pi = knob_param(k, ui.glo);
        cv_rect(x + 8, 1, 44, 2, k < 2u ? H_JRED : H_ACCD);   /* the Juno's section bars: VCF/ENV red, effects blue */
        h_text_c(x + 30, 4, KNOB_LABEL[ui.glo ? 1 : 0][k], ui.glo ? H_ACC : H_DIM, H_BG, 1u);
        h_bar(x + 8, 26, 44, 6, knobv[pi], 127, ui.glo ? H_ACC : H_TXT);
        if (k) cv_rect(x, 4, 1, 32, H_LINE);
    }
    cv_blit(0, 200);
}

/* ---- page bodies (drawn twice: rows 0..89 then 90..179 of the body, cv_oy shifts) ----------------- */
static uint32_t live_chord_idx(void)
{
    return st.last_chord == J6_NO_CHORD ? 0xFFu : j6_chord_tag_idx(st.last_chord);
}

static void h_chord_genre_str(char *b, uint32_t set)
{
    if (set < J6_CHORD_SETS) {
        h_cat(b, j6_chord_genre(set));
    } else {
        char *p = h_cat(b, "User ");
        h_num(p, (int32_t)(set - J6_CHORD_SETS + 1u));
    }
}

static void body_play(void)
{
    char b[40], *p;
    uint32_t set = (uint32_t)j6_engine_get(J6_P_CHORD_SET), ci = live_chord_idx();
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t ph = pat->phrase, style = j6_phr_style((uint8_t)ph), var = j6_phr_var((uint8_t)ph), y;
    if (st.chord) {
        if (set >= J6_CHORD_SETS) {
            p = h_cat(b, "User set U");
            h_num(p, (int32_t)(set - J6_CHORD_SETS + 1u));
        } else {
            p = h_cat(b, "Chord set ");
            p = h_num(p, (int32_t)set + 1);
            p = h_cat(p, "  ");
            h_cat(p, j6_chord_genre(set));
        }
        h_text(10, 6, b, H_DIM, H_BG);
    } else {
        h_text(10, 6, "Notes (chord mode off)", H_DIM, H_BG);
    }
    /* the hero line: the chord (or note) last played */
    if (st.chord && ci < 12u) j6_engine_chord_label(set, ci, b);
    else if (st.last_note != J6_NO_NOTE) h_note(b, st.last_note);
    else h_cat(b, "Hera");
    h_text_c(120, 28, b, H_ACC, H_BG, 2u);
    y = 72;
    p = h_cat(b, "Sound ");
    p = h_pat(p, pat->sound);
    p = h_cat(p, "  ");
    h_cat(p, j6_sounds[pat->sound % J6_SOUNDS].name);
    h_text(10, (int32_t)y, b, H_TXT, H_BG);
    y += 22;
    p = h_cat(b, hera_style_name(style));
    p = h_cat(p, " / ");
    h_cat(p, hera_var_name(style, var));
    b[28] = 0;
    h_text(10, (int32_t)y, b, st.style_on ? H_TXT : H_DIM, H_BG);
    y += 24;
    {
        int32_t x = 10;
        char k[12];
        x = h_pill(x, (int32_t)y, "PHRASE", st.style_on, H_JORG);
        x = h_pill(x, (int32_t)y, "CHORD", st.chord, H_ACC);
        x = h_pill(x, (int32_t)y, "HOLD", st.hold, H_CREAM);
        if (j6_engine_get(J6_P_KEY)) {
            p = h_cat(k, "K");
            h_signed(p, j6_engine_get(J6_P_KEY));
            x = h_pill(x, (int32_t)y, k, 1, H_ACC);
        }
        if (j6_engine_get(J6_P_OCT)) {
            p = h_cat(k, "O");
            h_signed(p, j6_engine_get(J6_P_OCT));
            x = h_pill(x, (int32_t)y, k, 1, H_ACC);
        }
        {
            int32_t vm = j6_engine_get(J6_P_VOICING), iv = j6_engine_get(J6_P_INVERSION);
            static const char *const VP[J6_VOICE_COUNT] = {"", "VL", "D2", "B8"};
            if (vm > 0 && vm < (int32_t)J6_VOICE_COUNT && x < 210) x = h_pill(x, (int32_t)y, VP[vm], 1, H_JORG);
            if (iv > 0 && x < 210) {
                k[0] = 'I';
                k[1] = (char)('0' + (iv & 3));
                k[2] = 0;
                h_pill(x, (int32_t)y, k, 1, H_JORG);
            }
        }
    }
}
static uint32_t key_play(void)
{
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t h = 2166136261u;
    h = h_mix(h, (uint32_t)j6_engine_get(J6_P_CHORD_SET));
    h = h_mix(h, st.chord | st.hold << 1 | st.style_on << 2);
    h = h_mix(h, st.last_chord);
    h = h_mix(h, st.last_note);
    h = h_mix(h, pat->sound | (uint32_t)pat->phrase << 8);
    h = h_mix(h, (uint32_t)(j6_engine_get(J6_P_KEY) + 64) | (uint32_t)(j6_engine_get(J6_P_OCT) + 8) << 8);
    h = h_mix(h, (uint32_t)j6_engine_get(J6_P_VOICING) | (uint32_t)j6_engine_get(J6_P_INVERSION) << 8);
    return h;
}

static void draw_scope(void)
{
    uint32_t i, w = scope_w, trig = 0, search = SCOPE_N - SCOPE_W;
    int32_t prev = 0;
    for (i = 0; i < search; i++) {
        int32_t a = scope[(w + i) % SCOPE_N], b = scope[(w + i + 1u) % SCOPE_N];
        if (a < 0 && b >= 0) {
            trig = i + 1u;
            break;
        }
    }
    w = (w + trig) % SCOPE_N;
    cv_oy = 0;
    cv_begin(240, 46, H_BG);
    cv_rect(0, 23, 240, 1, H_PANEL2);
    for (i = 0; i < SCOPE_W; i++) {
        int32_t v = scope[(w + i) % SCOPE_N], y = 23 - v * 20 / 16384;
        if (y < 1) y = 1;
        if (y > 44) y = 44;
        if (i) cv_line((int32_t)i - 1, prev, (int32_t)i, y, H_ACC);
        prev = y;
    }
    cv_blit(0, 152);
}

static void body_chords(void)
{
    char b[40], g[20], *p;
    uint32_t set = (uint32_t)j6_engine_get(J6_P_CHORD_SET), k, ci = live_chord_idx();
    uint16_t hints = (st.chord && ci < 12u && j6_engine_get(J6_P_COMPASS)) ? j6_chord_suggest(set, ci, 3u) : 0u;
    if (set >= J6_CHORD_SETS) {
        p = h_cat(b, "User set U");
        h_num(p, (int32_t)(set - J6_CHORD_SETS + 1u));
    } else {
        p = h_cat(b, "Set ");
        p = h_num(p, (int32_t)set + 1);
        h_cat(p, " of 100");
    }
    h_text(10, 4, b, H_ACC, H_BG);
    h_chord_genre_str(g, set);
    h_text_r(230, 4, g, H_TXT, H_BG);
    if (set >= J6_CHORD_SETS) h_text(10, 22, "Hold notes + REC: capture", H_JORG, H_BG);
    else if (!st.chord) h_text(10, 22, "CHORD off: tap SEL  +GLO:genre", H_DIM, H_BG);
    else if (hints) h_text(10, 22, "Yellow = suggested next chords", H_OK, H_BG);
    else h_text(10, 22, "PRESETS: set  +GLO: genre", H_DIM, H_BG);
    /* the key map: two columns of six keys, laid out like a keyboard (black keys darker) */
    for (k = 0; k < 12u; k++) {
        int32_t col = (int32_t)(k / 6u), row = (int32_t)(k % 6u), x = 6 + col * 117, y = 44 + row * 22;
        uint32_t black = (0x54Au >> k) & 1u, now = st.chord && ci == k, next = (hints >> k) & 1u;
        uint16_t bg = now ? H_ACC : black ? H_BLACKKEY : H_WHITEKEY, fg = now ? H_BG : H_TXT;
        cv_rect(x, y, 111, 20, bg);
        cv_rect(x, y, 30, 20, now ? H_ACC : black ? RGB(4, 4, 6) : H_CREAM);
        h_text_c(x + 15, y + 2, NOTE_NM[k], now ? H_BG : black ? H_TXT : H_BG, now ? H_ACC : black ? RGB(4, 4, 6) : H_CREAM, 1u);
        j6_engine_chord_label(set, k, b);
        b[9] = 0;
        h_text(x + 36, y + 2, b, next ? H_OK : fg, bg);
        if (next) {
            h_frame(x, y, 111, 20, H_OK);
            cv_rect(x + 105, y + 7, 4, 6, H_OK);
        }
    }
}
static uint32_t key_chords(void)
{
    uint32_t h = 2166136261u;
    h = h_mix(h, (uint32_t)j6_engine_get(J6_P_CHORD_SET));
    h = h_mix(h, st.chord | ((uint32_t)j6_engine_get(J6_P_COMPASS) << 1));
    return h_mix(h, st.chord ? st.last_chord : 0xFFu);
}

static void body_phrase(void)
{
    char b[40], *p;
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t ph = st.sel_step != J6_NONE ? pat->step[st.sel_step].phrase : pat->phrase;
    uint32_t style = j6_phr_style((uint8_t)ph), var = j6_phr_var((uint8_t)ph);
    uint32_t gp = (uint32_t)j6_engine_get(J6_P_PHR_GATE);
    if (style < 1u || style > J6_STYLES) style = 1;
    if (var < 1u || var > J6_VARS) var = 1;
    p = h_cat(b, "Style ");
    p = h_num(p, (int32_t)style);
    p = h_cat(p, " / Var ");
    h_num(p, (int32_t)var);
    h_text(10, 4, b, H_DIM, H_BG);
    h_pill(186, 2, st.style_on ? "ON" : "OFF", st.style_on, H_JORG);
    h_text_c(120, 26, hera_style_name(style), H_ACC, H_BG, 2u);
    h_text_c(120, 64, hera_var_name(style, var), H_TXT, H_BG, 1u);
    /* piano-roll / rhythm visualization for ALL styles 1..10 */
    cv_rect(8, 86, 224, 70, H_PANEL);
    if (style >= 6u && style <= 9u) {
        const j6_plist_t *l = &j6_phrase_builtin.lists[j6_plist_index(style, var, 3u)];
        uint32_t i, loop = l->loop ? l->loop : 384u, beats = loop / 96u;
        for (i = 1; i < beats; i++) cv_rect(8 + (int32_t)(i * 224u / beats), 86, 1, 70, H_PANEL2);
        for (i = 0; i < l->count; i++) {
            const j6_pev_t *e = &j6_phrase_builtin.pool[l->first + i];
            uint32_t tone = e->src & J6_PEV_SRC_MASK, x0 = (uint32_t)e->t / 16u * 224u / loop,
                     w = (uint32_t)e->len / 16u * 224u / loop;
            int32_t y = 86 + 52 - (int32_t)tone * 22;
            if (w < 2u) w = 2u;
            if (x0 + w > 224u) w = 224u - x0;
            cv_rect(8 + (int32_t)x0, y, (int32_t)w, 14, (e->src & J6_PEV_ACCENT) ? H_JORG : H_TXT);
        }
        if (beats) {
            p = h_num(b, (int32_t)beats);
            p = h_cat(p, "-beat");
        } else {
            p = h_cat(b, "<1-beat");
        }
        p = h_cat(p, " Gate ");
        h_cat(h_num(p, (int32_t)gp), "%");
        h_text(10, 160, b, H_DIM, H_BG);
        cv_rect(168, 164, 10, 8, H_JORG);
        h_text_r(230, 160, "accent", H_DIM, H_BG);
    } else if (style <= 2u) {
        /* Arpeggio contour visualization (1-oct or 2-oct, straight or triplet) */
        static const uint8_t pat_up[6] = {0, 1, 2, 3, 4, 5};
        static const uint8_t pat_ud[6] = {0, 2, 4, 5, 3, 1};
        static const uint8_t pat_dn[6] = {5, 4, 3, 2, 1, 0};
        uint32_t ord = (var - 1u) % 6u, steps = style == 1u ? 8u : 12u, i;
        uint32_t r2 = ord >= 3u;
        for (i = 1; i < 4u; i++) cv_rect(8 + (int32_t)(i * 56u), 86, 1, 70, H_PANEL2);
        for (i = 0; i < steps; i++) {
            uint32_t idx = i % 6u;
            uint32_t h = (ord == 0u || ord == 5u) ? pat_up[idx] : (ord == 2u || ord == 3u) ? pat_dn[idx] : pat_ud[idx];
            if (!r2) h = (h * 3u) / 5u + 1u;
            int32_t x = 10 + (int32_t)(i * 220u / steps), y = 142 - (int32_t)(h * 9u);
            int32_t w = (int32_t)(220u / steps) - 3;
            if (w < 4) w = 4;
            cv_rect(x, y, w, 10, r2 && h >= 3u ? H_ACC : H_TXT);
        }
        p = h_cat(b, var > 6u ? "Triplet  Gate " : "Straight  Gate ");
        h_cat(h_num(p, (int32_t)gp), "%");
        h_text(10, 160, b, H_DIM, H_BG);
    } else if (style == 3u) {
        /* Note-value chord blocks */
        uint32_t divs = var <= 6u ? (1u << (var > 2u ? var - 2u : 0u)) : 3u, i;
        if (divs > 16u) divs = 16u;
        for (i = 0; i < divs; i++) {
            int32_t x = 10 + (int32_t)(i * 220u / divs), w = (int32_t)(220u / divs) - 3;
            if (w < 3) w = 3;
            cv_rect(x, 102, w, 38, H_ACC);
        }
        p = h_cat(b, "Block chord  Gate ");
        h_cat(h_num(p, (int32_t)gp), "%");
        h_text(10, 160, b, H_DIM, H_BG);
    } else if (style == 4u || style == 5u) {
        /* 16th rhythm string repeated across 1 bar */
        const char *rs = HERA_VAR_NAME[style][var];
        uint32_t slen = (style == 5u && var > 6u) ? 3u : 4u, i;
        for (i = 1; i < 4u; i++) cv_rect(8 + (int32_t)(i * 56u), 86, 1, 70, H_PANEL2);
        for (i = 0; i < 16u; i++) {
            char ch = rs[i % slen];
            int32_t x = 10 + (int32_t)i * 14;
            if (ch == 'o') cv_rect(x, 100, 11, 42, H_JORG);
            else if (ch == '~') cv_rect(x - 3, 106, 14, 30, H_ACC);
            else cv_rect(x + 3, 134, 5, 4, H_PANEL2);
        }
        p = h_cat(b, slen == 3u ? "3/16 sync  Gate " : "16th beat  Gate ");
        h_cat(h_num(p, (int32_t)gp), "%");
        h_text(10, 160, b, H_DIM, H_BG);
    } else {
        /* Style 10: Euclidean 16-step pulse timeline */
        uint32_t mask = j6_phrase_euclid_mask(var), i;
        for (i = 1; i < 4u; i++) cv_rect(8 + (int32_t)(i * 56u), 86, 1, 70, H_PANEL2);
        for (i = 0; i < 16u; i++) {
            int32_t x = 10 + (int32_t)i * 14;
            if (mask & (1u << i)) cv_rect(x, 98, 11, 46, (i % 4u == 0u) ? H_JORG : H_ACC);
            else cv_rect(x + 3, 134, 5, 4, H_PANEL2);
        }
        p = h_num(b, (int32_t)j6_phrase_euclid_hits(var));
        p = h_cat(p, " hits/16  Gate ");
        h_cat(h_num(p, (int32_t)gp), "%");
        h_text(10, 160, b, H_DIM, H_BG);
    }
}
static uint32_t key_phrase(void)
{
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t h = 2166136261u;
    h = h_mix(h, pat->phrase);
    h = h_mix(h, st.sel_step);
    if (st.sel_step != J6_NONE) h = h_mix(h, pat->step[st.sel_step].phrase);
    h = h_mix(h, (uint32_t)j6_engine_get(J6_P_PHR_GATE));
    return h_mix(h, st.style_on);
}

static void step_label(char *b, const j6_step_t *s, uint32_t set)
{
    uint32_t n = 0, i;
    for (i = 0; i < J6_STEP_NOTES; i++)
        if (s->note[i] != J6_NO_NOTE) n++;
    b[0] = 0;
    if (s->chord != J6_NO_CHORD && n) {
        j6_engine_chord_label(set, j6_chord_tag_idx(s->chord), b);
        b[7] = 0;
    } else if (n) {
        char *p = h_cat(b, NOTE_NM[s->note[0] % 12u]);
        if (n > 1u) {
            *p++ = '+';
            *p++ = (char)('0' + n - 1u);
            *p = 0;
        }
    } else if (s->flags & J6_STF_TIE) {
        h_cat(b, "~");
    }
}
static void body_seq(void)
{
    char b[40], *p;
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t set = (uint32_t)j6_engine_get(J6_P_CHORD_SET), i, base = ui.seq_page * 16u;
    p = h_num(b, (int32_t)base + 1);
    p = h_cat(p, "-");
    p = h_num(p, (int32_t)base + 16);
    p = h_cat(p, " / last ");
    h_num(p, pat->last);
    h_text(10, 4, b, H_DIM, H_BG);
    if (st.sel_step != J6_NONE) {
        const j6_step_t *ss = &pat->step[st.sel_step];
        p = h_cat(b, "EDIT ");
        p = h_num(p, (int32_t)st.sel_step + 1);
        if (ss->chord != J6_NO_CHORD && ss->note[0] != J6_NO_NOTE) {
            char lb[12];
            j6_engine_chord_label(set, j6_chord_tag_idx(ss->chord), lb);
            p = h_cat(p, " ");
            h_cat(p, lb);
        }
        h_pill(236 - h_tw(b, 1u) - 10, 2, b, 1, H_ACC);
    }
    for (i = 0; i < 16u; i++) {
        uint32_t s = base + i, row = i / 8u, col = i % 8u;
        int32_t x = 2 + (int32_t)col * 30, y = 26 + (int32_t)row * 62;
        const j6_step_t *sp = &pat->step[s];
        uint32_t beyond = s >= pat->last, sel = st.sel_step == s, now = st.step_now == s;
        uint16_t bg = sel ? H_ACC : beyond ? H_BG : H_PANEL, fg = sel ? H_BG : H_TXT;
        cv_rect(x, y, 28, 58, bg);
        if (now) h_frame(x, y, 28, 58, H_OK);
        if (beyond) h_frame(x, y, 28, 58, H_PANEL);
        b[0] = 0;
        h_num(b, (int32_t)s + 1);
        h_text_c(x + 14, y + 2, b, sel ? H_BG : H_DIM, bg, 1u);
        step_label(b, sp, set);
        {
            uint32_t r = (b[0] && b[1] == '#') ? 2u : 1u;
            if (sp->chord != J6_NO_CHORD && str_len(b) > r) {
                char q[8];
                uint32_t j;
                str_cpy(q, b + r, sizeof q);
                for (j = 0; q[j]; j++)
                    if (q[j] == '(' || q[j] == '/') q[j] = 0;   /* the cell: the short form */
                q[3] = 0;
                b[r] = 0;
                h_text_c(x + 14, y + 18, b, fg, bg, 1u);
                h_text_c(x + 14, y + 33, q, sel ? H_BG : H_DIM, bg, 1u);
            } else {
                h_text_c(x + 14, y + 24, b, fg, bg, 1u);
            }
        }
        if (sp->flags & J6_STF_TIE) cv_rect(x - 2, y + 44, 8, 3, sel ? H_BG : H_ACC);
        if (j6_phr_on(sp->phrase)) cv_rect(x + 11, y + 50, 6, 4, H_JORG);
        if (sp->spare >= 1u && sp->spare <= 9u) cv_rect(x + 22, y + 4, 4, 4, H_OK);
    }
    if (st.sel_step != J6_NONE) {
        if (ui.glo) {
            h_text(4, 150, "GLO+ F3cp G3pst A3ins B3clr", H_ACC, H_BG);
            h_text(4, 164, "C4:x2 D4:del E4:undo F4:prob", H_ACC, H_BG);
        } else {
            /* Step Note Inspector: show exact pitches and step phrase */
            const j6_step_t *ss = &pat->step[st.sel_step];
            uint32_t ni, cnt = 0;
            p = h_cat(b, "Notes:");
            for (ni = 0; ni < J6_STEP_NOTES; ni++) {
                if (ss->note[ni] == J6_NO_NOTE) continue;
                p = h_cat(p, " ");
                p = h_note(p, ss->note[ni]);
                cnt++;
            }
            if (!cnt) h_cat(p, (ss->flags & J6_STF_TIE) ? " (tie)" : " (empty)");
            h_text(4, 150, b, cnt ? H_TXT : H_DIM, H_BG);
            if (j6_phr_on(ss->phrase)) {
                p = h_cat(b, "Step phr S");
                p = h_num(p, (int32_t)j6_phr_style(ss->phrase));
                p = h_cat(p, " V");
                p = h_num(p, (int32_t)j6_phr_var(ss->phrase));
                h_text(4, 164, b, H_JORG, H_BG);
            } else {
                h_text(4, 164, "ENV: tie   SEQ: done", H_DIM, H_BG);
            }
        }
    } else if (ui.glo) {
        h_text(4, 150, "GLO+ F3/G3:Last  A3/B3:Beat", H_ACC, H_BG);
        h_text(4, 164, "C4/D4:Shuffle   E4:Undo", H_ACC, H_BG);
    } else {
        h_text(4, 150, "PRESETS: step  +GLO: tools", H_DIM, H_BG);
        h_text(4, 164, "OCT: page   SEQ: patterns", H_DIM, H_BG);
    }
}
static uint32_t key_seq(void)
{
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t h = 2166136261u, i;
    const uint8_t *b = (const uint8_t *)&pat->step[ui.seq_page * 16u];
    for (i = 0; i < 16u * sizeof(j6_step_t); i++) h = h_mix(h, b[i]);
    h = h_mix(h, ui.seq_page | (uint32_t)pat->last << 8 | (uint32_t)st.sel_step << 16 | (uint32_t)ui.glo << 24);
    h = h_mix(h, st.step_now);
    return h_mix(h, (uint32_t)j6_engine_get(J6_P_CHORD_SET));
}

static uint32_t pat_has_notes(uint32_t idx)
{
    const j6_pattern_t *p = j6_engine_pattern(idx);
    uint32_t s;
    for (s = 0; s < p->last && s < J6_STEPS; s++)
        if (p->step[s].note[0] != J6_NO_NOTE) return 1;
    return 0;
}
static void body_patterns(void)
{
    uint32_t r, c, clen = j6_engine_chain_len(), cpos = j6_engine_chain_pos(), con = j6_engine_chain_on();
    char b[40];
    for (c = 0; c < 8u; c++) {
        b[0] = (char)('1' + c);
        b[1] = 0;
        h_text_c(38 + (int32_t)c * 25, 0, b, H_DIM, H_BG, 1u);
    }
    for (r = 0; r < 8u; r++) {
        b[0] = (char)('A' + r);
        b[1] = 0;
        h_text(8, 17 + (int32_t)r * 16, b, H_DIM, H_BG);
        for (c = 0; c < 8u; c++) {
            uint32_t idx = r * 8u + c, cur = idx == st.pattern, q = idx == st.queued;
            uint32_t dst = ui.pat_copy_dst == idx;
            uint32_t dirty = (st.dirty[idx / 32u] >> (idx % 32u)) & 1u;
            int32_t x = 27 + (int32_t)c * 25, y = 18 + (int32_t)r * 16;
            uint16_t bg = cur ? H_ACC : pat_has_notes(idx) ? H_PANEL2 : H_PANEL;
            cv_rect(x, y, 20, 14, bg);
            if (dst) h_frame(x, y, 20, 14, H_JORG);
            else if (q) h_frame(x, y, 20, 14, H_OK);
            if (dirty) cv_rect(x + 15, y + 2, 3, 3, cur ? H_BG : H_JRED);
        }
    }
    if (ui.pat_copy_dst < J6_PATTERNS) {
        char p1[4], p2[4], *p = h_cat(b, "Copy ");
        h_pat(p1, st.pattern);
        h_pat(p2, ui.pat_copy_dst);
        p = h_cat(p, p1);
        p = h_cat(p, "->");
        p = h_cat(p, p2);
        h_cat(p, " GLO+G3:go");
        h_text(6, 150, b, H_JORG, H_BG);
        h_text(6, 164, "PRESETS: dst  GLO+F3: cancel", H_DIM, H_BG);
    } else if (ui.glo) {
        h_text(6, 150, "GLO+ F3:copy G3:go A3:+chain", H_ACC, H_BG);
        h_text(6, 164, "B3:-chain  C4:on/off D4:clr", H_ACC, H_BG);
    } else if (clen) {
        uint32_t i;
        int32_t x = 6;
        x = h_text(x, 149, con ? "SONG " : "CHN  ", con ? H_OK : H_DIM, H_BG);
        for (i = 0; i < clen && x < 216; i++) {
            j6_chain_step_t cs = j6_engine_chain_get(i);
            char tok[8], *tp = h_pat(tok, cs.pat);
            if (cs.reps > 1u) {
                *tp++ = 'x';
                h_num(tp, cs.reps);
            }
            x = h_text(x, 149, tok, i == cpos ? H_OK : H_TXT, H_BG) + 4;
        }
        h_text(6, 164, "Hold GLO for copy/chain", H_DIM, H_BG);
    } else {
        h_text(6, 150, "PRESETS: pattern +GLO: bank", H_DIM, H_BG);
        h_text(6, 164, "Hold GLO for copy & chains", H_DIM, H_BG);
    }
}
static uint32_t key_patterns(void)
{
    uint32_t h = 2166136261u, i, clen = j6_engine_chain_len();
    h = h_mix(h, st.pattern | (uint32_t)st.queued << 8 | (uint32_t)ui.pat_copy_dst << 16 | (uint32_t)ui.glo << 24);
    h = h_mix(h, clen | (j6_engine_chain_on() << 8) | (j6_engine_chain_pos() << 16));
    for (i = 0; i < clen; i++) {
        j6_chain_step_t cs = j6_engine_chain_get(i);
        h = h_mix(h, cs.pat | ((uint32_t)cs.reps << 8));
    }
    h = h_mix(h, st.dirty[0]);
    h = h_mix(h, st.dirty[1]);
    for (i = 0; i < J6_PATTERNS; i++) h = h_mix(h, pat_has_notes(i));
    return h;
}

static void body_sounds(void)
{
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t cur = pat->sound, bank = cur / 8u, i;
    char b[32], *p;
    for (i = 0; i < 8u; i++) {
        b[0] = (char)('A' + i);
        b[1] = 0;
        h_pill(8 + (int32_t)i * 28, 2, b, i == bank, H_ACC);
    }
    for (i = 0; i < 8u; i++) {
        uint32_t s = bank * 8u + i, now = s == cur;
        int32_t y = 24 + (int32_t)i * 17;
        uint16_t bg = now ? H_ACC : H_BG;
        cv_rect(6, y, 228, 17, bg);
        p = h_pat(b, s);
        p = h_cat(p, "  ");
        h_cat(p, j6_sounds[s].name);
        h_text(12, y + 1, b, now ? H_BG : H_TXT, bg);
    }
    h_text(8, 162, "PRESETS: sound  LFO: edit", H_DIM, H_BG);
}
static uint32_t key_sounds(void) { return h_mix(2166136261u, j6_engine_pattern(st.pattern)->sound); }

static void body_sound_edit(void)
{
    static const char *const BNM[3] = {"DCO", "ENV", "LFO"};
    static const char *const HPF_NM[4] = {"Flat", "Boost", "240Hz", "720Hz"};
    static const char *const CH_NM[4] = {"Off", "I", "II", "I+II"};
    const j6_pattern_t *pat = j6_engine_pattern(st.pattern);
    uint32_t row = se_row(), i;
    char b[32], *p;
    for (i = 0; i < 3u; i++) h_pill(10 + (int32_t)i * 48, 4, BNM[i], i == ui.snd_bank, H_ACC);
    h_text_r(230, 6, j6_sounds[pat->sound % J6_SOUNDS].name, H_TXT, H_BG);
    for (i = 0; i < 4u; i++) {
        uint32_t pid = SE_PARAM[row][i];
        int32_t y = 32 + (int32_t)i * 30, v = j6_engine_get(pid);
        int32_t mx = (pid == J6_P_HPF || pid == J6_P_CHORUS) ? 3 : 127;
        h_text(10, y, SE_LABEL[row][i], H_DIM, H_BG);
        h_bar(66, y + 4, 114, 8, v, mx, row == 2u ? H_JORG : H_ACC);
        if (pid == J6_P_HPF) h_cat(b, HPF_NM[v & 3]);
        else if (pid == J6_P_CHORUS) h_cat(b, CH_NM[v & 3]);
        else { p = h_num(b, v); *p = 0; }
        h_text_r(230, y, b, H_TXT, H_BG);
    }
    h_text(8, 160, ui.snd_bank == 0u ? "PRESETS: tab  +GLO:HPF/Chor" : "PRESETS: DCO/ENV/LFO  K1-K4", H_DIM, H_BG);
}
static uint32_t key_sound_edit(void)
{
    uint32_t h = 2166136261u, i, row = se_row();
    h = h_mix(h, ui.snd_bank | (uint32_t)ui.glo << 4 | (uint32_t)j6_engine_pattern(st.pattern)->sound << 8);
    for (i = 0; i < 4u; i++) h = h_mix(h, (uint32_t)j6_engine_get(SE_PARAM[row][i]));
    return h;
}

static void body_fx(void)
{
    char b[32], *p;
    int32_t dt = knobv[J6_KNOB_DLY_TIME], sync = j6_engine_get(J6_P_DSYNC);
    h_text(10, 6, "DELAY", H_ACC, H_BG);
    h_text(10, 28, "Level", H_DIM, H_BG);
    h_bar(80, 32, 140, 8, knobv[J6_KNOB_DLY_LEVEL], 127, H_TXT);
    h_text(10, 50, "Time", H_DIM, H_BG);
    if (sync) {
        static const char *const NV[J6_DSYNC_VALUES] = {"1/32", "1/16T", "1/16", "1/8T", "1/16.", "1/8",
                                                        "1/4T", "1/8.", "1/4", "1/2T", "1/4.", "1/2"};
        p = h_cat(b, NV[(uint32_t)dt * J6_DSYNC_VALUES / 128u]);
        h_cat(p, " (tempo sync)");
    } else {
        p = h_num(b, dt);
        h_cat(p, " / 127");
    }
    h_text(80, 50, b, H_TXT, H_BG);
    h_text(10, 90, "REVERB", H_ACC, H_BG);
    h_text(10, 112, "Level", H_DIM, H_BG);
    h_bar(80, 116, 140, 8, knobv[J6_KNOB_REV_LEVEL], 127, H_TXT);
    h_text(10, 134, "Time", H_DIM, H_BG);
    h_bar(80, 138, 140, 8, knobv[J6_KNOB_REV_TIME], 127, H_TXT);
    h_text(10, 160, "K3 / K4, hold GLO for time", H_DIM, H_BG);
}
static uint32_t key_fx(void)
{
    uint32_t h = 2166136261u, i;
    for (i = 4; i < 8u; i++) h = h_mix(h, (uint32_t)knobv[i]);
    return h_mix(h, (uint32_t)j6_engine_get(J6_P_DSYNC));
}

#define SET_ROWS 8u
static void body_settings(void)
{
    uint32_t r;
    char b[24];
    for (r = 0; r < SET_ROWS && ui.set_top + r < SET_N; r++) {
        const hera_item_t *it = &SET_ITEMS[ui.set_top + r];
        int32_t y = 2 + (int32_t)r * 22;
        uint32_t cur = ui.set_top + r == ui.set_cursor;
        if (it->id < 0) {
            h_text(8, y + 4, it->label, H_ACC, H_BG);
            cv_rect(8, y + 20, 224, 1, H_LINE);
            continue;
        }
        cv_rect(2, y, 236, 21, cur ? H_PANEL2 : H_BG);
        if (cur) cv_rect(2, y, 3, 21, H_ACC);
        if (is_act(it->id)) {                  /* an action: held SAVE confirms, the row fills as you hold */
            uint16_t bg = cur ? H_PANEL2 : H_BG, rbg = bg;
            if (cur && ui.act_pct) {
                cv_rect(5, y, (233 * (int32_t)ui.act_pct) / 100, 21, H_JRED);
                bg = H_JRED;
                rbg = ui.act_pct >= 65u ? H_JRED : H_PANEL2;
            }
            h_text(10, y + 3, it->label, H_TXT, bg);
            h_text_r(232, y + 3, cur ? "hold SAVE" : "", cur ? (ui.act_pct ? H_TXT : H_JRED) : H_DIM, rbg);
            continue;
        }
        h_text(10, y + 3, it->label, H_TXT, cur ? H_PANEL2 : H_BG);
        h_value(b, (uint32_t)it->id, j6_engine_get((uint32_t)it->id));
        h_text_r(232, y + 3, b, cur ? H_ACC : H_DIM, cur ? H_PANEL2 : H_BG);
    }
}
static uint32_t key_settings(void)
{
    uint32_t h = 2166136261u, i;
    h = h_mix(h, ui.set_cursor | (uint32_t)ui.set_top << 8 | (uint32_t)ui.act_pct << 16);
    for (i = 0; i < SET_N; i++)
        if (SET_ITEMS[i].id >= 0 && !is_act(SET_ITEMS[i].id)) h = h_mix(h, (uint32_t)j6_engine_get((uint32_t)SET_ITEMS[i].id));
    return h;
}

static void draw_body(void)
{
    uint32_t half, rows = ui.page == PG_PLAY ? 132u : 180u;
    for (half = 0; half * 90u < rows; half++) {
        uint32_t h = rows - half * 90u > 90u ? 90u : rows - half * 90u;
        cv_begin(240, h, H_BG);
        cv_oy = -(int32_t)(half * 90u);
        switch (ui.page) {
        case PG_PLAY: body_play(); break;
        case PG_CHORDS: body_chords(); break;
        case PG_PHRASE: body_phrase(); break;
        case PG_SEQ: body_seq(); break;
        case PG_PATTERNS: body_patterns(); break;
        case PG_SOUNDS: body_sounds(); break;
        case PG_SOUND_EDIT: body_sound_edit(); break;
        case PG_FX: body_fx(); break;
        default: body_settings(); break;
        }
        cv_oy = 0;
        cv_blit(0, 20u + half * 90u);
    }
}
static uint32_t key_body(void)
{
    uint32_t k;
    switch (ui.page) {
    case PG_PLAY: k = key_play(); break;
    case PG_CHORDS: k = key_chords(); break;
    case PG_PHRASE: k = key_phrase(); break;
    case PG_SEQ: k = key_seq(); break;
    case PG_PATTERNS: k = key_patterns(); break;
    case PG_SOUNDS: k = key_sounds(); break;
    case PG_SOUND_EDIT: k = key_sound_edit(); break;
    case PG_FX: k = key_fx(); break;
    default: k = key_settings(); break;
    }
    return h_mix(k, ui.page);
}
static uint32_t key_top(void)
{
    int32_t batt = platform_batt_pct();
    uint32_t h = 2166136261u;
    h = h_mix(h, st.pattern | (uint32_t)st.queued << 8 | (uint32_t)st.seq_state << 16 | (uint32_t)st.recording << 24);
    h = h_mix(h, st.recording ? (uint32_t)st.step_now : 0u);
    h = h_mix(h, st.tempo10 | (uint32_t)st.ext_clock << 16 | (uint32_t)st.countin_left << 20);
    h = h_mix(h, (st.dirty[st.pattern / 32u] >> (st.pattern % 32u)) & 1u);
    h = h_mix(h, (uint32_t)(batt >= 0 ? batt / 5 + 1 : 0));
    return h_mix(h, ui.page);
}
static uint32_t key_bottom(void)
{
    uint32_t h = 2166136261u, i;
    int32_t pop = ui.popup_until && (int32_t)(ui.popup_until - fm1_ms) > 0;
    if (!pop) ui.popup_until = 0;
    h = h_mix(h, (uint32_t)pop | ui.glo << 1 | (uint32_t)(ui.page == PG_SETTINGS) << 2 |
                     (uint32_t)(ui.page == PG_SOUND_EDIT) << 3 | (uint32_t)ui.snd_bank << 4);
    if (pop) return h_mixs(h, ui.popup);
    if (ui.page == PG_SETTINGS) return h_mix(h, ui.set_cursor);
    if (ui.page == PG_SOUND_EDIT) {
        uint32_t row = se_row();
        for (i = 0; i < 4u; i++) h = h_mix(h, (uint32_t)j6_engine_get(SE_PARAM[row][i]));
        return h;
    }
    for (i = 0; i < 8u; i++) h = h_mix(h, (uint32_t)knobv[i]);
    return h;
}

/* redraw what changed; call ~30 times a second from the main loop */
static void ui_draw(void)
{
    uint32_t k, i;
    j6_engine_status(&st);
    for (i = 0; i < 8u; i++) knobv[i] = j6_engine_get(J6_P_KNOB0 + i);
    if (ui.force) {
        ui.key_top = ui.key_body = ui.key_bot = ui.key_scope = 0;
        ui.force = 0;
    }
    if ((k = key_top()) != ui.key_top) {
        draw_top();
        ui.key_top = k;
    }
    if ((k = key_body()) != ui.key_body) {
        draw_body();
        ui.key_body = k;
        ui.key_scope = 0;
    }
    if ((k = key_bottom()) != ui.key_bot) {
        draw_bottom();
        ui.key_bot = k;
    }
    if (ui.page == PG_PLAY) {                /* live while anything sounds, then one flat frame */
        uint32_t live = st.voices || !st.fx_idle;
        if (live || ui.key_scope != 1u) {
            draw_scope();
            ui.key_scope = live ? 2u : 1u;
        }
    }
}

static void hera_save_globals(void);
static void ui_page(uint32_t pg)
{
    if (ui.page == PG_SETTINGS && pg != PG_SETTINGS) hera_save_globals();   /* PS-3: a menu is left */
    ui.page = (uint8_t)pg;
    ui.force = 1;
}
