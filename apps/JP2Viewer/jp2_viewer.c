/*
 * JP2 Viewer - shows JPEG 2000 pictures on the Flipper screen.
 *
 * Fit view: Up/Down brightness, Left/Right contrast, OK zoom, hold OK dither.
 * Zoom view: arrows move, OK back to fit. Back returns to the file list.
 */
#include <furi.h>
#include <furi_hal.h>

#include <dialogs/dialogs.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "demo.h"
#include "jp2_dec.h"

#define APP_DIR EXT_PATH("apps_data/jp2_viewer")
#define DEMO_FILE EXT_PATH("apps_data/jp2_viewer/demo.jp2")
#define DITHER_COUNT 3

static const char* const dither_name[DITHER_COUNT] = {"Smooth", "Pattern", "Threshold"};

typedef enum {
    StateLoading,
    StateView,
    StateError,
} ViewState;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    File* file;

    ViewState state;
    const char* error;
    int tile, tiles;
    bool cancel;

    Jp2Image image;
    uint8_t screen[128 * 64 / 8]; /* dithered picture */
    bool zoom;
    int pan_x, pan_y;
    int bright, contrast;
    int dither;
    uint32_t hint_until;
    char hint[24];
} Viewer;

/* ---------- decoder callbacks ---------- */

static size_t io_read(void* ctx, void* buf, size_t len) {
    Viewer* app = ctx;
    return storage_file_read(app->file, buf, len);
}

static bool io_seek(void* ctx, uint32_t pos) {
    Viewer* app = ctx;
    return storage_file_seek(app->file, pos, true);
}

static size_t io_max_block(void* ctx) {
    UNUSED(ctx);
    return memmgr_heap_get_max_free_block();
}

static bool io_progress(void* ctx, int done, int total) {
    Viewer* app = ctx;
    InputEvent in;
    while(furi_message_queue_get(app->queue, &in, 0) == FuriStatusOk) {
        if(in.key == InputKeyBack && in.type == InputTypeShort) app->cancel = true;
    }
    if(done >= 0) {
        app->tile = done;
        app->tiles = total;
        view_port_update(app->view_port);
        furi_delay_ms(1);
    }
    return !app->cancel;
}

/* ---------- picture -> screen ---------- */

/* source rectangle shown on screen: the whole image, or 1:1 when zoomed */
static void render(Viewer* app) {
    const Jp2Image* im = &app->image;
    if(!im->pix) return;

    int dw, dh; /* size of the picture on screen */
    if(app->zoom) {
        dw = im->w < 128 ? im->w * 2 : (im->w > 128 ? 128 : im->w);
        dh = im->w < 128 ? im->h * 2 : (im->h > 64 ? 64 : im->h);
        if(dw > 128) dw = 128;
        if(dh > 64) dh = 64;
    } else {
        dw = 128;
        dh = im->h * 128 / im->w;
        if(dh > 64) {
            dh = 64;
            dw = im->w * 64 / im->h;
        }
        if(dw < 1) dw = 1;
        if(dh < 1) dh = 1;
    }
    int left = (128 - dw) / 2, top = (64 - dh) / 2;

    static const uint8_t bayer[4][4] = {
        {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    int16_t err[2][130];
    memset(err, 0, sizeof(err));
    memset(app->screen, 0, sizeof(app->screen));

    for(int y = 0; y < dh; y++) {
        int16_t* cur = err[y & 1];
        int16_t* next = err[(y & 1) ^ 1];
        memset(next, 0, sizeof(err[0]));
        for(int x = 0; x < dw; x++) {
            int v;
            if(app->zoom) {
                int scale = im->w < 128 ? 2 : 1;
                int sx = app->pan_x + x / scale;
                int sy = app->pan_y + y / scale;
                if(sx >= im->w) sx = im->w - 1;
                if(sy >= im->h) sy = im->h - 1;
                v = im->pix[sy * im->w + sx];
            } else {
                /* average of the source box under this screen pixel */
                int x0 = x * im->w / dw, x1 = (x + 1) * im->w / dw;
                int y0 = y * im->h / dh, y1 = (y + 1) * im->h / dh;
                if(x1 <= x0) x1 = x0 + 1;
                if(y1 <= y0) y1 = y0 + 1;
                int sum = 0;
                for(int sy = y0; sy < y1; sy++)
                    for(int sx = x0; sx < x1; sx++)
                        sum += im->pix[sy * im->w + sx];
                v = sum / ((x1 - x0) * (y1 - y0));
            }
            v = (v - 128) * (10 + app->contrast) / 10 + 128 + app->bright * 16;
            if(v < 0) v = 0;
            if(v > 255) v = 255;

            bool white;
            if(app->dither == 0) { /* Floyd-Steinberg */
                int want = v + cur[x + 1] / 16;
                white = want >= 128;
                int e = want - (white ? 255 : 0);
                cur[x + 2] += (int16_t)(e * 7);
                next[x] += (int16_t)(e * 3);
                next[x + 1] += (int16_t)(e * 5);
                next[x + 2] += (int16_t)e;
            } else if(app->dither == 1) {
                white = v > bayer[y & 3][x & 3] * 16 + 8;
            } else {
                white = v >= 128;
            }
            if(!white) {
                int px = left + x, py = top + y;
                app->screen[py * 16 + px / 8] |= (uint8_t)(1 << (px & 7));
            }
        }
    }
}

static void clamp_pan(Viewer* app) {
    int view_w = app->image.w < 128 ? 64 : 128;
    int view_h = app->image.w < 128 ? 32 : 64;
    int max_x = app->image.w - view_w, max_y = app->image.h - view_h;
    if(app->pan_x > max_x) app->pan_x = max_x;
    if(app->pan_y > max_y) app->pan_y = max_y;
    if(app->pan_x < 0) app->pan_x = 0;
    if(app->pan_y < 0) app->pan_y = 0;
}

static void show_hint(Viewer* app, const char* text) {
    snprintf(app->hint, sizeof(app->hint), "%s", text);
    app->hint_until = furi_get_tick() + furi_ms_to_ticks(1200);
}

static void draw_cb(Canvas* canvas, void* ctx) {
    Viewer* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    if(app->state == StateLoading) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignCenter, "Decoding...");
        canvas_set_font(canvas, FontSecondary);
        if(app->tiles > 1) {
            char buf[32];
            snprintf(buf, sizeof(buf), "tile %d of %d", app->tile + 1, app->tiles);
            canvas_draw_str_aligned(canvas, 64, 39, AlignCenter, AlignCenter, buf);
        }
        canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignCenter, "Back: cancel");
    } else if(app->state == StateError) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignCenter, "Can't open");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 39, AlignCenter, AlignCenter, app->error);
        canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignCenter, "Press Back");
    } else {
        canvas_draw_xbm(canvas, 0, 0, 128, 64, app->screen);
        if(app->hint[0] && furi_get_tick() < app->hint_until) {
            canvas_set_font(canvas, FontSecondary);
            int w = canvas_string_width(canvas, app->hint) + 6;
            canvas_set_color(canvas, ColorWhite);
            canvas_draw_box(canvas, 0, 53, w, 11);
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_frame(canvas, 0, 53, w, 11);
            canvas_draw_str(canvas, 3, 62, app->hint);
        }
    }
    furi_mutex_release(app->mutex);
}

static void input_cb(InputEvent* input, void* ctx) {
    Viewer* app = ctx;
    furi_message_queue_put(app->queue, input, 0);
}

/* ---------- one picture: decode, then look at it ---------- */

static void load(Viewer* app, const char* path) {
    app->state = StateLoading;
    app->tile = 0;
    app->tiles = 0;
    app->cancel = false;
    view_port_update(app->view_port);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    app->file = storage_file_alloc(storage);
    const char* err = "Can't read file";
    if(storage_file_open(app->file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        Jp2Io io = {
            .read = io_read,
            .seek = io_seek,
            .progress = io_progress,
            .max_block = io_max_block,
            .ctx = app,
            .size = (uint32_t)storage_file_size(app->file),
        };
        size_t free_heap = memmgr_get_free_heap();
        size_t limit = free_heap > 8192 ? free_heap - 8192 : 0;
        Jp2Image image;
        err = jp2_decode(&io, 256, 128, limit, &image);
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->image = image;
        furi_mutex_release(app->mutex);
    }
    storage_file_close(app->file);
    storage_file_free(app->file);
    furi_record_close(RECORD_STORAGE);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(err) {
        app->error = err;
        app->state = StateError;
    } else {
        app->state = StateView;
        app->zoom = false;
        app->bright = 0;
        app->contrast = 0;
        render(app);
        char text[24];
        snprintf(
            text,
            sizeof(text),
            "%lux%lu",
            (unsigned long)app->image.full_w,
            (unsigned long)app->image.full_h);
        show_hint(app, text);
    }
    furi_mutex_release(app->mutex);
    view_port_update(app->view_port);
}

static void view_loop(Viewer* app) {
    InputEvent in;
    for(;;) {
        if(furi_message_queue_get(app->queue, &in, furi_ms_to_ticks(200)) != FuriStatusOk) {
            view_port_update(app->view_port); /* lets the hint disappear */
            continue;
        }
        if(in.key == InputKeyBack && in.type == InputTypeShort) return;
        if(app->state != StateView) continue;

        bool press = in.type == InputTypeShort;
        bool nav = press || in.type == InputTypeRepeat;
        char text[24];
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(in.key == InputKeyOk && press) {
            app->zoom = !app->zoom;
            app->pan_x = app->image.w / 2 - (app->image.w < 128 ? 32 : 64);
            app->pan_y = app->image.h / 2 - (app->image.w < 128 ? 16 : 32);
            clamp_pan(app);
            show_hint(app, app->zoom ? "Zoom" : "Fit");
            render(app);
        } else if(in.key == InputKeyOk && in.type == InputTypeLong) {
            app->dither = (app->dither + 1) % DITHER_COUNT;
            show_hint(app, dither_name[app->dither]);
            render(app);
        } else if(nav && in.key != InputKeyOk && in.key != InputKeyBack) {
            if(app->zoom) {
                if(in.key == InputKeyLeft) app->pan_x -= 16;
                if(in.key == InputKeyRight) app->pan_x += 16;
                if(in.key == InputKeyUp) app->pan_y -= 8;
                if(in.key == InputKeyDown) app->pan_y += 8;
                clamp_pan(app);
            } else {
                if(in.key == InputKeyUp && app->bright < 8) app->bright++;
                if(in.key == InputKeyDown && app->bright > -8) app->bright--;
                if(in.key == InputKeyRight && app->contrast < 10) app->contrast++;
                if(in.key == InputKeyLeft && app->contrast > -7) app->contrast--;
                if(in.key == InputKeyUp || in.key == InputKeyDown)
                    snprintf(text, sizeof(text), "Brightness %+d", app->bright);
                else
                    snprintf(text, sizeof(text), "Contrast %+d", app->contrast);
                show_hint(app, text);
            }
            render(app);
        }
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }
}

static void write_demo(void) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, EXT_PATH("apps_data"));
    storage_common_mkdir(storage, APP_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, DEMO_FILE, FSAM_WRITE, FSOM_CREATE_NEW)) {
        storage_file_write(file, demo_jp2, sizeof(demo_jp2));
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

int32_t jp2_viewer_app(void* p) {
    UNUSED(p);
    write_demo();

    Viewer* app = malloc(sizeof(Viewer));
    memset(app, 0, sizeof(Viewer));
    app->queue = furi_message_queue_alloc(8, sizeof(InputEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    FuriString* path = furi_string_alloc_set(DEMO_FILE);

    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    app->gui = furi_record_open(RECORD_GUI);

    for(;;) {
        DialogsFileBrowserOptions options;
        dialog_file_browser_set_basic_options(&options, ".jp2", NULL);
        options.base_path = EXT_PATH("");
        if(!dialog_file_browser_show(dialogs, path, path, &options)) break;

        app->view_port = view_port_alloc();
        view_port_draw_callback_set(app->view_port, draw_cb, app);
        view_port_input_callback_set(app->view_port, input_cb, app);
        gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
        furi_message_queue_reset(app->queue);

        load(app, furi_string_get_cstr(path));
        if(!app->cancel) view_loop(app);

        gui_remove_view_port(app->gui, app->view_port);
        view_port_free(app->view_port);
        free(app->image.pix);
        app->image.pix = NULL;
    }

    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_DIALOGS);
    furi_string_free(path);
    furi_mutex_free(app->mutex);
    furi_message_queue_free(app->queue);
    free(app);
    return 0;
}
