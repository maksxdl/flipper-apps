/*
 * Radio Lab - pocket course about Sub-GHz radio for Flipper Zero.
 *
 * 8 short lessons. Each lesson is a few pages of text and animated
 * diagrams (some react to Up/Down/OK), then a 3 question quiz. Passed
 * lessons get a check mark; progress is saved on the SD card.
 * The last lesson is a live scope that shows real pulses from the air.
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_subghz.h>

#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "art.h"

#define TAG "RadioLab"
#define FRAME_MS 80
#define LAB_DIR EXT_PATH("apps_data/radio_lab")
#define LAB_FILE EXT_PATH("apps_data/radio_lab/progress.txt")
#define RING 512

/* ---------- content ---------- */

typedef enum {
    AnimNone,
    AnimWave,
    AnimBands,
    AnimAm,
    AnimOok,
    AnimFm,
    AnimPulse,
    AnimRoll,
    AnimRssi,
    AnimLive,
} AnimId;

typedef struct {
    uint8_t anim; /* AnimNone = text page */
    const char* text; /* body for text pages, one-line caption for anim pages */
} LabPage;

typedef struct {
    const char* q;
    const char* opt[3];
    uint8_t correct;
} LabQuiz;

typedef struct {
    const char* title;
    const uint8_t* icon;
    const LabPage* pages;
    uint8_t page_count;
    const LabQuiz* quiz;
    uint8_t quiz_count;
} LabLesson;

static const LabPage p_waves[] = {
    {AnimNone,
     "A radio wave is an electric and magnetic field that swings back and forth. "
     "Frequency is how many swings per second, in hertz (Hz)."},
    {AnimWave, "Up/Down: frequency"},
    {AnimNone,
     "433.92 MHz = 433 920 000 swings per second. Wavelength = speed of light / f, "
     "so at 433 MHz one wave is about 69 cm. A quarter-wave antenna is ~17 cm."},
};
static const LabQuiz q_waves[] = {
    {"433.92 MHz means...", {"433.92 M swings/s", "433 m long wave", "433 watts"}, 0},
    {"Higher frequency gives a...", {"Longer wave", "Shorter wave", "Same wave"}, 1},
    {"Quarter-wave antenna at 433 MHz?", {"About 1.7 m", "About 4 cm", "About 17 cm"}, 2},
};

static const LabPage p_bands[] = {
    {AnimNone,
     "Flipper's CC1101 chip works below 1 GHz in three ranges: 300-348, 387-464 "
     "and 779-928 MHz. That is why the menu says Sub-GHz."},
    {AnimBands, "Up/Down: pick a band"},
    {AnimNone,
     "ISM bands are shared and license-free. In Europe gates and doorbells sit on "
     "433.92 and 868 MHz, in the USA on 315 and 915. Transmit only where it is legal."},
};
static const LabQuiz q_bands[] = {
    {"Typical EU gate remote?", {"433.92 MHz", "2400 MHz", "88 MHz"}, 0},
    {"Which is outside CC1101 range?", {"315 MHz", "2.4 GHz", "868 MHz"}, 1},
    {"ISM bands are...", {"Military only", "For TV", "Shared, no license"}, 2},
};

static const LabPage p_am[] = {
    {AnimNone,
     "AM (amplitude modulation) carries data by changing how strong the wave is. "
     "The frequency stays the same."},
    {AnimAm, "Strength = data"},
    {AnimNone,
     "OOK (on-off keying) is the simplest AM: carrier on = 1, carrier off = 0. "
     "Most cheap remotes use it. In Flipper it is the AM650 / AM270 preset."},
    {AnimOok, "OK: new bits"},
};
static const LabQuiz q_am[] = {
    {"In OOK a 1 is sent as...", {"Carrier on", "Higher freq", "Phase flip"}, 0},
    {"OOK is a kind of...", {"FM", "AM", "Wi-Fi"}, 1},
    {"Flipper preset for OOK remotes?", {"FM238", "GFSK", "AM650"}, 2},
};

static const LabPage p_fm[] = {
    {AnimNone,
     "FM keeps the strength fixed and shifts the frequency a little up and down. "
     "It handles noise and fading better than AM."},
    {AnimFm, "Fast = 1, slow = 0"},
    {AnimNone,
     "2-FSK uses one frequency for 0 and another for 1. Deviation is how far it "
     "shifts: FM238 means 2.38 kHz. Car fobs and many sensors use FSK."},
};
static const LabQuiz q_fm[] = {
    {"FSK sends bits by changing...", {"Frequency", "Volume", "Antenna"}, 0},
    {"FM238 preset deviation is...", {"238 MHz", "2.38 kHz", "23.8 Hz"}, 1},
    {"AM650 shows nothing. Try...", {"Reboot", "Louder TX", "An FM preset"}, 2},
};

static const LabPage p_pulse[] = {
    {AnimNone,
     "Remotes turn bits into pulses of different length. The base unit is TE, "
     "usually 200-500 microseconds."},
    {AnimPulse, "Up/Down: switch code"},
    {AnimNone,
     "PWM (Princeton style): 1 = long high + short low, 0 = short high + long low. "
     "Manchester: 0 = high to low, 1 = low to high. Decoders match these timings."},
};
static const LabQuiz q_pulse[] = {
    {"TE stands for...", {"Time element", "Total energy", "TX enable"}, 0},
    {"PWM 1 looks like...", {"Short high", "Long high", "No pulse"}, 1},
    {"Decoders recognize remotes by...", {"Colour", "Battery", "Pulse timings"}, 2},
};

static const LabPage p_roll[] = {
    {AnimNone,
     "Fixed code: the remote sends the same packet every time. Anyone who records "
     "it can replay it later."},
    {AnimRoll, "Replay a recording"},
    {AnimNone,
     "Rolling code (KeeLoq and others): an encrypted counter changes every press "
     "and the receiver rejects old codes. Test your own remote with KeyCheck."},
};
static const LabQuiz q_roll[] = {
    {"Replaying a rolling code...", {"Usually fails", "Always opens", "Breaks remote"}, 0},
    {"Fixed codes are weak because...", {"They use FM", "Code repeats", "Too long"}, 1},
    {"KeeLoq is a...", {"Frequency", "Fixed code", "Rolling code"}, 2},
};

static const LabPage p_rssi[] = {
    {AnimNone,
     "RSSI is received signal strength in dBm. Closer to zero is stronger: "
     "-40 dBm is loud, -95 dBm is barely there."},
    {AnimRssi, "Up/Down: move Flipper"},
    {AnimNone,
     "Every +10 dB is 10x more power. In open space doubling the distance costs "
     "about 6 dB. RadioFox uses this to find a transmitter."},
};
static const LabQuiz q_rssi[] = {
    {"Which signal is strongest?", {"-50 dBm", "-80 dBm", "-100 dBm"}, 0},
    {"+10 dB means...", {"2x power", "10x power", "+10 watts"}, 1},
    {"Double distance in open air?", {"No change", "-50 dB", "About -6 dB"}, 2},
};

static const LabPage p_live[] = {
    {AnimNone,
     "Real signals now. The scope shows what the radio hears in OOK mode. Press a "
     "remote or doorbell near the Flipper and watch the pulses. Hold OK to pause."},
    {AnimLive, "^v zoom  OK freq"},
};

static const LabLesson lessons[] = {
    {"Radio waves", art_wave, p_waves, COUNT_OF(p_waves), q_waves, COUNT_OF(q_waves)},
    {"Sub-GHz bands", art_bands, p_bands, COUNT_OF(p_bands), q_bands, COUNT_OF(q_bands)},
    {"AM and OOK", art_am, p_am, COUNT_OF(p_am), q_am, COUNT_OF(q_am)},
    {"FM and FSK", art_fm, p_fm, COUNT_OF(p_fm), q_fm, COUNT_OF(q_fm)},
    {"Bits as pulses", art_pulse, p_pulse, COUNT_OF(p_pulse), q_pulse, COUNT_OF(q_pulse)},
    {"Fixed vs rolling", art_roll, p_roll, COUNT_OF(p_roll), q_roll, COUNT_OF(q_roll)},
    {"RSSI and dBm", art_bars, p_rssi, COUNT_OF(p_rssi), q_rssi, COUNT_OF(q_rssi)},
    {"Live air", art_scope, p_live, COUNT_OF(p_live), NULL, 0},
};
#define LESSON_COUNT COUNT_OF(lessons)

static const int8_t sin_tab[64] = {
    0,    10,   20,   29,   38,   47,   56,   63,  71,  77,  83,  88,  92,  96,  98,  100,
    100,  100,  98,   96,   92,   88,   83,   77,  71,  63,  56,  47,  38,  29,  20,  10,
    0,    -10,  -20,  -29,  -38,  -47,  -56,  -63, -71, -77, -83, -88, -92, -96, -98, -100,
    -100, -100, -98,  -96,  -92,  -88,  -83,  -77, -71, -63, -56, -47, -38, -29, -20, -10,
};

/* phase: 256 = one full cycle */
static int lab_sin(int32_t phase) {
    return sin_tab[((phase % 256 + 256) % 256) >> 2];
}

static const uint32_t live_freqs[] = {433920000, 315000000, 868350000, 433420000};
static const uint16_t live_scales[] = {20, 50, 100, 200, 500}; /* microseconds per pixel */

/* ---------- app ---------- */

typedef enum {
    ScreenMenu,
    ScreenPage,
    ScreenQuiz,
    ScreenScore,
} LabScreen;

typedef enum {
    LabEventInput,
    LabEventFrame,
} LabEventType;

typedef struct {
    LabEventType type;
    InputEvent input;
} LabEvent;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    FuriTimer* timer;
    NotificationApp* notif;

    const SubGhzDevice* device;
    bool rx_on;

    uint32_t done_mask;

    LabScreen screen;
    uint8_t menu_idx;
    uint8_t lesson;
    uint8_t page;
    int8_t scroll;
    int8_t param;
    uint8_t bits;
    uint32_t frame;

    uint8_t q_idx;
    uint8_t q_sel;
    bool q_answered;
    uint8_t score;

    /* live scope */
    volatile int32_t ring[RING];
    volatile uint32_t ring_head;
    volatile bool freeze;
    uint8_t live_freq;
    uint8_t live_scale;
    float rssi;

    bool running;
} RadioLab;

/* ---------- progress ---------- */

static void lab_load(RadioLab* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LAB_FILE, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char buf[16] = {0};
        storage_file_read(file, buf, sizeof(buf) - 1);
        app->done_mask = (uint32_t)strtoul(buf, NULL, 10);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void lab_save(RadioLab* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, EXT_PATH("apps_data"));
    storage_common_mkdir(storage, LAB_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LAB_FILE, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%lu\n", (unsigned long)app->done_mask);
        if(n > 0) storage_file_write(file, buf, (size_t)n);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static uint8_t lab_done_count(RadioLab* app) {
    uint8_t n = 0;
    for(size_t i = 0; i < LESSON_COUNT; i++) {
        if(app->done_mask & (1UL << i)) n++;
    }
    return n;
}

/* ---------- radio for the live page ---------- */

static void lab_capture_cb(bool level, uint32_t duration, void* ctx) {
    RadioLab* app = ctx;
    if(app->freeze) return;
    uint32_t i = app->ring_head;
    if(duration > 100000) duration = 100000;
    app->ring[i] = level ? (int32_t)duration : -(int32_t)duration;
    app->ring_head = (i + 1) % RING;
}

static void lab_rx_stop(RadioLab* app) {
    if(!app->rx_on) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_devices_idle(app->device);
    app->rx_on = false;
}

static void lab_rx_start(RadioLab* app) {
    lab_rx_stop(app);
    for(int i = 0; i < RING; i++)
        app->ring[i] = 0;
    app->ring_head = 0;
    app->freeze = false;
    subghz_devices_reset(app->device);
    subghz_devices_idle(app->device);
    subghz_devices_load_preset(app->device, FuriHalSubGhzPresetOok650Async, NULL);
    subghz_devices_set_frequency(app->device, live_freqs[app->live_freq]);
    subghz_devices_start_async_rx(app->device, lab_capture_cb, app);
    app->rx_on = true;
}

/* ---------- text ---------- */

static int lab_wrap(
    Canvas* canvas,
    int x,
    int y,
    int w,
    int lh,
    const char* text,
    int skip,
    int max_lines) {
    char buf[64];
    int line = 0;
    const char* p = text;
    while(*p) {
        size_t fit = 0, brk = 0;
        while(p[fit] && p[fit] != '\n' && fit < sizeof(buf) - 1) {
            memcpy(buf, p, fit + 1);
            buf[fit + 1] = '\0';
            if(canvas_string_width(canvas, buf) > w) break;
            fit++;
            if(p[fit] == ' ' || p[fit] == '\0' || p[fit] == '\n') brk = fit;
        }
        size_t take;
        if(p[fit] == '\0' || p[fit] == '\n') {
            take = fit;
        } else {
            take = brk ? brk : (fit ? fit : 1);
        }
        memcpy(buf, p, take);
        buf[take] = '\0';
        if(line >= skip && line < skip + max_lines) {
            canvas_draw_str(canvas, x, y + (line - skip) * lh, buf);
        }
        line++;
        p += take;
        while(*p == ' ')
            p++;
        if(*p == '\n') p++;
    }
    return line;
}

/* ---------- animations ---------- */

static void anim_wave(Canvas* c, RadioLab* app) {
    int cyc = 1 + app->param; /* 1..6 cycles across the box */
    const int x0 = 4, w = 120, cy = 28, amp = 11;
    int py = 0;
    for(int x = 0; x <= w; x++) {
        int y = cy - amp * lab_sin(x * cyc * 256 / w + (int)app->frame * 8) / 100;
        if(x) canvas_draw_line(c, x0 + x - 1, py, x0 + x, y);
        py = y;
    }
    /* one-wavelength bracket */
    int lw = w / cyc;
    canvas_draw_line(c, x0, 43, x0 + lw, 43);
    canvas_draw_line(c, x0, 41, x0, 45);
    canvas_draw_line(c, x0 + lw, 41, x0 + lw, 45);
    canvas_set_font(c, FontSecondary);
    char buf[16];
    snprintf(buf, sizeof(buf), "f x%d", cyc);
    canvas_draw_str_aligned(c, 126, 16, AlignRight, AlignTop, buf);
    if(lw > 34) canvas_draw_str(c, x0 + 3, 42, "1 wave");
}

static void anim_bands(Canvas* c, RadioLab* app) {
    static const struct {
        uint16_t mhz;
        const char* label;
    } marks[] = {
        {315, "315: USA gates, cars"},
        {434, "433.92: EU remotes"},
        {868, "868: EU sensors, alarms"},
        {915, "915: USA ISM"},
    };
    const int ax = 4, aw = 120, ay = 38;
    canvas_draw_line(c, ax, ay, ax + aw, ay);
    for(int m = 0; m <= 1000; m += 100) {
        int x = ax + m * aw / 1000;
        canvas_draw_line(c, x, ay, x, ay + (m % 500 == 0 ? 3 : 1));
    }
    /* CC1101 ranges */
    const uint16_t rng[3][2] = {{300, 348}, {387, 464}, {779, 928}};
    for(int i = 0; i < 3; i++) {
        int x1 = ax + rng[i][0] * aw / 1000;
        int x2 = ax + rng[i][1] * aw / 1000;
        canvas_draw_box(c, x1, ay - 5, x2 - x1 + 1, 5);
    }
    canvas_set_font(c, FontSecondary);
    canvas_draw_str(c, ax, ay + 10, "0");
    canvas_draw_str_aligned(c, ax + aw / 2, ay + 10, AlignCenter, AlignBottom, "500");
    canvas_draw_str_aligned(c, ax + aw, ay + 10, AlignRight, AlignBottom, "1000MHz");

    int sel = ((app->param % 4) + 4) % 4;
    int mx = ax + marks[sel].mhz * aw / 1000;
    int bob = (app->frame / 3) % 2;
    for(int i = 0; i < 4; i++) {
        canvas_draw_line(c, mx - 3 + i, ay - 11 + i + bob, mx + 3 - i, ay - 11 + i + bob);
    }
    canvas_draw_str_aligned(c, 64, 15, AlignCenter, AlignTop, marks[sel].label);
}

static void anim_am(Canvas* c, RadioLab* app) {
    const int x0 = 4, w = 120, cy = 30, amp = 13;
    int py = cy;
    for(int x = 0; x <= w; x++) {
        int env = 55 + 45 * lab_sin(x * 256 / w + (int)app->frame * 4) / 100;
        int y = cy - (amp * env / 100) * lab_sin(x * 256 * 10 / w) / 100;
        if(x) canvas_draw_line(c, x0 + x - 1, py, x0 + x, y);
        py = y;
        if(x % 4 == 0) {
            canvas_draw_dot(c, x0 + x, cy - amp * env / 100 - 2);
            canvas_draw_dot(c, x0 + x, cy + amp * env / 100 + 2);
        }
    }
}

static void anim_bits_row(Canvas* c, RadioLab* app, int x0, int bw, int n, int y) {
    canvas_set_font(c, FontSecondary);
    int cur = (app->frame / 6) % n;
    for(int i = 0; i < n; i++) {
        char d[2] = {((app->bits >> (n - 1 - i)) & 1) ? '1' : '0', 0};
        int cx = x0 + i * bw + bw / 2;
        if(i == cur) {
            canvas_draw_rbox(c, cx - 4, y - 8, 9, 10, 1);
            canvas_set_color(c, ColorWhite);
        }
        canvas_draw_str_aligned(c, cx, y, AlignCenter, AlignBottom, d);
        canvas_set_color(c, ColorBlack);
    }
}

static void anim_ook(Canvas* c, RadioLab* app) {
    const int x0 = 4, bw = 15, cy = 36, amp = 7;
    anim_bits_row(c, app, x0, bw, 8, 23);
    int py = cy;
    for(int i = 0; i < 8; i++) {
        bool one = (app->bits >> (7 - i)) & 1;
        for(int k = 0; k < bw; k++) {
            int x = x0 + i * bw + k;
            int y = one ? cy - amp * lab_sin(k * 256 * 3 / bw) / 100 : cy;
            if(x > x0) canvas_draw_line(c, x - 1, py, x, y);
            py = y;
        }
    }
}

static void anim_fm(Canvas* c, RadioLab* app) {
    const int x0 = 4, bw = 15, cy = 36, amp = 7;
    anim_bits_row(c, app, x0, bw, 8, 23);
    int32_t phase = 0;
    int py = cy;
    for(int i = 0; i < 8; i++) {
        bool one = (app->bits >> (7 - i)) & 1;
        int step = one ? 64 : 22;
        for(int k = 0; k < bw; k++) {
            int x = x0 + i * bw + k;
            int y = cy - amp * lab_sin(phase) / 100;
            phase += step;
            if(x > x0) canvas_draw_line(c, x - 1, py, x, y);
            py = y;
        }
    }
}

static void anim_pulse(Canvas* c, RadioLab* app) {
    const int n = 5, te = 4, bw = te * 4, x0 = 16, hi = 26, lo = 40;
    bool manchester = (app->param % 2) != 0;
    anim_bits_row(c, app, x0, bw, n, 23);
    canvas_set_font(c, FontSecondary);
    canvas_draw_str(c, 0, 30, "1");
    canvas_draw_str(c, 0, 43, "0");
    int level_prev = lo;
    for(int i = 0; i < n; i++) {
        bool one = (app->bits >> (n - 1 - i)) & 1;
        int bx = x0 + i * bw;
        int seg_len[2];
        int seg_lvl[2];
        if(manchester) {
            seg_len[0] = bw / 2;
            seg_len[1] = bw / 2;
            seg_lvl[0] = one ? lo : hi;
            seg_lvl[1] = one ? hi : lo;
        } else {
            seg_len[0] = one ? 3 * te : te;
            seg_len[1] = bw - seg_len[0];
            seg_lvl[0] = hi;
            seg_lvl[1] = lo;
        }
        int x = bx;
        for(int s = 0; s < 2; s++) {
            if(seg_lvl[s] != level_prev) canvas_draw_line(c, x, level_prev, x, seg_lvl[s]);
            canvas_draw_line(c, x, seg_lvl[s], x + seg_len[s], seg_lvl[s]);
            level_prev = seg_lvl[s];
            x += seg_len[s];
        }
        canvas_draw_dot(c, bx, lo + 3);
    }
    canvas_draw_str_aligned(c, 127, 36, AlignRight, AlignBottom, manchester ? "Manch." : "PWM");
}

static void anim_roll(Canvas* c, RadioLab* app) {
    uint32_t press = app->frame / 20;
    bool replay = (app->frame / 10) % 2;
    char buf[16];
    canvas_set_font(c, FontSecondary);
    canvas_draw_str_aligned(c, 32, 15, AlignCenter, AlignTop, "Fixed");
    canvas_draw_str_aligned(c, 96, 15, AlignCenter, AlignTop, "Rolling");
    canvas_draw_line(c, 64, 15, 64, 46);

    canvas_set_font(c, FontKeyboard);
    canvas_draw_str_aligned(c, 32, 26, AlignCenter, AlignTop, "A1B2C3");
    uint32_t h = (press + 7) * 2654435761UL;
    snprintf(buf, sizeof(buf), "%06lX", (unsigned long)(h >> 8) & 0xFFFFFF);
    canvas_draw_str_aligned(c, 96, 26, AlignCenter, AlignTop, buf);

    canvas_set_font(c, FontSecondary);
    if(replay) {
        canvas_draw_rbox(c, 8, 36, 48, 11, 2);
        canvas_draw_rframe(c, 72, 36, 48, 11, 2);
        canvas_set_color(c, ColorWhite);
        canvas_draw_str_aligned(c, 32, 45, AlignCenter, AlignBottom, "OPENS");
        canvas_set_color(c, ColorBlack);
        canvas_draw_str_aligned(c, 96, 45, AlignCenter, AlignBottom, "DENIED");
    } else {
        canvas_draw_str_aligned(c, 32, 45, AlignCenter, AlignBottom, "press");
        canvas_draw_str_aligned(c, 96, 45, AlignCenter, AlignBottom, "press");
    }
}

static void anim_rssi(Canvas* c, RadioLab* app) {
    static const uint8_t dist[] = {1, 2, 4, 8, 16, 32, 64};
    int idx = app->param;
    if(idx < 0) idx = 0;
    if(idx > 6) idx = 6;
    int dbm = -40 - 6 * idx;

    /* transmitter mast */
    canvas_draw_line(c, 6, 20, 6, 44);
    canvas_draw_line(c, 2, 44, 10, 44);
    canvas_draw_line(c, 3, 22, 9, 22);
    canvas_draw_disc(c, 6, 19, 2);
    /* waves travelling right */
    for(int i = 0; i < 3; i++) {
        int r = 4 + ((app->frame + i * 3) % 8) * 2;
        canvas_draw_circle(c, 6, 19, r);
    }
    /* flipper */
    int fx = 26 + idx * 8;
    canvas_set_color(c, ColorWhite);
    canvas_draw_box(c, fx - 1, 37, 16, 12);
    canvas_set_color(c, ColorBlack);
    canvas_draw_rframe(c, fx, 38, 14, 10, 2);
    canvas_draw_box(c, fx + 3, 40, 5, 4);

    char buf[20];
    canvas_set_font(c, FontPrimary);
    snprintf(buf, sizeof(buf), "%d dBm", dbm);
    canvas_draw_str_aligned(c, 126, 22, AlignRight, AlignBottom, buf);
    canvas_set_font(c, FontSecondary);
    snprintf(buf, sizeof(buf), "d = %u m", dist[idx]);
    canvas_draw_str_aligned(c, 126, 31, AlignRight, AlignBottom, buf);

    int lvl = (dbm + 100) * 40 / 60;
    canvas_draw_rframe(c, 84, 32, 42, 5, 1);
    if(lvl > 0) canvas_draw_box(c, 85, 33, lvl, 3);
}

static void anim_live(Canvas* c, RadioLab* app) {
    const int hi = 27, lo = 45;
    uint32_t scale = live_scales[app->live_scale];
    uint32_t head = app->ring_head;
    int x = 127;
    for(int n = 1; n < RING && x > 0; n++) {
        int32_t v = app->ring[(head + RING - n) % RING];
        if(v == 0) break;
        bool high = v > 0;
        uint32_t dur = high ? (uint32_t)v : (uint32_t)(-v);
        int w = (int)(dur / scale);
        if(w < 1) w = 1;
        int x1 = x - w;
        if(x1 < 0) x1 = 0;
        int y = high ? hi : lo;
        canvas_draw_line(c, x1, y, x, y);
        canvas_draw_line(c, x1, hi, x1, lo);
        x = x1;
    }
    char buf[32];
    uint32_t f = live_freqs[app->live_freq];
    canvas_set_font(c, FontSecondary);
    snprintf(
        buf,
        sizeof(buf),
        "%lu.%02lu %s",
        (unsigned long)(f / 1000000UL),
        (unsigned long)((f % 1000000UL) / 10000UL),
        app->freeze ? "STOP" : "");
    canvas_draw_str(c, 0, 22, buf);
    snprintf(buf, sizeof(buf), "%uus/px %d", (unsigned)scale, (int)app->rssi);
    canvas_draw_str_aligned(c, 127, 22, AlignRight, AlignBottom, buf);
}

static void lab_draw_anim(Canvas* c, RadioLab* app, uint8_t anim) {
    switch(anim) {
    case AnimWave:
        anim_wave(c, app);
        break;
    case AnimBands:
        anim_bands(c, app);
        break;
    case AnimAm:
        anim_am(c, app);
        break;
    case AnimOok:
        anim_ook(c, app);
        break;
    case AnimFm:
        anim_fm(c, app);
        break;
    case AnimPulse:
        anim_pulse(c, app);
        break;
    case AnimRoll:
        anim_roll(c, app);
        break;
    case AnimRssi:
        anim_rssi(c, app);
        break;
    case AnimLive:
        anim_live(c, app);
        break;
    default:
        break;
    }
}

/* ---------- screens ---------- */

static void lab_header(Canvas* c, const uint8_t* icon, const char* title, const char* right) {
    canvas_draw_xbm(c, 1, 1, 10, 10, icon);
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 14, 10, title);
    if(right) {
        canvas_set_font(c, FontSecondary);
        canvas_draw_str_aligned(c, 126, 10, AlignRight, AlignBottom, right);
    }
    canvas_draw_line(c, 0, 12, 127, 12);
}

static void lab_draw_menu(Canvas* c, RadioLab* app) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%u/%u", lab_done_count(app), (unsigned)LESSON_COUNT);
    lab_header(c, art_flask, "Radio Lab", buf);

    canvas_set_font(c, FontSecondary);
    const int rows = 4, rh = 12;
    int first = 0;
    if(app->menu_idx >= rows) first = app->menu_idx - rows + 1;
    for(int r = 0; r < rows; r++) {
        int i = first + r;
        if(i >= (int)LESSON_COUNT) break;
        int y = 14 + r * rh;
        bool sel = i == app->menu_idx;
        if(sel) {
            canvas_draw_rbox(c, 0, y, 123, rh - 1, 2);
            canvas_set_color(c, ColorWhite);
        }
        canvas_draw_xbm(c, 3, y, 10, 10, lessons[i].icon);
        snprintf(buf, sizeof(buf), "%d.", i + 1);
        canvas_draw_str(c, 16, y + 9, buf);
        canvas_draw_str(c, 27, y + 9, lessons[i].title);
        if(app->done_mask & (1UL << i)) {
            canvas_draw_xbm(c, 113, y + 2, ART_CHECK_W, ART_CHECK_H, art_check);
        }
        canvas_set_color(c, ColorBlack);
    }
    elements_scrollbar_pos(c, 127, 14, 48, app->menu_idx, LESSON_COUNT);
}

static void lab_draw_footer(Canvas* c, RadioLab* app) {
    const LabLesson* l = &lessons[app->lesson];
    int n = l->page_count + (l->quiz_count ? 1 : 0);
    int dot_w = 6;
    int x0 = 64 - (n * dot_w) / 2;
    for(int i = 0; i < n; i++) {
        int x = x0 + i * dot_w + 2;
        if(i == app->page) {
            canvas_draw_box(c, x - 1, 58, 4, 4);
        } else if(l->quiz_count && i == n - 1) {
            canvas_draw_frame(c, x - 1, 58, 4, 4); /* quiz */
        } else {
            canvas_draw_dot(c, x, 59);
            canvas_draw_dot(c, x + 1, 60);
            canvas_draw_dot(c, x, 60);
            canvas_draw_dot(c, x + 1, 59);
        }
    }
    canvas_set_font(c, FontSecondary);
    if(app->page > 0) canvas_draw_str(c, 1, 63, "<");
    bool last = app->page + 1 >= l->page_count;
    if(last) {
        canvas_draw_str_aligned(c, 127, 64, AlignRight, AlignBottom, l->quiz_count ? "Quiz >" : "Done >");
    } else {
        canvas_draw_str_aligned(c, 127, 64, AlignRight, AlignBottom, ">");
    }
}

static void lab_draw_page(Canvas* c, RadioLab* app) {
    const LabLesson* l = &lessons[app->lesson];
    const LabPage* p = &l->pages[app->page];
    char right[8];
    snprintf(right, sizeof(right), "%u/%u", app->page + 1, l->page_count);

    if(p->anim != AnimNone) {
        lab_draw_anim(c, app, p->anim);
        canvas_set_color(c, ColorWhite);
        canvas_draw_box(c, 0, 0, 128, 13);
        canvas_draw_box(c, 0, 49, 128, 15);
        canvas_set_color(c, ColorBlack);
    }
    lab_header(c, l->icon, l->title, right);

    if(p->anim == AnimNone) {
        canvas_set_font(c, FontSecondary);
        int total = lab_wrap(c, 2, 22, 120, 9, p->text, app->scroll, 4);
        if(total > 4) {
            if(app->scroll > total - 4) app->scroll = total - 4;
            elements_scrollbar_pos(c, 127, 14, 40, app->scroll, total - 3);
        }
    } else {
        canvas_set_font(c, FontSecondary);
        canvas_draw_str_aligned(c, 64, 56, AlignCenter, AlignBottom, p->text);
    }
    lab_draw_footer(c, app);
}

static void lab_draw_quiz(Canvas* c, RadioLab* app) {
    const LabLesson* l = &lessons[app->lesson];
    const LabQuiz* q = &l->quiz[app->q_idx];
    char right[12];
    snprintf(right, sizeof(right), "%u/%u", app->q_idx + 1, l->quiz_count);

    canvas_draw_xbm(c, 1, 1, 10, 10, art_help);
    canvas_set_font(c, FontSecondary);
    canvas_draw_str_aligned(c, 127, 8, AlignRight, AlignBottom, right);
    lab_wrap(c, 14, 8, 96, 9, q->q, 0, 2);
    canvas_draw_line(c, 0, 20, 127, 20);
    for(int i = 0; i < 3; i++) {
        int y = 22 + i * 11;
        bool sel = i == app->q_sel;
        bool right_ans = i == q->correct;
        if(app->q_answered && right_ans) {
            canvas_draw_rbox(c, 0, y, 128, 10, 2);
            canvas_set_color(c, ColorWhite);
        } else if(sel) {
            canvas_draw_rframe(c, 0, y, 128, 10, 2);
        }
        canvas_draw_str(c, 4, y + 8, q->opt[i]);
        if(app->q_answered) {
            if(right_ans) {
                canvas_draw_xbm(c, 118, y + 2, ART_CHECK_W, ART_CHECK_H, art_check);
            } else if(sel) {
                canvas_draw_line(c, 119, y + 2, 124, y + 7);
                canvas_draw_line(c, 124, y + 2, 119, y + 7);
            }
        }
        canvas_set_color(c, ColorBlack);
    }
    canvas_draw_str_aligned(
        c, 64, 64, AlignCenter, AlignBottom, app->q_answered ? "OK: next" : "OK: answer");
}

static void lab_draw_score(Canvas* c, RadioLab* app) {
    const LabLesson* l = &lessons[app->lesson];
    bool pass = app->score + 1 >= l->quiz_count;
    lab_header(c, l->icon, l->title, NULL);
    char buf[8];
    snprintf(buf, sizeof(buf), "%u/%u", app->score, l->quiz_count);
    canvas_set_font(c, FontBigNumbers);
    canvas_draw_str_aligned(c, 34, 38, AlignCenter, AlignBottom, buf);
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 66, 26, pass ? "Passed!" : "Not yet");
    canvas_set_font(c, FontSecondary);
    lab_wrap(c, 66, 36, 60, 9, pass ? "Lesson marked done." : "Read it again and retry.", 0, 2);
    elements_button_left(c, "Retry");
    elements_button_center(c, "Menu");
}

static void lab_draw_cb(Canvas* canvas, void* ctx) {
    RadioLab* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    switch(app->screen) {
    case ScreenMenu:
        lab_draw_menu(canvas, app);
        break;
    case ScreenPage:
        lab_draw_page(canvas, app);
        break;
    case ScreenQuiz:
        lab_draw_quiz(canvas, app);
        break;
    case ScreenScore:
        lab_draw_score(canvas, app);
        break;
    }
    furi_mutex_release(app->mutex);
}

/* ---------- navigation ---------- */

static uint8_t lab_cur_anim(RadioLab* app) {
    return lessons[app->lesson].pages[app->page].anim;
}

static void lab_open_page(RadioLab* app, uint8_t page) {
    app->page = page;
    app->scroll = 0;
    app->param = 0;
    if(lab_cur_anim(app) == AnimRssi) app->param = 2;
    if(lab_cur_anim(app) == AnimLive) {
        lab_rx_start(app);
    } else {
        lab_rx_stop(app);
    }
}

static void lab_mark_done(RadioLab* app) {
    if(!(app->done_mask & (1UL << app->lesson))) {
        app->done_mask |= 1UL << app->lesson;
        lab_save(app);
    }
}

static void lab_start_quiz(RadioLab* app) {
    lab_rx_stop(app);
    app->q_idx = 0;
    app->q_sel = 0;
    app->q_answered = false;
    app->score = 0;
    app->screen = ScreenQuiz;
}

static void lab_page_next(RadioLab* app) {
    const LabLesson* l = &lessons[app->lesson];
    if(app->page + 1 < l->page_count) {
        lab_open_page(app, app->page + 1);
    } else if(l->quiz_count) {
        lab_start_quiz(app);
    } else {
        lab_rx_stop(app);
        lab_mark_done(app);
        notification_message(app->notif, &sequence_success);
        app->screen = ScreenMenu;
    }
}

static void lab_page_input(RadioLab* app, InputEvent* in) {
    bool press = in->type == InputTypeShort;
    bool rep = press || in->type == InputTypeRepeat;
    uint8_t anim = lab_cur_anim(app);

    if(press && in->key == InputKeyBack) {
        lab_rx_stop(app);
        app->screen = ScreenMenu;
    } else if(press && in->key == InputKeyRight) {
        lab_page_next(app);
    } else if(press && in->key == InputKeyLeft) {
        if(app->page > 0) lab_open_page(app, app->page - 1);
    } else if(rep && (in->key == InputKeyUp || in->key == InputKeyDown)) {
        int d = in->key == InputKeyUp ? 1 : -1;
        switch(anim) {
        case AnimNone:
            app->scroll -= d;
            if(app->scroll < 0) app->scroll = 0;
            break;
        case AnimWave:
            app->param += d;
            if(app->param < 0) app->param = 0;
            if(app->param > 5) app->param = 5;
            break;
        case AnimRssi:
            app->param -= d; /* up = closer */
            if(app->param < 0) app->param = 0;
            if(app->param > 6) app->param = 6;
            break;
        case AnimLive: {
            int s = app->live_scale - d;
            if(s < 0) s = 0;
            if(s >= (int)COUNT_OF(live_scales)) s = COUNT_OF(live_scales) - 1;
            app->live_scale = s;
            break;
        }
        case AnimOok:
        case AnimFm:
            app->bits = (uint8_t)rand();
            break;
        default:
            app->param += d;
            break;
        }
    } else if(press && in->key == InputKeyOk) {
        if(anim == AnimLive) {
            app->live_freq = (app->live_freq + 1) % COUNT_OF(live_freqs);
            lab_rx_start(app);
        } else if(anim == AnimOok || anim == AnimFm || anim == AnimPulse) {
            app->bits = (uint8_t)rand();
        } else {
            lab_page_next(app);
        }
    } else if(in->type == InputTypeLong && in->key == InputKeyOk && anim == AnimLive) {
        app->freeze = !app->freeze;
    }
}

static void lab_quiz_input(RadioLab* app, InputEvent* in) {
    bool press = in->type == InputTypeShort;
    const LabLesson* l = &lessons[app->lesson];
    if(press && in->key == InputKeyBack) {
        app->screen = ScreenPage;
        lab_open_page(app, l->page_count - 1);
    } else if(!app->q_answered && press && in->key == InputKeyUp) {
        app->q_sel = (app->q_sel + 2) % 3;
    } else if(!app->q_answered && press && in->key == InputKeyDown) {
        app->q_sel = (app->q_sel + 1) % 3;
    } else if(press && (in->key == InputKeyOk || in->key == InputKeyRight)) {
        if(!app->q_answered) {
            app->q_answered = true;
            if(app->q_sel == l->quiz[app->q_idx].correct) {
                app->score++;
                notification_message(app->notif, &sequence_blink_green_10);
            } else {
                notification_message(app->notif, &sequence_single_vibro);
            }
        } else if(app->q_idx + 1 < l->quiz_count) {
            app->q_idx++;
            app->q_sel = 0;
            app->q_answered = false;
        } else {
            if(app->score + 1 >= l->quiz_count) {
                lab_mark_done(app);
                notification_message(app->notif, &sequence_success);
            }
            app->screen = ScreenScore;
        }
    }
}

static void lab_handle_input(RadioLab* app, InputEvent* in) {
    bool press = in->type == InputTypeShort;
    bool rep = press || in->type == InputTypeRepeat;
    switch(app->screen) {
    case ScreenMenu:
        if(press && in->key == InputKeyBack) {
            app->running = false;
        } else if(rep && in->key == InputKeyUp) {
            app->menu_idx = (app->menu_idx + LESSON_COUNT - 1) % LESSON_COUNT;
        } else if(rep && in->key == InputKeyDown) {
            app->menu_idx = (app->menu_idx + 1) % LESSON_COUNT;
        } else if(press && (in->key == InputKeyOk || in->key == InputKeyRight)) {
            app->lesson = app->menu_idx;
            app->screen = ScreenPage;
            lab_open_page(app, 0);
        }
        break;
    case ScreenPage:
        lab_page_input(app, in);
        break;
    case ScreenQuiz:
        lab_quiz_input(app, in);
        break;
    case ScreenScore:
        if(press && in->key == InputKeyLeft) {
            lab_start_quiz(app);
        } else if(press && (in->key == InputKeyOk || in->key == InputKeyBack)) {
            app->screen = ScreenMenu;
            if(app->menu_idx + 1 < (int)LESSON_COUNT &&
               (app->done_mask & (1UL << app->menu_idx))) {
                app->menu_idx++;
            }
        }
        break;
    }
}

/* ---------- lifecycle ---------- */

static void lab_input_cb(InputEvent* input, void* ctx) {
    RadioLab* app = ctx;
    LabEvent e = {.type = LabEventInput, .input = *input};
    furi_message_queue_put(app->queue, &e, FuriWaitForever);
}

static void lab_timer_cb(void* ctx) {
    RadioLab* app = ctx;
    LabEvent e = {.type = LabEventFrame};
    furi_message_queue_put(app->queue, &e, 0);
}

int32_t radio_lab_app(void* p) {
    UNUSED(p);
    RadioLab* app = malloc(sizeof(RadioLab));
    memset((void*)app, 0, sizeof(RadioLab));
    app->queue = furi_message_queue_alloc(16, sizeof(LabEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->running = true;
    app->bits = 0xB2;
    app->live_scale = 2;
    app->rssi = -100.0f;
    lab_load(app);

    subghz_devices_init();
    app->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    subghz_devices_begin(app->device);
    subghz_devices_idle(app->device);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, lab_draw_cb, app);
    view_port_input_callback_set(app->view_port, lab_input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    app->notif = furi_record_open(RECORD_NOTIFICATION);

    app->timer = furi_timer_alloc(lab_timer_cb, FuriTimerTypePeriodic, app);
    furi_timer_start(app->timer, furi_ms_to_ticks(FRAME_MS));

    LabEvent ev;
    while(app->running) {
        if(furi_message_queue_get(app->queue, &ev, FuriWaitForever) != FuriStatusOk) continue;
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(ev.type == LabEventFrame) {
            app->frame++;
            if(app->rx_on && !app->freeze) app->rssi = subghz_devices_get_rssi(app->device);
        } else {
            lab_handle_input(app, &ev.input);
        }
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }

    furi_timer_stop(app->timer);
    furi_timer_free(app->timer);
    lab_rx_stop(app);
    subghz_devices_sleep(app->device);
    subghz_devices_end(app->device);
    subghz_devices_deinit();

    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_mutex_free(app->mutex);
    furi_message_queue_free(app->queue);
    free(app);
    return 0;
}
