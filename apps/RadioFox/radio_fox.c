/*
 * RadioFox - find where a Sub-GHz signal comes from (fox hunting).
 *
 * The radio sits on one frequency and reads RSSI 20 times a second.
 * The screen shows signal strength in dBm, a meter with peak hold,
 * a history graph and a "warmer / colder" trend. The speaker beeps
 * faster (parking-sensor mode) or clicks like a Geiger counter as you
 * get closer to the transmitter.
 *
 * Controls (hunt screen):
 *   Left / Right  previous / next frequency from the preset list
 *   Up / Down     fine tune +-25 kHz (hold to repeat)
 *   OK            settings
 *   long OK       reset peak
 *   Back          exit
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_subghz.h>
#include <furi_hal_speaker.h>

#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>

#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "art.h"

#define TAG "RadioFox"
#define TICK_MS 50
#define HIST_LEN 50
#define FINE_STEP 25000UL

static const uint32_t fox_freqs[] = {
    300000000, 310000000, 315000000, 318000000, 390000000, 418000000,
    433075000, 433420000, 433920000, 434420000, 434775000, 438900000,
    868350000, 868950000, 915000000, 925000000,
};
#define FOX_FREQ_COUNT (sizeof(fox_freqs) / sizeof(fox_freqs[0]))
#define FOX_FREQ_DEFAULT 8 /* 433.92 */

typedef struct {
    const char* name;
    FuriHalSubGhzPreset preset;
} FoxMod;

static const FoxMod fox_mods[] = {
    {"AM650", FuriHalSubGhzPresetOok650Async},
    {"AM270", FuriHalSubGhzPresetOok270Async},
    {"FM238", FuriHalSubGhzPreset2FSKDev238Async},
    {"FM476", FuriHalSubGhzPreset2FSKDev476Async},
};
#define FOX_MOD_COUNT (sizeof(fox_mods) / sizeof(fox_mods[0]))

static const char* const fox_sound_names[] = {"Off", "Beeper", "Geiger"};
#define FOX_SOUND_COUNT 3

typedef enum {
    FoxScreenHunt,
    FoxScreenSettings,
} FoxScreen;

typedef enum {
    FoxSetFreq,
    FoxSetMod,
    FoxSetSound,
    FoxSetVolume,
    FoxSetVibro,
    FoxSetFloor,
    FoxSetResetPeak,
    FoxSetCount,
} FoxSetting;

typedef enum {
    FoxEventInput,
    FoxEventTick,
} FoxEventType;

typedef struct {
    FoxEventType type;
    InputEvent input;
} FoxEvent;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    FuriTimer* timer;
    NotificationApp* notif;

    const SubGhzDevice* device;
    bool rx_on;

    uint32_t freq;
    uint8_t freq_idx;
    uint8_t mod;

    float rssi;
    float peak;
    float avg_short;
    float avg_long;
    uint8_t level;
    uint8_t peak_level;
    uint8_t hist[HIST_LEN];
    uint8_t hist_pos;
    int8_t trend; /* -1 colder, 0 same, 1 warmer */

    volatile uint32_t pulses;
    uint32_t pulse_rate;

    uint8_t sound;
    uint8_t volume; /* 1..10 */
    bool vibro;
    int8_t floor_dbm;

    bool speaker;
    bool tone_on;
    uint32_t tick;
    uint32_t next_beep;
    uint32_t last_vibro;

    FoxScreen screen;
    uint8_t set_idx;
    bool running;
} RadioFox;

/* ---------- radio ---------- */

static void fox_capture_cb(bool level, uint32_t duration, void* ctx) {
    UNUSED(level);
    UNUSED(duration);
    RadioFox* app = ctx;
    app->pulses++;
}

static bool fox_freq_valid(uint32_t f) {
    return (f >= 300000000 && f <= 348000000) || (f >= 387000000 && f <= 464000000) ||
           (f >= 779000000 && f <= 928000000);
}

static void fox_rx_stop(RadioFox* app) {
    if(!app->rx_on) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_devices_idle(app->device);
    app->rx_on = false;
}

static void fox_rx_start(RadioFox* app) {
    fox_rx_stop(app);
    subghz_devices_reset(app->device);
    subghz_devices_idle(app->device);
    subghz_devices_load_preset(app->device, fox_mods[app->mod].preset, NULL);
    subghz_devices_set_frequency(app->device, app->freq);
    subghz_devices_start_async_rx(app->device, fox_capture_cb, app);
    app->rx_on = true;
}

static void fox_reset_stats(RadioFox* app) {
    app->peak = -130.0f;
    app->peak_level = 0;
    app->avg_short = -110.0f;
    app->avg_long = -110.0f;
    memset(app->hist, 0, sizeof(app->hist));
    app->trend = 0;
}

static void fox_set_freq(RadioFox* app, uint32_t f) {
    if(!fox_freq_valid(f)) return;
    app->freq = f;
    fox_reset_stats(app);
    fox_rx_start(app);
}

static void fox_step_preset(RadioFox* app, int dir) {
    /* jump to the nearest preset in the chosen direction from the current freq */
    int idx = -1;
    if(dir > 0) {
        for(size_t i = 0; i < FOX_FREQ_COUNT; i++) {
            if(fox_freqs[i] > app->freq) {
                idx = i;
                break;
            }
        }
        if(idx < 0) idx = 0;
    } else {
        for(int i = FOX_FREQ_COUNT - 1; i >= 0; i--) {
            if(fox_freqs[i] < app->freq) {
                idx = i;
                break;
            }
        }
        if(idx < 0) idx = FOX_FREQ_COUNT - 1;
    }
    app->freq_idx = idx;
    fox_set_freq(app, fox_freqs[idx]);
}

/* ---------- sound ---------- */

static void fox_tone(RadioFox* app, float hz) {
    if(!app->speaker) return;
    furi_hal_speaker_start(hz, app->volume / 10.0f);
    app->tone_on = true;
}

static void fox_silence(RadioFox* app) {
    if(app->speaker && app->tone_on) furi_hal_speaker_stop();
    app->tone_on = false;
}

static void fox_sound_tick(RadioFox* app) {
    uint8_t lv = app->level;
    if(app->sound == 0 || lv < 4) {
        fox_silence(app);
        return;
    }
    if(app->sound == 1) {
        /* parking sensor: the closer, the faster; near max it is a solid tone */
        float pitch = 500.0f + lv * 12.0f;
        if(lv >= 92) {
            fox_tone(app, pitch);
            return;
        }
        if(app->tick >= app->next_beep) {
            fox_tone(app, pitch);
            app->next_beep = app->tick + 2 + (100 - lv) / 7;
        } else {
            fox_silence(app);
        }
    } else {
        /* geiger: random clicks, probability grows with level */
        fox_silence(app);
        int clicks = 0;
        for(int i = 0; i < 3; i++) {
            if((uint32_t)(rand() % 300) < lv) clicks++;
        }
        for(int i = 0; i < clicks; i++) {
            if(!app->speaker) break;
            furi_hal_speaker_start(2600.0f + (rand() % 800), app->volume / 10.0f);
            furi_delay_ms(1);
            furi_hal_speaker_stop();
            furi_delay_ms(3);
        }
    }
}

/* ---------- measurement ---------- */

static uint8_t fox_level_of(RadioFox* app, float rssi) {
    float top = -35.0f;
    float lo = app->floor_dbm;
    float v = (rssi - lo) * 100.0f / (top - lo);
    if(v < 0) v = 0;
    if(v > 100) v = 100;
    return (uint8_t)v;
}

static void fox_measure(RadioFox* app) {
    float r = subghz_devices_get_rssi(app->device);
    app->rssi = r;
    if(r > app->peak) app->peak = r;

    app->avg_short = app->avg_short * 0.6f + r * 0.4f;
    app->avg_long = app->avg_long * 0.95f + r * 0.05f;
    float d = app->avg_short - app->avg_long;
    if(app->avg_short < app->floor_dbm) {
        app->trend = 0;
    } else if(d > 3.0f) {
        app->trend = 1;
    } else if(d < -3.0f) {
        app->trend = -1;
    } else {
        app->trend = 0;
    }

    app->level = fox_level_of(app, r);
    app->peak_level = fox_level_of(app, app->peak);
    app->hist[app->hist_pos] = app->level;
    app->hist_pos = (app->hist_pos + 1) % HIST_LEN;

    if((app->tick % 20) == 0) {
        app->pulse_rate = app->pulses;
        app->pulses = 0;
    }

    if(app->vibro && app->level >= 85 && app->tick - app->last_vibro > 12) {
        notification_message(app->notif, &sequence_single_vibro);
        app->last_vibro = app->tick;
    }
}

/* ---------- drawing ---------- */

static void fox_freq_str(uint32_t f, char* out, size_t n) {
    snprintf(
        out,
        n,
        "%lu.%02lu",
        (unsigned long)(f / 1000000UL),
        (unsigned long)((f % 1000000UL) / 10000UL));
}

static void fox_draw_header(Canvas* canvas, RadioFox* app) {
    char buf[24];
    canvas_draw_xbm(canvas, 1, 1, ART_FOX_W, ART_FOX_H, art_fox);
    canvas_set_font(canvas, FontPrimary);
    fox_freq_str(app->freq, buf, sizeof(buf));
    canvas_draw_str(canvas, 14, 10, buf);
    uint16_t w = canvas_string_width(canvas, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 16 + w, 10, fox_mods[app->mod].name);

    if(app->sound) {
        canvas_draw_xbm(canvas, 116, 2, ART_SPK_ON_W, ART_SPK_ON_H, art_spk_on);
    } else {
        canvas_draw_xbm(canvas, 116, 2, ART_SPK_OFF_W, ART_SPK_OFF_H, art_spk_off);
    }
    canvas_draw_line(canvas, 0, 12, 127, 12);
}

static void fox_draw_arrow(Canvas* canvas, int x, int y, bool up) {
    /* filled 9 px wide triangle */
    for(int i = 0; i < 5; i++) {
        int yy = up ? (y + i) : (y + 4 - i);
        canvas_draw_line(canvas, x + 4 - i, yy, x + 4 + i, yy);
    }
}

static void fox_draw_hunt(Canvas* canvas, RadioFox* app) {
    char buf[24];
    fox_draw_header(canvas, app);

    /* big dBm readout */
    int dbm = (int)(app->rssi - 0.5f);
    if(dbm > 0) dbm = 0;
    if(dbm < -130) dbm = -130;
    canvas_draw_box(canvas, 2, 22, 5, 2); /* minus sign */
    canvas_set_font(canvas, FontBigNumbers);
    snprintf(buf, sizeof(buf), "%d", -dbm);
    canvas_draw_str(canvas, 9, 30, buf);
    uint16_t w = canvas_string_width(canvas, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 11 + w, 30, "dBm");

    /* trend */
    if(app->trend > 0) {
        fox_draw_arrow(canvas, 78, 16, true);
        canvas_draw_str(canvas, 90, 21, "warmer");
    } else if(app->trend < 0) {
        fox_draw_arrow(canvas, 78, 16, false);
        canvas_draw_str(canvas, 90, 21, "colder");
    } else {
        canvas_draw_line(canvas, 78, 18, 86, 18);
        canvas_draw_str(canvas, 90, 21, "steady");
    }
    int pk = (int)(app->peak - 0.5f);
    if(app->peak < -129.0f) {
        snprintf(buf, sizeof(buf), "pk  --");
    } else {
        snprintf(buf, sizeof(buf), "pk %d", pk);
    }
    canvas_draw_str(canvas, 78, 30, buf);

    /* segmented meter with peak marker */
    const int mx = 2, my = 33, mw = 124, mh = 7;
    canvas_draw_rframe(canvas, mx, my, mw, mh, 1);
    int segs = 20;
    int filled = (app->level * segs + 50) / 100;
    for(int s = 0; s < filled; s++) {
        int sx = mx + 2 + s * 6;
        canvas_draw_box(canvas, sx, my + 2, 5, mh - 4);
    }
    int px = mx + 2 + (app->peak_level * (mw - 5)) / 100;
    canvas_draw_line(canvas, px, my - 1, px, my + mh);

    /* history graph */
    const int gx = 2, gy = 42, gh = 12;
    canvas_draw_line(canvas, gx, gy + gh, gx + HIST_LEN * 2 - 1, gy + gh);
    for(int i = 0; i < HIST_LEN; i++) {
        uint8_t v = app->hist[(app->hist_pos + i) % HIST_LEN];
        int h = (v * gh + 50) / 100;
        if(h > 0) canvas_draw_box(canvas, gx + i * 2, gy + gh - h, 1, h);
    }

    /* footer hints */
    canvas_set_font(canvas, FontSecondary);
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)app->pulse_rate);
    canvas_draw_str_aligned(canvas, 115, 48, AlignCenter, AlignBottom, buf);
    canvas_draw_str_aligned(canvas, 115, 55, AlignCenter, AlignBottom, "pulse/s");
    canvas_draw_str(canvas, 0, 63, "<> band  ^v tune  OK menu");
}

static void fox_value_str(RadioFox* app, int item, char* out, size_t n) {
    switch(item) {
    case FoxSetFreq:
        fox_freq_str(app->freq, out, n);
        break;
    case FoxSetMod:
        snprintf(out, n, "%s", fox_mods[app->mod].name);
        break;
    case FoxSetSound:
        snprintf(out, n, "%s", fox_sound_names[app->sound]);
        break;
    case FoxSetVolume:
        snprintf(out, n, "%u", app->volume);
        break;
    case FoxSetVibro:
        snprintf(out, n, "%s", app->vibro ? "On" : "Off");
        break;
    case FoxSetFloor:
        snprintf(out, n, "%d dBm", app->floor_dbm);
        break;
    default:
        out[0] = '\0';
    }
}

static const char* const fox_set_labels[FoxSetCount] = {
    "Frequency", "Modulation", "Sound", "Volume", "Vibro", "Floor", "Reset peak"};

static void fox_draw_settings(Canvas* canvas, RadioFox* app) {
    canvas_draw_xbm(canvas, 1, 1, ART_GEAR_W, ART_GEAR_H, art_gear);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 14, 10, "Settings");
    canvas_draw_line(canvas, 0, 12, 127, 12);

    canvas_set_font(canvas, FontSecondary);
    const int rows = 4, rh = 12;
    int first = 0;
    if(app->set_idx >= rows) first = app->set_idx - rows + 1;
    char buf[20];
    for(int r = 0; r < rows; r++) {
        int i = first + r;
        if(i >= FoxSetCount) break;
        int y = 14 + r * rh;
        bool sel = (i == app->set_idx);
        if(sel) {
            canvas_draw_rbox(canvas, 0, y, 122, rh - 1, 2);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 4, y + 9, fox_set_labels[i]);
        fox_value_str(app, i, buf, sizeof(buf));
        if(buf[0]) {
            canvas_draw_str_aligned(canvas, 118, y + 9, AlignRight, AlignBottom, buf);
            if(sel) {
                uint16_t w = canvas_string_width(canvas, buf);
                canvas_draw_str(canvas, 118 - w - 6, y + 9, "<");
                canvas_draw_str(canvas, 119, y + 9, ">");
            }
        } else if(sel) {
            canvas_draw_str_aligned(canvas, 118, y + 9, AlignRight, AlignBottom, "OK");
        }
        canvas_set_color(canvas, ColorBlack);
    }
    elements_scrollbar_pos(canvas, 127, 14, 48, app->set_idx, FoxSetCount);
}

static void fox_draw_cb(Canvas* canvas, void* ctx) {
    RadioFox* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    if(app->screen == FoxScreenHunt) {
        fox_draw_hunt(canvas, app);
    } else {
        fox_draw_settings(canvas, app);
    }
    furi_mutex_release(app->mutex);
}

/* ---------- input ---------- */

static void fox_input_cb(InputEvent* input, void* ctx) {
    RadioFox* app = ctx;
    FoxEvent e = {.type = FoxEventInput, .input = *input};
    furi_message_queue_put(app->queue, &e, FuriWaitForever);
}

static void fox_tick_cb(void* ctx) {
    RadioFox* app = ctx;
    FoxEvent e = {.type = FoxEventTick};
    furi_message_queue_put(app->queue, &e, 0);
}

static void fox_change_setting(RadioFox* app, int dir) {
    switch(app->set_idx) {
    case FoxSetFreq:
        fox_step_preset(app, dir);
        break;
    case FoxSetMod:
        app->mod = (app->mod + FOX_MOD_COUNT + dir) % FOX_MOD_COUNT;
        fox_reset_stats(app);
        fox_rx_start(app);
        break;
    case FoxSetSound:
        app->sound = (app->sound + FOX_SOUND_COUNT + dir) % FOX_SOUND_COUNT;
        fox_silence(app);
        break;
    case FoxSetVolume: {
        int v = app->volume + dir;
        if(v < 1) v = 1;
        if(v > 10) v = 10;
        app->volume = v;
        break;
    }
    case FoxSetVibro:
        app->vibro = !app->vibro;
        break;
    case FoxSetFloor: {
        int f = app->floor_dbm + dir * 5;
        if(f < -110) f = -110;
        if(f > -60) f = -60;
        app->floor_dbm = f;
        break;
    }
    default:
        break;
    }
}

static void fox_handle_input(RadioFox* app, InputEvent* in) {
    bool press = in->type == InputTypeShort;
    bool rep = press || in->type == InputTypeRepeat;

    if(app->screen == FoxScreenHunt) {
        if(press && in->key == InputKeyBack) {
            app->running = false;
        } else if(press && in->key == InputKeyOk) {
            fox_silence(app);
            app->screen = FoxScreenSettings;
        } else if(in->type == InputTypeLong && in->key == InputKeyOk) {
            fox_reset_stats(app);
            notification_message(app->notif, &sequence_blink_green_10);
        } else if(press && in->key == InputKeyRight) {
            fox_step_preset(app, 1);
        } else if(press && in->key == InputKeyLeft) {
            fox_step_preset(app, -1);
        } else if(rep && in->key == InputKeyUp) {
            fox_set_freq(app, app->freq + FINE_STEP);
        } else if(rep && in->key == InputKeyDown) {
            fox_set_freq(app, app->freq - FINE_STEP);
        }
    } else {
        if(press && in->key == InputKeyBack) {
            app->screen = FoxScreenHunt;
        } else if(rep && in->key == InputKeyUp) {
            app->set_idx = (app->set_idx + FoxSetCount - 1) % FoxSetCount;
        } else if(rep && in->key == InputKeyDown) {
            app->set_idx = (app->set_idx + 1) % FoxSetCount;
        } else if(rep && in->key == InputKeyRight) {
            fox_change_setting(app, 1);
        } else if(rep && in->key == InputKeyLeft) {
            fox_change_setting(app, -1);
        } else if(press && in->key == InputKeyOk) {
            if(app->set_idx == FoxSetResetPeak) {
                fox_reset_stats(app);
                notification_message(app->notif, &sequence_blink_green_10);
            }
            app->screen = FoxScreenHunt;
        }
    }
}

/* ---------- lifecycle ---------- */

static RadioFox* fox_alloc(void) {
    RadioFox* app = malloc(sizeof(RadioFox));
    memset(app, 0, sizeof(RadioFox));

    app->queue = furi_message_queue_alloc(16, sizeof(FoxEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->running = true;
    app->freq_idx = FOX_FREQ_DEFAULT;
    app->freq = fox_freqs[FOX_FREQ_DEFAULT];
    app->mod = 0;
    app->sound = 1;
    app->volume = 6;
    app->vibro = false;
    app->floor_dbm = -95;
    fox_reset_stats(app);
    app->rssi = -110.0f;

    subghz_devices_init();
    app->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    subghz_devices_begin(app->device);
    subghz_devices_idle(app->device);

    app->speaker = furi_hal_speaker_acquire(100);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, fox_draw_cb, app);
    view_port_input_callback_set(app->view_port, fox_input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    app->notif = furi_record_open(RECORD_NOTIFICATION);

    app->timer = furi_timer_alloc(fox_tick_cb, FuriTimerTypePeriodic, app);
    return app;
}

static void fox_free(RadioFox* app) {
    furi_timer_stop(app->timer);
    furi_timer_free(app->timer);

    fox_silence(app);
    if(app->speaker) furi_hal_speaker_release();

    fox_rx_stop(app);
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
}

int32_t radio_fox_app(void* p) {
    UNUSED(p);
    RadioFox* app = fox_alloc();

    fox_rx_start(app);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));

    FoxEvent ev;
    while(app->running) {
        if(furi_message_queue_get(app->queue, &ev, FuriWaitForever) != FuriStatusOk) continue;
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(ev.type == FoxEventTick) {
            app->tick++;
            if(app->rx_on) fox_measure(app);
            if(app->screen == FoxScreenHunt) {
                fox_sound_tick(app);
            }
        } else {
            fox_handle_input(app, &ev.input);
        }
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }

    fox_free(app);
    return 0;
}
