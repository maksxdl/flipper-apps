/*
 * SubHunter - Sub-GHz hopping scanner for Flipper Zero (Momentum firmware)
 *
 * Idea (works like the Frequency Analyzer, then reads at once):
 *   - SCAN: the radio only measures RSSI on each frequency of the list, about
 *     1 ms per frequency, so a full sweep takes roughly 15 ms.
 *   - LOCK: as soon as one frequency is above the threshold, the radio jumps
 *     there and starts decoding. It stays while the signal is on air.
 *   - Every decoded signal is added to a list with actions:
 *     Emulate now / Save to Sub-GHz / Back.
 *
 * Note: the CC1101 is a single radio. The first packet of a transmission can be
 * lost while the sweep finds it; remotes repeat packets, so a later one is read.
 *
 * This file is written against the OFW/Momentum Sub-GHz library API. It is
 * provided untested (built on a machine without the device). A few lines may
 * need small adjustments for your exact firmware version - they are marked
 * with "ADJUST:" comments. See README.md.
 */

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_subghz.h>
#include <furi_hal_rtc.h>
#include <datetime/datetime.h>

#include <gui/gui.h>
#include <gui/view_port.h>
#include <input/input.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include <flipper_format/flipper_format.h>
#include <flipper_format/flipper_format_i.h>
#include <toolbox/stream/stream.h>

#include <lib/subghz/subghz_worker.h>
#include <lib/subghz/receiver.h>
#include <lib/subghz/transmitter.h>
#include <lib/subghz/environment.h>
#include <lib/subghz/types.h>
#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

/* The concrete protocol registry is exported by the firmware API. We declare
 * the symbol directly instead of including protocol_items.h, whose path is not
 * exposed in the ufbt/Momentum app SDK. The type comes from environment.h. */
extern const SubGhzProtocolRegistry subghz_protocol_registry;

#define SUBHUNTER_MAX_ITEMS 64
#define SUBHUNTER_SETTLE_US 700 /* time for RSSI to become valid after RX on */
#define SUBHUNTER_HOLD_MS 600 /* stay this long after the signal disappears */
#define SUBHUNTER_MAX_LOCK_MS 3000 /* do not stick to constant interference */
#define SUBHUNTER_IGNORE_MS 4000 /* then skip that frequency for a while */
#define SUBHUNTER_IGNORE_SLOTS 4 /* remembers this many noisy frequencies at once */
#define SUBHUNTER_THRESHOLD_DEFAULT (-75)
#define SUBHUNTER_THRESHOLD_MIN (-95)
#define SUBHUNTER_THRESHOLD_MAX (-45)
#define SUBHUNTER_PRESET FuriHalSubGhzPresetOok650Async
/* The short alias subghz_block_generic_get_preset_name() maps to the real
 * preset when it writes the "Preset" line of a saved file. The full name
 * ("FuriHalSubGhzPresetOok650Async") is not one of the names it recognizes,
 * so it used to fall back to "FuriHalSubGhzPresetCustom" with no register
 * table - a file like that loads fine inside SubHunter (which never reads
 * Preset back) but is invalid everywhere else, the stock Sub-GHz file
 * browser included. */
#define SUBHUNTER_PRESET_NAME "AM650"
#define SUBHUNTER_SAVE_DIR "/ext/subghz"
#define TAG "SubHunter"

/* Frequencies the scanner sweeps.
 * Fewer entries = faster full sweep, but less coverage. */
static const uint32_t subhunter_hop_list[] = {
    300000000,
    303875000,
    310000000,
    315000000,
    318000000,
    390000000,
    418000000,
    433420000,
    433920000,
    434420000,
    868350000,
    915000000,
};
#define SUBHUNTER_HOP_COUNT (sizeof(subhunter_hop_list) / sizeof(subhunter_hop_list[0]))

typedef enum {
    SubHunterStateScan,
    SubHunterStateList,
    SubHunterStateActions,
} SubHunterState;

typedef struct {
    FuriString* name; /* protocol name, for the list label */
    FuriString* sub; /* full .sub file text (header + serialized key) */
    FuriString* sig; /* "Protocol Key" dedup signature, frequency left out:
                       * the same button can get locked on slightly
                       * different hop-list frequencies between presses */
    uint32_t frequency; /* frequency it was caught on */
    uint32_t timestamp; /* furi_hal_rtc_get_timestamp() at capture */
} SubHunterItem;

typedef struct {
    /* GUI */
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue; /* InputEvent */
    FuriMutex* mutex;
    NotificationApp* notifications;

    /* Sub-GHz */
    const SubGhzDevice* device;
    SubGhzEnvironment* environment;
    SubGhzReceiver* receiver;
    SubGhzWorker* worker;
    SubGhzRadioPreset preset;

    /* scan state */
    bool rx_running;
    bool locked; /* true: decoding on current_freq */
    uint32_t current_freq; /* locked or last caught frequency */
    float rssi;
    int threshold;
    uint32_t lock_tick;
    uint32_t signal_tick;
    /* small ring of recently-ignored frequencies: a single slot used to
     * bounce between a noisy frequency and its noisy neighbours once each
     * was ignored in turn - this remembers a handful at once. */
    uint32_t ignore_freq[SUBHUNTER_IGNORE_SLOTS];
    uint32_t ignore_tick[SUBHUNTER_IGNORE_SLOTS];
    size_t ignore_next;

    /* captured signals */
    SubHunterItem items[SUBHUNTER_MAX_ITEMS];
    size_t item_count;

    /* ui state */
    SubHunterState state;
    size_t list_index; /* selected item in the list */
    size_t action_index; /* 0=emulate, 1=save, 2=back */
    FuriString* status; /* transient message shown on the actions screen */

    bool running;
} SubHunter;

/* ---------- small helpers ---------- */

static void subhunter_stream_to_string(Stream* stream, FuriString* out) {
    furi_string_reset(out);
    stream_seek(stream, 0, StreamOffsetFromStart);
    uint8_t buf[64];
    size_t ret;
    do {
        ret = stream_read(stream, buf, sizeof(buf));
        for(size_t i = 0; i < ret; i++) {
            furi_string_push_back(out, (char)buf[i]);
        }
    } while(ret > 0);
}

static void subhunter_sanitize(const char* in, char* out, size_t out_size) {
    size_t j = 0;
    for(size_t i = 0; in[i] != '\0' && j + 1 < out_size; i++) {
        char c = in[i];
        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out[j++] = c;
        } else {
            out[j++] = '_';
        }
    }
    out[j] = '\0';
}

/* ---------- radio control (scan) ---------- */

/* Tune, switch to RX and read RSSI. No decoder here, so it is fast. */
static float subhunter_probe(SubHunter* app, uint32_t freq) {
    subghz_devices_idle(app->device);
    subghz_devices_set_frequency(app->device, freq);
    subghz_devices_flush_rx(app->device);
    subghz_devices_set_rx(app->device);
    furi_delay_us(SUBHUNTER_SETTLE_US);
    return subghz_devices_get_rssi(app->device);
}

static void subhunter_lock(SubHunter* app, uint32_t freq) {
    subghz_devices_idle(app->device);
    subghz_devices_set_frequency(app->device, freq);
    app->current_freq = freq;
    subghz_receiver_reset(app->receiver);
    subghz_worker_start(app->worker);
    subghz_devices_start_async_rx(app->device, subghz_worker_rx_callback, app->worker);
    app->locked = true;
    app->lock_tick = app->signal_tick = furi_get_tick();
}

static void subhunter_unlock(SubHunter* app) {
    if(!app->locked) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_worker_stop(app->worker);
    subghz_devices_idle(app->device);
    app->locked = false;
}

static bool subhunter_is_ignored(SubHunter* app, uint32_t freq) {
    uint32_t now = furi_get_tick();
    for(size_t i = 0; i < SUBHUNTER_IGNORE_SLOTS; i++) {
        if(app->ignore_freq[i] == freq &&
           now - app->ignore_tick[i] < furi_ms_to_ticks(SUBHUNTER_IGNORE_MS)) {
            return true;
        }
    }
    return false;
}

static void subhunter_ignore_add(SubHunter* app, uint32_t freq) {
    app->ignore_freq[app->ignore_next] = freq;
    app->ignore_tick[app->ignore_next] = furi_get_tick();
    app->ignore_next = (app->ignore_next + 1) % SUBHUNTER_IGNORE_SLOTS;
}

/* One pass over the list. Returns as soon as something is found. */
static void subhunter_sweep(SubHunter* app) {
    float best = -127.0f;

    for(size_t i = 0; i < SUBHUNTER_HOP_COUNT; i++) {
        uint32_t freq = subhunter_hop_list[i];
        if(subhunter_is_ignored(app, freq)) continue;
        if(!subghz_devices_is_frequency_valid(app->device, freq)) continue;

        float rssi = subhunter_probe(app, freq);
        if(rssi > best) best = rssi;
        if(rssi <= (float)app->threshold) continue;

        /* Lock right away: every extra microsecond here can be the end of a
         * short remote press. The 650 kHz filter is wide enough to still
         * decode a signal that sits a bit off this exact frequency, so there
         * is no need to hunt for a better neighbour first (that used to cost
         * a second probe, and with it, part of the packet). */
        app->rssi = rssi;
        subhunter_lock(app, freq);
        return;
    }

    app->rssi = best;
}

/* While locked: keep reading as long as the signal is on air. */
static void subhunter_lock_tick(SubHunter* app) {
    uint32_t now = furi_get_tick();
    app->rssi = subghz_devices_get_rssi(app->device);
    if(app->rssi > (float)app->threshold) app->signal_tick = now;

    if(now - app->signal_tick > furi_ms_to_ticks(SUBHUNTER_HOLD_MS)) {
        subhunter_unlock(app);
    } else if(now - app->lock_tick > furi_ms_to_ticks(SUBHUNTER_MAX_LOCK_MS)) {
        /* Held this long without ever dropping below the threshold - this is
         * a steady noise source, not a remote press, so give up on it and
         * come back to it only after SUBHUNTER_IGNORE_MS. */
        subhunter_ignore_add(app, app->current_freq);
        subhunter_unlock(app);
    }
}

/* Manual version of the same give-up, for "this is clearly noise, move on
 * now" instead of waiting out SUBHUNTER_MAX_LOCK_MS. */
static void subhunter_force_reset(SubHunter* app) {
    if(app->locked) subhunter_ignore_add(app, app->current_freq);
    subhunter_unlock(app);
}

static void subhunter_rx_start(SubHunter* app) {
    if(app->rx_running) return;
    subghz_devices_reset(app->device);
    subghz_devices_idle(app->device);
    subghz_devices_load_preset(app->device, SUBHUNTER_PRESET, NULL);
    app->rx_running = true;
}

static void subhunter_rx_stop(SubHunter* app) {
    if(!app->rx_running) return;
    subhunter_unlock(app);
    subghz_devices_idle(app->device);
    subghz_devices_sleep(app->device);
    app->rx_running = false;
}

/* ---------- receiver callback (worker thread) ---------- */

static void
    subhunter_rx_callback(SubGhzReceiver* receiver, SubGhzProtocolDecoderBase* decoder, void* ctx) {
    SubHunter* app = ctx;

    FlipperFormat* ff = flipper_format_string_alloc();
    furi_string_set(app->preset.name, SUBHUNTER_PRESET_NAME);
    app->preset.frequency = app->current_freq;
    app->preset.data = NULL;
    app->preset.data_size = 0;

    /* ADJUST: on some firmware versions this returns bool instead of
     * SubGhzProtocolStatus. If build complains, compare against "true". */
    SubGhzProtocolStatus st = subghz_protocol_decoder_base_serialize(decoder, ff, &app->preset);

    if(st == SubGhzProtocolStatusOk) {
        /* subghz_protocol_decoder_base_serialize() already wrote the
         * "Filetype: ..." / "Version: 1" header into ff itself (via
         * subghz_block_generic_serialize_common), together with Frequency,
         * Preset and Protocol. Just take the stream as-is - prepending our
         * own header here used to duplicate it and break parsing. */
        FuriString* full = furi_string_alloc();
        Stream* stream = flipper_format_get_raw_stream(ff);
        subhunter_stream_to_string(stream, full);

        /* Build a dedup signature from Protocol + Key (+ Bit, to tell apart
         * two protocols that happen to share a key width), deliberately
         * leaving Frequency out of it: the same remote button can get
         * locked on slightly different neighbouring hop-list frequencies
         * between presses, which used to defeat exact-text dedup. */
        FuriString* sig = furi_string_alloc();
        FuriString* tmp = furi_string_alloc();
        flipper_format_rewind(ff);
        if(flipper_format_read_string(ff, "Protocol", tmp)) {
            furi_string_cat(sig, tmp);
        }
        flipper_format_rewind(ff);
        if(flipper_format_read_string(ff, "Bit", tmp)) {
            furi_string_cat(sig, " ");
            furi_string_cat(sig, tmp);
        }
        flipper_format_rewind(ff);
        if(flipper_format_read_string(ff, "Key", tmp)) {
            furi_string_cat(sig, " ");
            furi_string_cat(sig, tmp);
        }
        furi_string_free(tmp);

        furi_mutex_acquire(app->mutex, FuriWaitForever);

        /* dedup: skip if the same protocol+key already exists
         * (held static remotes repeat; rolling codes differ each press) */
        bool duplicate = false;
        for(size_t i = 0; i < app->item_count; i++) {
            if(furi_string_equal(app->items[i].sig, sig)) {
                duplicate = true;
                break;
            }
        }

        if(!duplicate && app->item_count < SUBHUNTER_MAX_ITEMS) {
            SubHunterItem* item = &app->items[app->item_count];
            const char* pname =
                (decoder->protocol && decoder->protocol->name) ? decoder->protocol->name : "Unknown";
            item->name = furi_string_alloc_set_str(pname);
            item->sub = furi_string_alloc_set(full);
            item->sig = furi_string_alloc_set(sig);
            item->frequency = app->current_freq;
            item->timestamp = furi_hal_rtc_get_timestamp();
            app->item_count++;
            if(app->notifications) {
                notification_message(app->notifications, &sequence_blink_green_10);
            }
        }

        furi_mutex_release(app->mutex);
        furi_string_free(full);
        furi_string_free(sig);
    }

    flipper_format_free(ff);
    subghz_receiver_reset(receiver);
}

/* ---------- actions ---------- */

static void subhunter_emulate(SubHunter* app, SubHunterItem* item) {
    FlipperFormat* ff = flipper_format_string_alloc();
    Stream* stream = flipper_format_get_raw_stream(ff);
    stream_clean(stream);
    stream_write_cstring(stream, furi_string_get_cstr(item->sub));
    /* Writing left the stream positioned after the text just written, so a
     * read right after it finds nothing and "Protocol" never matches -
     * rewind to the start first. */
    flipper_format_rewind(ff);

    FuriString* proto = furi_string_alloc();
    bool ok = false;

    if(flipper_format_read_string(ff, "Protocol", proto)) {
        SubGhzTransmitter* tx =
            subghz_transmitter_alloc_init(app->environment, furi_string_get_cstr(proto));
        if(tx) {
            flipper_format_rewind(ff);
            if(subghz_transmitter_deserialize(tx, ff) == SubGhzProtocolStatusOk) {
                subghz_devices_reset(app->device);
                subghz_devices_idle(app->device);
                subghz_devices_load_preset(app->device, SUBHUNTER_PRESET, NULL);
                subghz_devices_set_frequency(app->device, item->frequency);

                if(subghz_devices_start_async_tx(app->device, subghz_transmitter_yield, tx)) {
                    while(!subghz_devices_is_async_complete_tx(app->device)) {
                        furi_delay_ms(15);
                    }
                    subghz_devices_stop_async_tx(app->device);
                    ok = true;
                }
                subghz_devices_idle(app->device);
                subghz_devices_sleep(app->device);
            }
            subghz_transmitter_free(tx);
        }
    }

    furi_string_free(proto);
    flipper_format_free(ff);

    if(app->notifications) {
        notification_message(
            app->notifications, ok ? &sequence_blink_magenta_10 : &sequence_blink_red_10);
    }
    furi_string_set(app->status, ok ? "Sent!" : "Emulate failed");
}

static bool subhunter_save(SubHunter* app, SubHunterItem* item) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, SUBHUNTER_SAVE_DIR);

    char safe[32];
    subhunter_sanitize(furi_string_get_cstr(item->name), safe, sizeof(safe));

    FuriString* path = furi_string_alloc();
    furi_string_printf(
        path,
        "%s/SubHunter_%s_%lu.sub",
        SUBHUNTER_SAVE_DIR,
        safe,
        (unsigned long)furi_hal_rtc_get_timestamp());

    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, furi_string_get_cstr(path), FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        size_t len = furi_string_size(item->sub);
        ok = (storage_file_write(file, furi_string_get_cstr(item->sub), len) == len);
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);

    if(app->notifications) {
        notification_message(
            app->notifications, ok ? &sequence_success : &sequence_blink_red_10);
    }
    furi_string_set(app->status, ok ? "Saved to SubGhz" : "Save failed");
    return ok;
}

/* ---------- drawing ---------- */

static void subhunter_draw_freq(Canvas* canvas, uint32_t freq, int x, int y) {
    char buf[16];
    uint32_t mhz = freq / 1000000UL;
    uint32_t frac = (freq % 1000000UL) / 10000UL;
    snprintf(buf, sizeof(buf), "%lu.%02lu", (unsigned long)mhz, (unsigned long)frac);
    canvas_draw_str_aligned(canvas, x, y, AlignCenter, AlignCenter, buf);
}

static void subhunter_draw_scan(Canvas* canvas, SubHunter* app) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "SubHunter");
    canvas_draw_line(canvas, 0, 12, 128, 12);

    canvas_set_font(canvas, FontBigNumbers);
    subhunter_draw_freq(canvas, app->current_freq, 56, 30);
    canvas_set_font(canvas, FontSecondary);
    char thr[12];
    snprintf(thr, sizeof(thr), "%d dBm", app->threshold);
    canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, thr);
    canvas_draw_str_aligned(
        canvas, 72, 10, AlignCenter, AlignBottom, app->locked ? "READ" : "scan");
    canvas_draw_str(canvas, 104, 33, "MHz");

    /* RSSI bar: map roughly -90 dBm (empty) .. -55 dBm (full) */
    int level = (int)((app->rssi + 90.0f) * (100.0f / 35.0f));
    if(level < 0) level = 0;
    if(level > 100) level = 100;
    int bar_w = (120 * level) / 100;
    canvas_draw_frame(canvas, 4, 40, 120, 7);
    if(bar_w > 0) canvas_draw_box(canvas, 4, 40, bar_w, 7);

    char buf[24];
    snprintf(buf, sizeof(buf), "Found: %u", (unsigned)app->item_count);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 62, buf);
    if(app->locked) {
        /* only useful while stuck reading a frequency, so only shown then */
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK:list V:skip");
    } else {
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK: list");
    }
}

static void subhunter_draw_list(Canvas* canvas, SubHunter* app) {
    char buf[40];
    canvas_set_font(canvas, FontPrimary);
    snprintf(buf, sizeof(buf), "Signals: %u", (unsigned)app->item_count);
    canvas_draw_str(canvas, 2, 10, buf);
    canvas_draw_line(canvas, 0, 12, 128, 12);

    canvas_set_font(canvas, FontSecondary);

    if(app->item_count == 0) {
        canvas_draw_str(canvas, 2, 30, "No signals yet.");
        canvas_draw_str(canvas, 2, 42, "Back to keep scanning.");
        return;
    }

    const int rows = 4;
    const int row_h = 11;
    size_t first = 0;
    if(app->list_index >= (size_t)rows) first = app->list_index - (rows - 1);

    for(int r = 0; r < rows; r++) {
        size_t idx = first + r;
        if(idx >= app->item_count) break;
        int y = 14 + r * row_h;
        bool sel = (idx == app->list_index);
        if(sel) {
            canvas_draw_box(canvas, 0, y, 128, row_h);
            canvas_set_color(canvas, ColorWhite);
        }
        uint32_t f = app->items[idx].frequency;
        DateTime dt;
        datetime_timestamp_to_datetime(app->items[idx].timestamp, &dt);
        snprintf(
            buf,
            sizeof(buf),
            "%s %lu.%02lu %02u:%02u",
            furi_string_get_cstr(app->items[idx].name),
            (unsigned long)(f / 1000000UL),
            (unsigned long)((f % 1000000UL) / 10000UL),
            dt.hour,
            dt.minute);
        canvas_draw_str(canvas, 3, y + 9, buf);
        if(sel) canvas_set_color(canvas, ColorBlack);
    }
}

static void subhunter_draw_actions(Canvas* canvas, SubHunter* app) {
    char buf[40];
    SubHunterItem* item = &app->items[app->list_index];

    canvas_set_font(canvas, FontPrimary);
    uint32_t f = item->frequency;
    snprintf(
        buf,
        sizeof(buf),
        "%s %lu.%02lu",
        furi_string_get_cstr(item->name),
        (unsigned long)(f / 1000000UL),
        (unsigned long)((f % 1000000UL) / 10000UL));
    canvas_draw_str(canvas, 2, 10, buf);
    canvas_draw_line(canvas, 0, 12, 128, 12);

    static const char* labels[3] = {"Emulate now", "Save to SubGhz", "Back"};
    canvas_set_font(canvas, FontSecondary);
    for(int i = 0; i < 3; i++) {
        int y = 14 + i * 12;
        bool sel = ((size_t)i == app->action_index);
        if(sel) {
            canvas_draw_box(canvas, 0, y, 128, 12);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 4, y + 9, labels[i]);
        if(sel) canvas_set_color(canvas, ColorBlack);
    }

    DateTime dt;
    datetime_timestamp_to_datetime(item->timestamp, &dt);
    snprintf(buf, sizeof(buf), "caught %02u:%02u:%02u", dt.hour, dt.minute, dt.second);
    canvas_draw_str(canvas, 2, 62, buf);

    if(!furi_string_empty(app->status)) {
        canvas_draw_str_aligned(
            canvas, 126, 62, AlignRight, AlignBottom, furi_string_get_cstr(app->status));
    }
}

static void subhunter_draw_callback(Canvas* canvas, void* ctx) {
    SubHunter* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(canvas);
    switch(app->state) {
    case SubHunterStateScan:
        subhunter_draw_scan(canvas, app);
        break;
    case SubHunterStateList:
        subhunter_draw_list(canvas, app);
        break;
    case SubHunterStateActions:
        subhunter_draw_actions(canvas, app);
        break;
    }
    furi_mutex_release(app->mutex);
}

/* ---------- input ---------- */

static void subhunter_input_callback(InputEvent* input, void* ctx) {
    SubHunter* app = ctx;
    furi_message_queue_put(app->queue, input, FuriWaitForever);
}

static void subhunter_enter_scan(SubHunter* app) {
    app->state = SubHunterStateScan;
    subhunter_rx_start(app);
}

static void subhunter_leave_scan(SubHunter* app) {
    subhunter_rx_stop(app);
}

static void subhunter_handle_input(SubHunter* app, InputEvent* input) {
    bool nav = (input->type == InputTypeShort) || (input->type == InputTypeRepeat);
    bool press = (input->type == InputTypeShort);

    switch(app->state) {
    case SubHunterStateScan:
        if(press && input->key == InputKeyOk) {
            subhunter_leave_scan(app);
            app->state = SubHunterStateList;
            app->list_index = 0;
        } else if(press && input->key == InputKeyBack) {
            app->running = false;
        } else if(nav && input->key == InputKeyLeft) {
            if(app->threshold > SUBHUNTER_THRESHOLD_MIN) app->threshold -= 5;
        } else if(nav && input->key == InputKeyRight) {
            if(app->threshold < SUBHUNTER_THRESHOLD_MAX) app->threshold += 5;
        } else if(press && input->key == InputKeyDown) {
            /* "this is just noise, move on" - skip the current frequency
             * right now instead of waiting out SUBHUNTER_MAX_LOCK_MS. */
            subhunter_force_reset(app);
        }
        break;

    case SubHunterStateList:
        if(app->item_count == 0) {
            if(press && input->key == InputKeyBack) subhunter_enter_scan(app);
            break;
        }
        if(nav && input->key == InputKeyUp) {
            if(app->list_index > 0) app->list_index--;
        } else if(nav && input->key == InputKeyDown) {
            if(app->list_index + 1 < app->item_count) app->list_index++;
        } else if(press && input->key == InputKeyOk) {
            app->state = SubHunterStateActions;
            app->action_index = 0;
            furi_string_reset(app->status);
        } else if(press && input->key == InputKeyBack) {
            subhunter_enter_scan(app);
        }
        break;

    case SubHunterStateActions:
        if(nav && input->key == InputKeyUp) {
            if(app->action_index > 0) app->action_index--;
        } else if(nav && input->key == InputKeyDown) {
            if(app->action_index < 2) app->action_index++;
        } else if(press && input->key == InputKeyOk) {
            SubHunterItem* item = &app->items[app->list_index];
            if(app->action_index == 0) {
                subhunter_emulate(app, item);
            } else if(app->action_index == 1) {
                subhunter_save(app, item);
            } else {
                app->state = SubHunterStateList;
            }
        } else if(press && input->key == InputKeyBack) {
            app->state = SubHunterStateList;
        }
        break;
    }
}

/* ---------- alloc / free ---------- */

static SubHunter* subhunter_alloc(void) {
    SubHunter* app = malloc(sizeof(SubHunter));
    memset(app, 0, sizeof(SubHunter));

    app->queue = furi_message_queue_alloc(16, sizeof(InputEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->status = furi_string_alloc();
    app->preset.name = furi_string_alloc_set(SUBHUNTER_PRESET_NAME);
    app->running = true;
    app->state = SubHunterStateScan;
    app->threshold = SUBHUNTER_THRESHOLD_DEFAULT;
    app->rssi = -127.0f;

    /* Sub-GHz radio device (internal CC1101) via the devices API */
    subghz_devices_init();
    app->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    subghz_devices_begin(app->device);
    subghz_devices_idle(app->device);

    /* Sub-GHz environment + protocol registry */
    app->environment = subghz_environment_alloc();
    subghz_environment_set_protocol_registry(app->environment, &subghz_protocol_registry);
    /* No keystore / rainbow tables are loaded, to stay portable across firmware
     * versions. Fixed-code OOK remotes decode fine without them. To add Keeloq /
     * CAME Atomo / Nice Flor-S decoding later, load the keystore and rainbow
     * tables here (setter names vary by firmware). */

    app->receiver = subghz_receiver_alloc_init(app->environment);
    subghz_receiver_set_filter(app->receiver, SubGhzProtocolFlag_Decodable);
    subghz_receiver_set_rx_callback(app->receiver, subhunter_rx_callback, app);

    app->worker = subghz_worker_alloc();
    subghz_worker_set_overrun_callback(
        app->worker, (SubGhzWorkerOverrunCallback)subghz_receiver_reset);
    subghz_worker_set_pair_callback(
        app->worker, (SubGhzWorkerPairCallback)subghz_receiver_decode);
    subghz_worker_set_context(app->worker, app->receiver);

    /* GUI */
    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, subhunter_draw_callback, app);
    view_port_input_callback_set(app->view_port, subhunter_input_callback, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);

    return app;
}

static void subhunter_free(SubHunter* app) {
    subhunter_leave_scan(app);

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

    for(size_t i = 0; i < app->item_count; i++) {
        furi_string_free(app->items[i].name);
        furi_string_free(app->items[i].sub);
        furi_string_free(app->items[i].sig);
    }

    furi_string_free(app->preset.name);
    furi_string_free(app->status);
    furi_mutex_free(app->mutex);
    furi_message_queue_free(app->queue);
    free(app);
}

/* ---------- entry point ---------- */

int32_t sub_hunter_app(void* p) {
    UNUSED(p);
    SubHunter* app = subhunter_alloc();

    /* start scanning right away */
    subhunter_enter_scan(app);

    /* NOTE on locking: app->mutex guards only the captured-items list, and is
     * taken inside the rx callback (worker thread) and inside the draw callback
     * (gui thread). The main loop must NOT hold it while stopping the worker
     * (unlock / leave_scan join the worker thread, which may be waiting on the
     * mutex inside the rx callback - holding it here would deadlock). While in
     * List/Actions the radio is stopped, so item reads here are race-free. */
    InputEvent input;
    uint32_t draw_tick = 0;
    while(app->running) {
        bool scanning = app->state == SubHunterStateScan;
        bool was_locked = app->locked;

        if(scanning) {
            if(app->locked) {
                subhunter_lock_tick(app);
            } else {
                subhunter_sweep(app);
            }
        }

        /* short waits while scanning, sleep while in the list */
        uint32_t wait = !scanning ? FuriWaitForever : (app->locked ? furi_ms_to_ticks(10) : 1);
        bool redraw = false;
        if(furi_message_queue_get(app->queue, &input, wait) == FuriStatusOk) {
            subhunter_handle_input(app, &input);
            redraw = true;
        }

        uint32_t now = furi_get_tick();
        if(redraw || was_locked != app->locked || now - draw_tick >= furi_ms_to_ticks(100)) {
            draw_tick = now;
            view_port_update(app->view_port);
        }
    }

    subhunter_free(app);
    return 0;
}
