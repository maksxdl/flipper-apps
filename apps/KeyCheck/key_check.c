/*
 * KeyCheck - is your remote fixed-code or rolling-code?
 *
 * You press the remote once, Flipper decodes the packet. Then you press
 * the same button again and Flipper decodes the second packet. If the
 * Key field is identical, the remote sends a fixed code and can be
 * recorded and replayed by anyone nearby. If it changes, it is a rolling
 * code and a replayed recording is rejected by the receiver.
 *
 * Frequency can be "Auto" (hops over common remote frequencies until
 * the first press is caught) or a fixed one.
 *
 * Every result is appended to /ext/apps_data/key_check/history.txt
 * and shown in the History screen.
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

#include <flipper_format/flipper_format.h>

#include <lib/subghz/subghz_worker.h>
#include <lib/subghz/receiver.h>
#include <lib/subghz/environment.h>
#include <lib/subghz/types.h>
#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "art.h"

extern const SubGhzProtocolRegistry subghz_protocol_registry;

#define TAG "KeyCheck"
#define KC_HOP_MS 300
#define KC_PRESET FuriHalSubGhzPresetOok650Async
#define KC_PRESET_NAME "FuriHalSubGhzPresetOok650Async"
#define KC_DIR EXT_PATH("apps_data/key_check")
#define KC_FILE EXT_PATH("apps_data/key_check/history.txt")
#define KC_HIST_MAX 24

static const uint32_t kc_freqs[] = {
    315000000, 433420000, 433920000, 434420000, 868350000, 300000000, 310000000, 318000000, 390000000, 418000000, 868950000, 915000000,
};
#define KC_FREQ_COUNT (sizeof(kc_freqs) / sizeof(kc_freqs[0]))

/* Protocol names as the firmware decoders report them */
static const char* const kc_rolling_protocols[] = {
    "KeeLoq",       "Star Line",     "Nice FloR-S",       "CAME Atomo",    "Faac SLH",
    "Security+ 1.0", "Security+ 2.0", "Somfy Telis",       "Somfy Keytis",  "Alutech AT-4N",
    "KingGates Stylo4k", "Scher-Khan", "Kia Seed",         "Hay21",         "Jarolift",
};
static const char* const kc_fixed_protocols[] = {
    "Princeton", "CAME",        "Nice FLO",  "Holtek",   "Holtek_HT12X", "Linear",
    "LinearDelta3", "GateTX",   "Chamberlain", "Ansonic", "SMC5326",     "Dooya",
    "Hormann HSM", "Marantec",  "BETT",      "MegaCode", "Clemsa",       "Doitrand",
    "Phoenix_V2", "Power Smart", "Magellan", "Intertechno_V3", "CAME TWEE", "Mastercode",
    "Legrand",   "Dickert_MAHS", "Feron",    "Roger",
};

typedef enum {
    KcScreenHome,
    KcScreenListen1,
    KcScreenGot1,
    KcScreenListen2,
    KcScreenResult,
    KcScreenHistory,
    KcScreenHelp,
} KcScreen;

typedef enum {
    KcVerdictFixed,
    KcVerdictRolling,
    KcVerdictOtherButton,
    KcVerdictOdd,
} KcVerdict;

static const char* const kc_verdict_short[] = {"FIXED", "ROLLING", "DIFF BTN", "ODD"};

typedef struct {
    char protocol[24];
    char key[40];
    uint32_t bits;
    uint32_t freq;
} KcSample;

typedef struct {
    char protocol[24];
    uint32_t freq;
    uint8_t verdict;
} KcHistItem;

typedef enum {
    KcEventInput,
    KcEventTick,
    KcEventCaptured,
} KcEventType;

typedef struct {
    KcEventType type;
    InputEvent input;
} KcEvent;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    FuriTimer* timer;
    NotificationApp* notif;

    const SubGhzDevice* device;
    SubGhzEnvironment* environment;
    SubGhzReceiver* receiver;
    SubGhzWorker* worker;
    SubGhzRadioPreset preset;
    bool rx_on;
    bool hopping;
    size_t hop_idx;
    uint32_t cur_freq;

    /* capture handoff from worker thread */
    volatile bool armed;
    KcSample pending;
    char want_protocol[24];

    /* settings: 0 = Auto, 1.. = kc_freqs[i-1] */
    uint8_t freq_sel;

    KcSample s1;
    KcSample s2;
    KcVerdict verdict;
    bool details;

    KcHistItem hist[KC_HIST_MAX];
    size_t hist_count;
    size_t hist_idx;

    KcScreen screen;
    uint8_t home_idx;
    uint8_t help_scroll;
    uint32_t frame;
    bool running;
} KeyCheck;

/* ---------- text helper ---------- */

static int kc_wrap(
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

static void kc_freq_str(uint32_t f, char* out, size_t n) {
    snprintf(
        out,
        n,
        "%lu.%02lu",
        (unsigned long)(f / 1000000UL),
        (unsigned long)((f % 1000000UL) / 10000UL));
}

static bool kc_in_list(const char* name, const char* const* list, size_t n) {
    for(size_t i = 0; i < n; i++) {
        if(strcmp(name, list[i]) == 0) return true;
    }
    return false;
}

/* ---------- radio ---------- */

static void kc_radio_rx_at(KeyCheck* app, uint32_t freq) {
    subghz_devices_reset(app->device);
    subghz_devices_idle(app->device);
    subghz_devices_load_preset(app->device, KC_PRESET, NULL);
    app->cur_freq = freq;
    subghz_devices_set_frequency(app->device, freq);
    subghz_worker_start(app->worker);
    subghz_devices_start_async_rx(app->device, subghz_worker_rx_callback, app->worker);
    app->rx_on = true;
}

static void kc_rx_stop(KeyCheck* app) {
    if(!app->rx_on) return;
    furi_timer_stop(app->timer);
    subghz_devices_stop_async_rx(app->device);
    subghz_worker_stop(app->worker);
    subghz_devices_idle(app->device);
    subghz_devices_sleep(app->device);
    app->rx_on = false;
}

static void kc_rx_start(KeyCheck* app, uint32_t fixed_freq) {
    kc_rx_stop(app);
    subghz_receiver_reset(app->receiver);
    if(fixed_freq) {
        app->hopping = false;
        kc_radio_rx_at(app, fixed_freq);
    } else {
        app->hopping = true;
        app->hop_idx = 0;
        kc_radio_rx_at(app, kc_freqs[0]);
    }
    furi_timer_start(app->timer, furi_ms_to_ticks(KC_HOP_MS / 3));
}

static void kc_hop(KeyCheck* app) {
    if(!app->rx_on || !app->hopping) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_worker_stop(app->worker);
    subghz_receiver_reset(app->receiver);
    app->hop_idx = (app->hop_idx + 1) % KC_FREQ_COUNT;
    kc_radio_rx_at(app, kc_freqs[app->hop_idx]);
}

/* runs on the worker thread */
static void kc_rx_cb(SubGhzReceiver* receiver, SubGhzProtocolDecoderBase* decoder, void* ctx) {
    KeyCheck* app = ctx;
    if(!app->armed) {
        subghz_receiver_reset(receiver);
        return;
    }
    const char* pname =
        (decoder->protocol && decoder->protocol->name) ? decoder->protocol->name : "Unknown";
    if(app->want_protocol[0] && strcmp(pname, app->want_protocol) != 0) {
        /* second press must be the same protocol, ignore stray signals */
        subghz_receiver_reset(receiver);
        return;
    }

    FlipperFormat* ff = flipper_format_string_alloc();
    furi_string_set(app->preset.name, KC_PRESET_NAME);
    app->preset.frequency = app->cur_freq;
    app->preset.data = NULL;
    app->preset.data_size = 0;

    if(subghz_protocol_decoder_base_serialize(decoder, ff, &app->preset) ==
       SubGhzProtocolStatusOk) {
        KcSample* s = &app->pending;
        memset(s, 0, sizeof(KcSample));
        strncpy(s->protocol, pname, sizeof(s->protocol) - 1);
        s->freq = app->cur_freq;

        FuriString* key = furi_string_alloc();
        flipper_format_rewind(ff);
        if(flipper_format_read_string(ff, "Key", key)) {
            strncpy(s->key, furi_string_get_cstr(key), sizeof(s->key) - 1);
        }
        flipper_format_rewind(ff);
        uint32_t bits = 0;
        if(flipper_format_read_uint32(ff, "Bit", &bits, 1)) s->bits = bits;
        furi_string_free(key);

        app->armed = false;
        KcEvent e = {.type = KcEventCaptured};
        furi_message_queue_put(app->queue, &e, 0);
    }
    flipper_format_free(ff);
    subghz_receiver_reset(receiver);
}

/* ---------- history file ---------- */

static void kc_hist_push(KeyCheck* app, const KcHistItem* it) {
    if(app->hist_count == KC_HIST_MAX) {
        memmove(&app->hist[0], &app->hist[1], sizeof(KcHistItem) * (KC_HIST_MAX - 1));
        app->hist_count--;
    }
    app->hist[app->hist_count++] = *it;
}

static void kc_hist_load(KeyCheck* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, KC_FILE, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char line[128];
        size_t len = 0;
        char c;
        while(true) {
            size_t r = storage_file_read(file, &c, 1);
            if(r == 0 || c == '\n') {
                line[len] = '\0';
                /* format: verdict;freq;protocol;key1;key2 */
                if(len > 4) {
                    KcHistItem it;
                    memset(&it, 0, sizeof(it));
                    char* f1 = line;
                    char* f2 = strchr(f1, ';');
                    if(f2) {
                        *f2++ = '\0';
                        char* f3 = strchr(f2, ';');
                        if(f3) {
                            *f3++ = '\0';
                            char* f4 = strchr(f3, ';');
                            if(f4) *f4 = '\0';
                            it.verdict = (uint8_t)atoi(f1);
                            if(it.verdict > KcVerdictOdd) it.verdict = KcVerdictOdd;
                            it.freq = (uint32_t)strtoul(f2, NULL, 10);
                            strncpy(it.protocol, f3, sizeof(it.protocol) - 1);
                            kc_hist_push(app, &it);
                        }
                    }
                }
                len = 0;
                if(r == 0) break;
            } else if(len < sizeof(line) - 1) {
                line[len++] = c;
            }
        }
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void kc_hist_save(KeyCheck* app) {
    KcHistItem it;
    memset(&it, 0, sizeof(it));
    strncpy(it.protocol, app->s1.protocol, sizeof(it.protocol) - 1);
    it.freq = app->s1.freq;
    it.verdict = app->verdict;
    kc_hist_push(app, &it);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, EXT_PATH("apps_data"));
    storage_common_mkdir(storage, KC_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, KC_FILE, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        char line[160];
        int n = snprintf(
            line,
            sizeof(line),
            "%u;%lu;%s;%s;%s\n",
            (unsigned)app->verdict,
            (unsigned long)app->s1.freq,
            app->s1.protocol,
            app->s1.key,
            app->s2.key);
        if(n > 0) storage_file_write(file, line, (size_t)n);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

/* ---------- logic ---------- */

static void kc_start_check(KeyCheck* app) {
    memset(&app->s1, 0, sizeof(KcSample));
    memset(&app->s2, 0, sizeof(KcSample));
    app->want_protocol[0] = '\0';
    app->armed = true;
    app->screen = KcScreenListen1;
    kc_rx_start(app, app->freq_sel ? kc_freqs[app->freq_sel - 1] : 0);
}

static void kc_start_second(KeyCheck* app) {
    strncpy(app->want_protocol, app->s1.protocol, sizeof(app->want_protocol) - 1);
    app->want_protocol[sizeof(app->want_protocol) - 1] = '\0';
    app->armed = true;
    app->screen = KcScreenListen2;
    kc_rx_start(app, app->s1.freq);
}

static void kc_decide(KeyCheck* app) {
    bool same;
    if(app->s1.key[0] && app->s2.key[0]) {
        same = strcmp(app->s1.key, app->s2.key) == 0;
    } else {
        same = false;
    }
    const char* p = app->s1.protocol;
    bool known_rolling =
        kc_in_list(p, kc_rolling_protocols, COUNT_OF(kc_rolling_protocols));
    bool known_fixed = kc_in_list(p, kc_fixed_protocols, COUNT_OF(kc_fixed_protocols));

    if(same) {
        app->verdict = known_rolling ? KcVerdictOdd : KcVerdictFixed;
    } else {
        app->verdict = known_fixed ? KcVerdictOtherButton : KcVerdictRolling;
    }
}

static void kc_on_captured(KeyCheck* app) {
    kc_rx_stop(app);
    if(app->screen == KcScreenListen1) {
        app->s1 = app->pending;
        app->screen = KcScreenGot1;
        notification_message(app->notif, &sequence_success);
    } else if(app->screen == KcScreenListen2) {
        app->s2 = app->pending;
        kc_decide(app);
        app->details = false;
        app->screen = KcScreenResult;
        if(app->verdict == KcVerdictFixed) {
            notification_message(app->notif, &sequence_error);
        } else {
            notification_message(app->notif, &sequence_success);
        }
        if(app->verdict == KcVerdictFixed || app->verdict == KcVerdictRolling) {
            kc_hist_save(app);
        }
    }
}

/* ---------- drawing ---------- */

static void kc_header_wh(Canvas* canvas, const uint8_t* icon, int w, int h, const char* title) {
    canvas_draw_xbm(canvas, 1 + (10 - w) / 2, 1 + (10 - h) / 2, w, h, icon);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 14, 10, title);
    canvas_draw_line(canvas, 0, 12, 127, 12);
}

#define kc_header(canvas, icon, title) kc_header_wh(canvas, icon, 10, 10, title)

static void kc_draw_lock(Canvas* canvas, int x, int y, bool open) {
    /* 22 x 28 padlock, (x,y) = top-left */
    int lift = open ? 6 : 0;
    /* shackle */
    canvas_draw_rframe(canvas, x + 4, y - lift, 14, 18, 6);
    canvas_draw_rframe(canvas, x + 5, y + 1 - lift, 12, 16, 5);
    if(open) {
        /* cut the right leg so the shackle looks lifted */
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_box(canvas, x + 15, y + 6, 4, 6);
        canvas_set_color(canvas, ColorBlack);
    }
    /* body */
    canvas_draw_rbox(canvas, x, y + 11, 22, 16, 3);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_disc(canvas, x + 11, y + 17, 2);
    canvas_draw_box(canvas, x + 10, y + 18, 3, 5);
    canvas_set_color(canvas, ColorBlack);
}

static void kc_draw_waves(Canvas* canvas, int cx, int cy, uint32_t frame) {
    canvas_draw_disc(canvas, cx, cy, 2);
    canvas_draw_line(canvas, cx, cy, cx, cy + 12);
    for(int i = 0; i < 3; i++) {
        int r = 4 + ((frame + i * 2) % 7) * 2;
        canvas_draw_circle(canvas, cx, cy, r);
    }
}

static const char* const kc_home_labels[] = {"Check a remote", "Frequency", "History", "How it works"};
static const uint8_t* const kc_home_icons[] = {art_remote, art_antenna, art_list, art_help};

static void kc_draw_home(Canvas* canvas, KeyCheck* app) {
    char buf[24];
    kc_header(canvas, art_lock, "KeyCheck");
    canvas_set_font(canvas, FontSecondary);
    snprintf(buf, sizeof(buf), "%u saved", (unsigned)app->hist_count);
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, buf);

    for(int i = 0; i < 4; i++) {
        int y = 14 + i * 12;
        bool sel = i == app->home_idx;
        if(sel) {
            canvas_draw_rbox(canvas, 0, y, 128, 12, 2);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_xbm(canvas, 3, y + 1, 10, 10, kc_home_icons[i]);
        canvas_draw_str(canvas, 17, y + 9, kc_home_labels[i]);
        if(i == 1) {
            if(app->freq_sel == 0) {
                snprintf(buf, sizeof(buf), "Auto");
            } else {
                kc_freq_str(kc_freqs[app->freq_sel - 1], buf, sizeof(buf));
            }
            canvas_draw_str_aligned(canvas, 120, y + 9, AlignRight, AlignBottom, buf);
            if(sel) {
                uint16_t w = canvas_string_width(canvas, buf);
                canvas_draw_str(canvas, 120 - w - 6, y + 9, "<");
                canvas_draw_str(canvas, 122, y + 9, ">");
            }
        }
        canvas_set_color(canvas, ColorBlack);
    }
}

static void kc_draw_listen(Canvas* canvas, KeyCheck* app, int step) {
    char buf[32];
    kc_header(canvas, art_remote, step == 1 ? "Press 1 of 2" : "Press 2 of 2");

    kc_draw_waves(canvas, 18, 34, app->frame);

    canvas_set_font(canvas, FontSecondary);
    if(step == 1) {
        kc_wrap(canvas, 40, 23, 86, 9, "Press and hold the remote button for ~1 s", 0, 3);
    } else {
        kc_wrap(canvas, 40, 23, 86, 9, "Now press the SAME button again", 0, 3);
    }

    kc_freq_str(app->cur_freq, buf, sizeof(buf));
    char line[40];
    snprintf(line, sizeof(line), "%s MHz %s", buf, app->hopping ? "(hopping)" : "");
    canvas_draw_str(canvas, 40, 52, line);
    elements_button_left(canvas, "Cancel");
}

static void kc_draw_got1(Canvas* canvas, KeyCheck* app) {
    char buf[40];
    char f[16];
    kc_header_wh(canvas, art_check, ART_CHECK_W, ART_CHECK_H, "Got press 1");
    canvas_set_font(canvas, FontSecondary);
    kc_freq_str(app->s1.freq, f, sizeof(f));
    snprintf(buf, sizeof(buf), "%s  %lub  %s", app->s1.protocol, (unsigned long)app->s1.bits, f);
    canvas_draw_str(canvas, 2, 22, buf);
    kc_wrap(canvas, 2, 33, 124, 9, "Release the button. Press OK here, then press the remote again.", 0, 3);
    elements_button_center(canvas, "Next");
}

static void kc_draw_result(Canvas* canvas, KeyCheck* app) {
    char buf[48];
    char f[16];
    if(app->details) {
        kc_header(canvas, art_list, "Details");
        canvas_set_font(canvas, FontSecondary);
        kc_freq_str(app->s1.freq, f, sizeof(f));
        snprintf(buf, sizeof(buf), "%s %lubit %s", app->s1.protocol, (unsigned long)app->s1.bits, f);
        canvas_draw_str(canvas, 2, 21, buf);
        canvas_draw_str(canvas, 2, 31, "1:");
        canvas_draw_str(canvas, 12, 31, app->s1.key[0] ? app->s1.key : "(no key)");
        canvas_draw_str(canvas, 2, 41, "2:");
        canvas_draw_str(canvas, 12, 41, app->s2.key[0] ? app->s2.key : "(no key)");
        canvas_draw_str(canvas, 2, 51, strcmp(app->s1.key, app->s2.key) ? "Keys differ" : "Keys match");
        elements_button_left(canvas, "Back");
        elements_button_center(canvas, "Done");
        return;
    }

    const char* title;
    const char* text;
    bool open;
    switch(app->verdict) {
    case KcVerdictFixed:
        title = "FIXED CODE";
        text = "Same code each press. Anyone nearby can record & replay it.";
        open = true;
        break;
    case KcVerdictRolling:
        title = "ROLLING CODE";
        text = "Code changes each press. A replayed recording is rejected.";
        open = false;
        break;
    case KcVerdictOtherButton:
        title = "TRY AGAIN";
        text = "This protocol is fixed-code, but keys differ. Another button?";
        open = true;
        break;
    default:
        title = "TRY AGAIN";
        text = "Rolling protocol sent the same code twice. Repeat the test.";
        open = false;
        break;
    }

    kc_draw_lock(canvas, 4, 6, open);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 32, 10, title);
    canvas_set_font(canvas, FontSecondary);
    kc_wrap(canvas, 32, 20, 95, 9, text, 0, 4);
    elements_button_left(canvas, "Again");
    elements_button_center(canvas, "Done");
    elements_button_right(canvas, "Info");
}

static void kc_draw_history(Canvas* canvas, KeyCheck* app) {
    char buf[48];
    char f[16];
    kc_header(canvas, art_list, "History");
    canvas_set_font(canvas, FontSecondary);
    if(app->hist_count == 0) {
        kc_wrap(canvas, 2, 26, 124, 10, "Nothing yet. Check a remote and the result lands here.", 0, 3);
        return;
    }
    const int rows = 4, rh = 12;
    size_t first = 0;
    if(app->hist_idx >= (size_t)rows) first = app->hist_idx - rows + 1;
    for(int r = 0; r < rows; r++) {
        size_t i = first + r;
        if(i >= app->hist_count) break;
        /* newest first */
        KcHistItem* it = &app->hist[app->hist_count - 1 - i];
        int y = 14 + r * rh;
        bool sel = i == app->hist_idx;
        if(sel) {
            canvas_draw_rbox(canvas, 0, y, 123, rh - 1, 2);
            canvas_set_color(canvas, ColorWhite);
        }
        kc_freq_str(it->freq, f, sizeof(f));
        snprintf(buf, sizeof(buf), "%s %s", it->protocol, f);
        canvas_draw_str(canvas, 3, y + 9, buf);
        canvas_draw_str_aligned(canvas, 120, y + 9, AlignRight, AlignBottom, kc_verdict_short[it->verdict]);
        canvas_set_color(canvas, ColorBlack);
    }
    elements_scrollbar_pos(canvas, 127, 14, 48, app->hist_idx, app->hist_count);
}

static const char* kc_help_text =
    "A fixed-code remote sends the same packet on every press. Anyone with a "
    "radio can record it and open your gate later.\n"
    "A rolling-code remote (KeeLoq, Nice FloR-S, CAME Atomo...) changes the "
    "code every press, and the receiver rejects old codes.\n"
    "KeyCheck catches two presses of one button and compares the Key field.\n"
    "Test only remotes you own. Hold the button ~1 s so Auto mode can find "
    "the frequency.";

static void kc_draw_help(Canvas* canvas, KeyCheck* app) {
    kc_header(canvas, art_help, "How it works");
    canvas_set_font(canvas, FontSecondary);
    int total = kc_wrap(canvas, 2, 22, 120, 10, kc_help_text, app->help_scroll, 5);
    if(app->help_scroll + 5 > total && total > 5) app->help_scroll = total - 5;
    if(total > 5) elements_scrollbar_pos(canvas, 127, 14, 48, app->help_scroll, total - 4);
}

static void kc_draw_cb(Canvas* canvas, void* ctx) {
    KeyCheck* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    switch(app->screen) {
    case KcScreenHome:
        kc_draw_home(canvas, app);
        break;
    case KcScreenListen1:
        kc_draw_listen(canvas, app, 1);
        break;
    case KcScreenGot1:
        kc_draw_got1(canvas, app);
        break;
    case KcScreenListen2:
        kc_draw_listen(canvas, app, 2);
        break;
    case KcScreenResult:
        kc_draw_result(canvas, app);
        break;
    case KcScreenHistory:
        kc_draw_history(canvas, app);
        break;
    case KcScreenHelp:
        kc_draw_help(canvas, app);
        break;
    }
    furi_mutex_release(app->mutex);
}

/* ---------- input ---------- */

static void kc_input_cb(InputEvent* input, void* ctx) {
    KeyCheck* app = ctx;
    KcEvent e = {.type = KcEventInput, .input = *input};
    furi_message_queue_put(app->queue, &e, FuriWaitForever);
}

static void kc_timer_cb(void* ctx) {
    KeyCheck* app = ctx;
    KcEvent e = {.type = KcEventTick};
    furi_message_queue_put(app->queue, &e, 0);
}

static void kc_cancel_listen(KeyCheck* app) {
    app->armed = false;
    kc_rx_stop(app);
    app->screen = KcScreenHome;
}

static void kc_handle_input(KeyCheck* app, InputEvent* in) {
    bool press = in->type == InputTypeShort;
    bool rep = press || in->type == InputTypeRepeat;

    switch(app->screen) {
    case KcScreenHome:
        if(press && in->key == InputKeyBack) {
            app->running = false;
        } else if(rep && in->key == InputKeyUp) {
            app->home_idx = (app->home_idx + 3) % 4;
        } else if(rep && in->key == InputKeyDown) {
            app->home_idx = (app->home_idx + 1) % 4;
        } else if(app->home_idx == 1 && rep && (in->key == InputKeyLeft || in->key == InputKeyRight)) {
            int n = KC_FREQ_COUNT + 1;
            int d = in->key == InputKeyRight ? 1 : -1;
            app->freq_sel = (app->freq_sel + n + d) % n;
        } else if(press && in->key == InputKeyOk) {
            if(app->home_idx == 0) {
                kc_start_check(app);
            } else if(app->home_idx == 1) {
                app->freq_sel = (app->freq_sel + 1) % (KC_FREQ_COUNT + 1);
            } else if(app->home_idx == 2) {
                app->hist_idx = 0;
                app->screen = KcScreenHistory;
            } else {
                app->help_scroll = 0;
                app->screen = KcScreenHelp;
            }
        }
        break;

    case KcScreenListen1:
    case KcScreenListen2:
        if(press && (in->key == InputKeyBack || in->key == InputKeyLeft)) kc_cancel_listen(app);
        break;

    case KcScreenGot1:
        if(press && in->key == InputKeyOk) {
            kc_start_second(app);
        } else if(press && in->key == InputKeyBack) {
            app->screen = KcScreenHome;
        }
        break;

    case KcScreenResult:
        if(app->details) {
            if(press && (in->key == InputKeyLeft || in->key == InputKeyBack)) {
                app->details = false;
            } else if(press && in->key == InputKeyOk) {
                app->screen = KcScreenHome;
            }
        } else {
            if(press && in->key == InputKeyLeft) {
                kc_start_check(app);
            } else if(press && in->key == InputKeyRight) {
                app->details = true;
            } else if(press && (in->key == InputKeyOk || in->key == InputKeyBack)) {
                app->screen = KcScreenHome;
            }
        }
        break;

    case KcScreenHistory:
        if(press && in->key == InputKeyBack) {
            app->screen = KcScreenHome;
        } else if(rep && in->key == InputKeyUp && app->hist_idx > 0) {
            app->hist_idx--;
        } else if(rep && in->key == InputKeyDown && app->hist_idx + 1 < app->hist_count) {
            app->hist_idx++;
        }
        break;

    case KcScreenHelp:
        if(press && in->key == InputKeyBack) {
            app->screen = KcScreenHome;
        } else if(rep && in->key == InputKeyUp && app->help_scroll > 0) {
            app->help_scroll--;
        } else if(rep && in->key == InputKeyDown) {
            app->help_scroll++;
        }
        break;
    }
}

/* ---------- lifecycle ---------- */

static KeyCheck* kc_alloc(void) {
    KeyCheck* app = malloc(sizeof(KeyCheck));
    memset(app, 0, sizeof(KeyCheck));
    app->queue = furi_message_queue_alloc(16, sizeof(KcEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->preset.name = furi_string_alloc_set(KC_PRESET_NAME);
    app->running = true;
    app->screen = KcScreenHome;

    subghz_devices_init();
    app->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    subghz_devices_begin(app->device);
    subghz_devices_idle(app->device);

    app->environment = subghz_environment_alloc();
    subghz_environment_set_protocol_registry(app->environment, &subghz_protocol_registry);

    app->receiver = subghz_receiver_alloc_init(app->environment);
    subghz_receiver_set_filter(app->receiver, SubGhzProtocolFlag_Decodable);
    subghz_receiver_set_rx_callback(app->receiver, kc_rx_cb, app);

    app->worker = subghz_worker_alloc();
    subghz_worker_set_overrun_callback(app->worker, (SubGhzWorkerOverrunCallback)subghz_receiver_reset);
    subghz_worker_set_pair_callback(app->worker, (SubGhzWorkerPairCallback)subghz_receiver_decode);
    subghz_worker_set_context(app->worker, app->receiver);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, kc_draw_cb, app);
    view_port_input_callback_set(app->view_port, kc_input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    app->notif = furi_record_open(RECORD_NOTIFICATION);

    app->timer = furi_timer_alloc(kc_timer_cb, FuriTimerTypePeriodic, app);

    kc_hist_load(app);
    return app;
}

static void kc_free(KeyCheck* app) {
    app->armed = false;
    kc_rx_stop(app);
    furi_timer_free(app->timer);

    subghz_devices_sleep(app->device);
    subghz_devices_end(app->device);
    subghz_devices_deinit();

    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);

    subghz_receiver_free(app->receiver);
    subghz_worker_free(app->worker);
    subghz_environment_free(app->environment);

    furi_string_free(app->preset.name);
    furi_mutex_free(app->mutex);
    furi_message_queue_free(app->queue);
    free(app);
}

int32_t key_check_app(void* p) {
    UNUSED(p);
    KeyCheck* app = kc_alloc();

    /* Locking: the rx callback (worker thread) never takes app->mutex, so the
     * main loop may hold it while stopping the worker. */
    KcEvent ev;
    uint32_t ticks = 0;
    while(app->running) {
        if(furi_message_queue_get(app->queue, &ev, FuriWaitForever) != FuriStatusOk) continue;
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(ev.type == KcEventTick) {
            app->frame++;
            ticks++;
            if(app->hopping && app->rx_on && (ticks % 3) == 0) kc_hop(app);
        } else if(ev.type == KcEventCaptured) {
            if(app->screen == KcScreenListen1 || app->screen == KcScreenListen2) kc_on_captured(app);
        } else {
            kc_handle_input(app, &ev.input);
        }
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }

    kc_free(app);
    return 0;
}
