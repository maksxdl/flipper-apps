/*
 * SubHunter - Sub-GHz hopping scanner for Flipper Zero (Momentum firmware)
 *
 * Idea:
 *   - The radio hops through a list of frequencies (frequency hopping) and
 *     decodes any signal it catches on any of them. This gives the
 *     "listen to everything at once" feeling of a frequency analyzer,
 *     without a separate "find frequency -> read" step.
 *   - Every decoded signal is added to a list. You scroll the list, pick one,
 *     and get actions: Emulate now / Save to Sub-GHz / Back.
 *   - Saved signals are written as standard .sub files into /ext/subghz,
 *     so they also show up in the stock Sub-GHz app (Saved).
 *
 * Note: the CC1101 is a single radio and cannot truly receive on all
 * frequencies simultaneously. Hopping listens to each frequency briefly in
 * turn, so a very short remote press may be missed - hold the button a moment.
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
#define SUBHUNTER_HOP_MS 300
#define SUBHUNTER_PRESET FuriHalSubGhzPresetOok650Async
#define SUBHUNTER_PRESET_NAME "FuriHalSubGhzPresetOok650Async"
#define SUBHUNTER_SAVE_DIR "/ext/subghz"
#define TAG "SubHunter"

/* Frequencies the scanner hops through.
 * Fewer entries = faster full sweep = fewer misses, but less coverage.
 * Trim this to the bands you actually use for faster scanning. */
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
    uint32_t frequency; /* frequency it was caught on */
} SubHunterItem;

typedef enum {
    SubHunterEventInput,
    SubHunterEventHop,
} SubHunterEventType;

typedef struct {
    SubHunterEventType type;
    InputEvent input;
} SubHunterEvent;

typedef struct {
    /* GUI */
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    FuriTimer* timer;
    NotificationApp* notifications;

    /* Sub-GHz */
    const SubGhzDevice* device;
    SubGhzEnvironment* environment;
    SubGhzReceiver* receiver;
    SubGhzWorker* worker;
    SubGhzRadioPreset preset;

    /* scan state */
    bool rx_running;
    size_t hop_index;
    uint32_t current_freq;
    float rssi;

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

static void subhunter_radio_rx_at(SubHunter* app, uint32_t freq) {
    subghz_devices_reset(app->device);
    subghz_devices_idle(app->device);
    subghz_devices_load_preset(app->device, SUBHUNTER_PRESET, NULL);
    app->current_freq = freq;
    subghz_devices_set_frequency(app->device, freq);
    subghz_worker_start(app->worker);
    subghz_devices_start_async_rx(app->device, subghz_worker_rx_callback, app->worker);
    app->rx_running = true;
}

static void subhunter_rx_start(SubHunter* app) {
    if(app->rx_running) return;
    subghz_receiver_reset(app->receiver);
    subhunter_radio_rx_at(app, subhunter_hop_list[app->hop_index]);
}

static void subhunter_rx_stop(SubHunter* app) {
    if(!app->rx_running) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_worker_stop(app->worker);
    subghz_devices_idle(app->device);
    subghz_devices_sleep(app->device);
    app->rx_running = false;
}

static void subhunter_hop(SubHunter* app) {
    if(!app->rx_running) return;
    subghz_devices_stop_async_rx(app->device);
    subghz_worker_stop(app->worker);
    subghz_receiver_reset(app->receiver);
    app->hop_index = (app->hop_index + 1) % SUBHUNTER_HOP_COUNT;
    subhunter_radio_rx_at(app, subhunter_hop_list[app->hop_index]);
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
        FuriString* content = furi_string_alloc();
        Stream* stream = flipper_format_get_raw_stream(ff);
        subhunter_stream_to_string(stream, content);

        FuriString* full = furi_string_alloc();
        furi_string_printf(
            full,
            "Filetype: Flipper SubGhz Key File\nVersion: 1\n%s",
            furi_string_get_cstr(content));

        furi_mutex_acquire(app->mutex, FuriWaitForever);

        /* dedup: skip if an identical capture already exists
         * (held static remotes repeat; rolling codes differ each press) */
        bool duplicate = false;
        for(size_t i = 0; i < app->item_count; i++) {
            if(furi_string_equal(app->items[i].sub, full)) {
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
            item->frequency = app->current_freq;
            app->item_count++;
            if(app->notifications) {
                notification_message(app->notifications, &sequence_blink_green_10);
            }
        }

        furi_mutex_release(app->mutex);
        furi_string_free(full);
        furi_string_free(content);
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
    canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, "OK: list");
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
        snprintf(
            buf,
            sizeof(buf),
            "%s  %lu.%02lu",
            furi_string_get_cstr(app->items[idx].name),
            (unsigned long)(f / 1000000UL),
            (unsigned long)((f % 1000000UL) / 10000UL));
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

/* ---------- input / timer ---------- */

static void subhunter_input_callback(InputEvent* input, void* ctx) {
    SubHunter* app = ctx;
    SubHunterEvent e = {.type = SubHunterEventInput, .input = *input};
    furi_message_queue_put(app->queue, &e, FuriWaitForever);
}

static void subhunter_timer_callback(void* ctx) {
    SubHunter* app = ctx;
    SubHunterEvent e = {.type = SubHunterEventHop};
    furi_message_queue_put(app->queue, &e, 0);
}

static void subhunter_enter_scan(SubHunter* app) {
    app->state = SubHunterStateScan;
    subhunter_rx_start(app);
    furi_timer_start(app->timer, furi_ms_to_ticks(SUBHUNTER_HOP_MS));
}

static void subhunter_leave_scan(SubHunter* app) {
    furi_timer_stop(app->timer);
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

    app->queue = furi_message_queue_alloc(16, sizeof(SubHunterEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->status = furi_string_alloc();
    app->preset.name = furi_string_alloc_set(SUBHUNTER_PRESET_NAME);
    app->running = true;
    app->state = SubHunterStateScan;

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

    app->timer = furi_timer_alloc(subhunter_timer_callback, FuriTimerTypePeriodic, app);

    return app;
}

static void subhunter_free(SubHunter* app) {
    subhunter_leave_scan(app);

    subghz_devices_sleep(app->device);
    subghz_devices_end(app->device);
    subghz_devices_deinit();

    furi_timer_free(app->timer);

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
     * (hop / leave_scan join the worker thread, which may be waiting on the
     * mutex inside the rx callback - holding it here would deadlock). While in
     * List/Actions the radio is stopped, so item reads here are race-free. */
    SubHunterEvent event;
    while(app->running) {
        if(furi_message_queue_get(app->queue, &event, FuriWaitForever) != FuriStatusOk) continue;

        if(event.type == SubHunterEventHop) {
            if(app->state == SubHunterStateScan && app->rx_running) {
                app->rssi = subghz_devices_get_rssi(app->device);
                subhunter_hop(app);
            }
        } else if(event.type == SubHunterEventInput) {
            subhunter_handle_input(app, &event.input);
        }

        view_port_update(app->view_port);
    }

    subhunter_free(app);
    return 0;
}
