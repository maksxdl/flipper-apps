#include <furi.h>
#include <gui/gui.h>
#include <input/input.h>
#include <stdio.h>

// Тестова програма: лічильник. Вгору/вниз змінюють число, OK скидає, Back виходить.

static volatile int counter = 0;

static void draw_cb(Canvas* canvas, void* ctx) {
    UNUSED(ctx);
    char buf[32];
    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 10, AlignCenter, AlignCenter, "Hello, Maksym!");
    canvas_set_font(canvas, FontBigNumbers);
    snprintf(buf, sizeof(buf), "%d", counter);
    canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignBottom, "up/down  OK=0  back=exit");
}

static void input_cb(InputEvent* event, void* ctx) {
    FuriMessageQueue* queue = ctx;
    furi_message_queue_put(queue, event, FuriWaitForever);
}

int32_t hello_claude_app(void* p) {
    UNUSED(p);
    FuriMessageQueue* queue = furi_message_queue_alloc(8, sizeof(InputEvent));
    ViewPort* vp = view_port_alloc();
    view_port_draw_callback_set(vp, draw_cb, NULL);
    view_port_input_callback_set(vp, input_cb, queue);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, vp, GuiLayerFullscreen);

    InputEvent ev;
    bool running = true;
    while(running && furi_message_queue_get(queue, &ev, FuriWaitForever) == FuriStatusOk) {
        if(ev.type != InputTypeShort && ev.type != InputTypeRepeat) continue;
        switch(ev.key) {
        case InputKeyUp:
            counter++;
            break;
        case InputKeyDown:
            counter--;
            break;
        case InputKeyOk:
            counter = 0;
            break;
        case InputKeyBack:
            running = false;
            break;
        default:
            break;
        }
        view_port_update(vp);
    }

    gui_remove_view_port(gui, vp);
    view_port_free(vp);
    furi_message_queue_free(queue);
    furi_record_close(RECORD_GUI);
    return 0;
}
