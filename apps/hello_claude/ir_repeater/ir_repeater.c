// IR Repeater для Flipper Zero
// Обираєш .ir файл, сигнал у ньому, режим (кількість натискань або час)
// і паузу між натисканнями. Кожне натискання відправляється як окремий
// повний кадр, без повторних кодів "утримання" (NEC repeat тощо).

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/elements.h>
#include <gui/modules/submenu.h>
#include <gui/modules/variable_item_list.h>
#include <dialogs/dialogs.h>
#include <storage/storage.h>
#include <flipper_format/flipper_format.h>
#include <notification/notification_messages.h>
#include <infrared.h>
#include <infrared_transmit.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define TAG "IrRepeater"

#define IR_DIR EXT_PATH("infrared")
#define MAX_RAW_TIMINGS 2048
#define ENCODE_BUF_SIZE 1024

typedef enum {
    ViewSubmenu,
    ViewSettings,
    ViewRun,
} AppView;

typedef enum {
    ModeCount = 0,
    ModeTime = 1,
} RepeatMode;

enum {
    SettingMode = 0,
    SettingCount,
    SettingSeconds,
    SettingInterval,
    SettingStart,
};

// Значення, з яких можна вибирати в налаштуваннях
static const uint32_t count_values[] = {1,  2,  3,  4,  5,  6,   7,   8,   9,   10,  12,  15,
                                        20, 25, 30, 40, 50, 75,  100, 150, 200, 300, 500, 1000};
static const uint32_t seconds_values[] =
    {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600, 900, 1800};
static const uint32_t interval_values[] =
    {50, 100, 150, 200, 250, 300, 400, 500, 750, 1000, 1500, 2000, 3000, 5000, 10000};

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

#define DEFAULT_COUNT_IDX    9 // 10 натискань
#define DEFAULT_SECONDS_IDX  9 // 10 секунд
#define DEFAULT_INTERVAL_IDX 5 // 300 мс

static const char* const mode_names[] = {"Count", "Time"};

typedef struct {
    char name[32];
    bool is_raw;
    InfraredMessage message;
    uint32_t* timings;
    size_t timings_count;
    uint32_t frequency;
    float duty_cycle;
} IrSignal;

typedef struct {
    char name[32];
    uint8_t mode;
    uint32_t sent;
    uint32_t total_count;
    uint32_t elapsed_ms;
    uint32_t total_ms;
    bool running;
    bool error;
} RunModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    Submenu* submenu;
    VariableItemList* settings;
    View* run_view;
    DialogsApp* dialogs;
    Storage* storage;
    NotificationApp* notifications;

    FuriString* file_path;
    IrSignal* signals;
    size_t signal_count;
    size_t selected;

    uint8_t mode;
    uint8_t count_idx;
    uint8_t seconds_idx;
    uint8_t interval_idx;

    FuriThread* thread;
    volatile bool stop;

    // Енкодер живе весь час роботи застосунку, щоб у RC5/RC6
    // toggle-біт перемикався між натисканнями. Так приймач бачить
    // нове натискання, а не утримання кнопки.
    InfraredEncoderHandler* encoder;
    uint32_t* encode_buf;
} App;

// ---------- Час ----------

static uint32_t now_ms(void) {
    return (uint32_t)((uint64_t)furi_get_tick() * 1000ULL / furi_kernel_get_tick_frequency());
}

// ---------- Завантаження сигналів ----------

static void free_signals(App* app) {
    if(app->signals) {
        for(size_t i = 0; i < app->signal_count; i++) {
            if(app->signals[i].timings) free(app->signals[i].timings);
        }
        free(app->signals);
    }
    app->signals = NULL;
    app->signal_count = 0;
}

static void push_signal(App* app, const IrSignal* sig, size_t* capacity) {
    if(app->signal_count >= *capacity) {
        *capacity *= 2;
        app->signals = realloc(app->signals, sizeof(IrSignal) * (*capacity));
    }
    app->signals[app->signal_count++] = *sig;
}

static bool load_signals(App* app) {
    free_signals(app);

    size_t capacity = 16;
    app->signals = malloc(sizeof(IrSignal) * capacity);

    FlipperFormat* ff = flipper_format_file_alloc(app->storage);
    FuriString* tmp = furi_string_alloc();
    FuriString* type = furi_string_alloc();
    uint32_t version = 0;

    do {
        if(!flipper_format_file_open_existing(ff, furi_string_get_cstr(app->file_path))) break;
        if(!flipper_format_read_header(ff, tmp, &version)) break;
        // Підходять і власні пульти, і універсальні бібліотеки
        if(furi_string_cmp_str(tmp, "IR signals file") != 0 &&
           furi_string_cmp_str(tmp, "IR library file") != 0)
            break;

        while(flipper_format_read_string(ff, "name", tmp)) {
            IrSignal sig;
            memset(&sig, 0, sizeof(sig));
            snprintf(sig.name, sizeof(sig.name), "%s", furi_string_get_cstr(tmp));

            if(!flipper_format_read_string(ff, "type", type)) break;

            if(furi_string_cmp_str(type, "parsed") == 0) {
                if(!flipper_format_read_string(ff, "protocol", tmp)) continue;
                InfraredProtocol proto = infrared_get_protocol_by_name(furi_string_get_cstr(tmp));
                if(!infrared_is_protocol_valid(proto)) continue;

                uint32_t address = 0;
                uint32_t command = 0;
                if(!flipper_format_read_hex(ff, "address", (uint8_t*)&address, 4)) continue;
                if(!flipper_format_read_hex(ff, "command", (uint8_t*)&command, 4)) continue;

                sig.is_raw = false;
                sig.message.protocol = proto;
                sig.message.address = address;
                sig.message.command = command;
                sig.message.repeat = false;
                push_signal(app, &sig, &capacity);

            } else if(furi_string_cmp_str(type, "raw") == 0) {
                uint32_t frequency = 0;
                float duty = 0.33f;
                uint32_t count = 0;
                if(!flipper_format_read_uint32(ff, "frequency", &frequency, 1)) continue;
                if(!flipper_format_read_float(ff, "duty_cycle", &duty, 1)) continue;
                if(!flipper_format_get_value_count(ff, "data", &count)) continue;
                if(count == 0 || count > MAX_RAW_TIMINGS) continue;

                uint32_t* timings = malloc(sizeof(uint32_t) * count);
                if(!flipper_format_read_uint32(ff, "data", timings, count)) {
                    free(timings);
                    continue;
                }

                sig.is_raw = true;
                sig.timings = timings;
                sig.timings_count = count;
                sig.frequency = frequency;
                sig.duty_cycle = duty;
                push_signal(app, &sig, &capacity);
            }
        }
    } while(false);

    furi_string_free(type);
    furi_string_free(tmp);
    flipper_format_free(ff);

    return app->signal_count > 0;
}

// ---------- Відправка ----------

// Кодує одне повідомлення (без повторних кадрів) у масив тривалостей.
static size_t encode_message(App* app, const InfraredMessage* msg, bool* start_from_mark) {
    infrared_reset_encoder(app->encoder, msg);

    size_t n = 0;
    bool last_level = false;
    InfraredStatus status;

    do {
        uint32_t duration = 0;
        bool level = false;
        status = infrared_encode(app->encoder, &duration, &level);
        if(status == InfraredStatusError) return 0;

        if(n == 0) {
            *start_from_mark = level;
            app->encode_buf[n++] = duration;
            last_level = level;
        } else if(level == last_level) {
            app->encode_buf[n - 1] += duration;
        } else {
            if(n >= ENCODE_BUF_SIZE) return 0;
            app->encode_buf[n++] = duration;
            last_level = level;
        }
    } while(status != InfraredStatusDone);

    return n;
}

static bool send_once(App* app, const IrSignal* sig) {
    if(sig->is_raw) {
        infrared_send_raw_ext(
            sig->timings, sig->timings_count, true, sig->frequency, sig->duty_cycle);
        return true;
    }

    InfraredMessage msg = sig->message;
    msg.repeat = false;

    bool start_from_mark = true;
    size_t n = encode_message(app, &msg, &start_from_mark);
    if(n == 0) return false;

    infrared_send_raw_ext(
        app->encode_buf,
        n,
        start_from_mark,
        infrared_get_protocol_frequency(msg.protocol),
        infrared_get_protocol_duty_cycle(msg.protocol));
    return true;
}

static int32_t send_thread(void* context) {
    App* app = context;
    const IrSignal* sig = &app->signals[app->selected];

    const bool by_time = (app->mode == ModeTime);
    const uint32_t count = count_values[app->count_idx];
    const uint32_t limit_ms = seconds_values[app->seconds_idx] * 1000;
    const uint32_t interval = interval_values[app->interval_idx];

    const uint32_t start = now_ms();
    uint32_t sent = 0;
    bool error = false;

    while(!app->stop) {
        if(by_time && (now_ms() - start) >= limit_ms) break;

        if(!send_once(app, sig)) {
            error = true;
            break;
        }
        sent++;
        notification_message(app->notifications, &sequence_blink_magenta_10);

        with_view_model(
            app->run_view,
            RunModel * model,
            {
                model->sent = sent;
                model->elapsed_ms = now_ms() - start;
            },
            true);

        if(!by_time && sent >= count) break;

        // Пауза між натисканнями. Саме вона робить з потоку
        // окремі натискання замість утримання кнопки.
        const uint32_t pause_start = now_ms();
        while(!app->stop && (now_ms() - pause_start) < interval) {
            if(by_time && (now_ms() - start) >= limit_ms) break;
            furi_delay_ms(10);
        }

        if(by_time) {
            with_view_model(
                app->run_view,
                RunModel * model,
                { model->elapsed_ms = now_ms() - start; },
                true);
        }
    }

    with_view_model(
        app->run_view,
        RunModel * model,
        {
            model->sent = sent;
            model->elapsed_ms = now_ms() - start;
            if(by_time && model->elapsed_ms > model->total_ms) model->elapsed_ms = model->total_ms;
            model->running = false;
            model->error = error;
        },
        true);

    return 0;
}

static void stop_sending(App* app) {
    if(app->thread) {
        app->stop = true;
        furi_thread_join(app->thread);
        furi_thread_free(app->thread);
        app->thread = NULL;
    }
}

static void start_sending(App* app) {
    stop_sending(app);
    app->stop = false;

    with_view_model(
        app->run_view,
        RunModel * model,
        {
            snprintf(
                model->name, sizeof(model->name), "%s", app->signals[app->selected].name);
            model->mode = app->mode;
            model->sent = 0;
            model->total_count = count_values[app->count_idx];
            model->elapsed_ms = 0;
            model->total_ms = seconds_values[app->seconds_idx] * 1000;
            model->running = true;
            model->error = false;
        },
        true);

    view_dispatcher_switch_to_view(app->view_dispatcher, ViewRun);

    app->thread = furi_thread_alloc_ex("IrRepeatTx", 2048, send_thread, app);
    furi_thread_start(app->thread);
}

// ---------- Екран роботи ----------

static void run_draw_callback(Canvas* canvas, void* model_ptr) {
    RunModel* model = model_ptr;
    char buf[40];
    float progress = 0.0f;

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, model->name);

    canvas_set_font(canvas, FontSecondary);
    if(model->mode == ModeCount) {
        snprintf(buf, sizeof(buf), "Presses: %lu / %lu", model->sent, model->total_count);
        if(model->total_count) progress = (float)model->sent / (float)model->total_count;
    } else {
        snprintf(
            buf,
            sizeof(buf),
            "Time %lu/%lus  Sent %lu",
            model->elapsed_ms / 1000,
            model->total_ms / 1000,
            model->sent);
        if(model->total_ms) progress = (float)model->elapsed_ms / (float)model->total_ms;
    }
    if(progress > 1.0f) progress = 1.0f;

    canvas_draw_str_aligned(canvas, 64, 16, AlignCenter, AlignTop, buf);
    elements_progress_bar(canvas, 4, 28, 120, progress);

    const char* status = model->error ? "Send error" : (model->running ? "Sending..." : "Done");
    canvas_draw_str_aligned(canvas, 64, 43, AlignCenter, AlignTop, status);
    canvas_draw_str_aligned(
        canvas, 64, 54, AlignCenter, AlignTop, model->running ? "Back: stop" : "Back: return");
}

static bool run_input_callback(InputEvent* event, void* context) {
    App* app = context;
    if(event->key == InputKeyBack) {
        if(event->type == InputTypeShort) {
            stop_sending(app);
            view_dispatcher_switch_to_view(app->view_dispatcher, ViewSettings);
        }
        return true;
    }
    return false;
}

// ---------- Налаштування ----------

static void set_number_text(VariableItem* item, uint32_t value, const char* suffix) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%lu%s", value, suffix);
    variable_item_set_current_value_text(item, buf);
}

static void mode_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->mode = variable_item_get_current_value_index(item);
    variable_item_set_current_value_text(item, mode_names[app->mode]);
}

static void count_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->count_idx = variable_item_get_current_value_index(item);
    set_number_text(item, count_values[app->count_idx], "");
}

static void seconds_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->seconds_idx = variable_item_get_current_value_index(item);
    set_number_text(item, seconds_values[app->seconds_idx], " s");
}

static void interval_changed(VariableItem* item) {
    App* app = variable_item_get_context(item);
    app->interval_idx = variable_item_get_current_value_index(item);
    set_number_text(item, interval_values[app->interval_idx], " ms");
}

static void settings_enter_callback(void* context, uint32_t index) {
    App* app = context;
    if(index == SettingStart) start_sending(app);
}

static void build_settings(App* app) {
    VariableItemList* list = app->settings;
    VariableItem* item;

    item = variable_item_list_add(list, "Mode", COUNT_OF(mode_names), mode_changed, app);
    variable_item_set_current_value_index(item, app->mode);
    variable_item_set_current_value_text(item, mode_names[app->mode]);

    item = variable_item_list_add(list, "Presses", COUNT_OF(count_values), count_changed, app);
    variable_item_set_current_value_index(item, app->count_idx);
    set_number_text(item, count_values[app->count_idx], "");

    item = variable_item_list_add(list, "Seconds", COUNT_OF(seconds_values), seconds_changed, app);
    variable_item_set_current_value_index(item, app->seconds_idx);
    set_number_text(item, seconds_values[app->seconds_idx], " s");

    item =
        variable_item_list_add(list, "Pause", COUNT_OF(interval_values), interval_changed, app);
    variable_item_set_current_value_index(item, app->interval_idx);
    set_number_text(item, interval_values[app->interval_idx], " ms");

    variable_item_list_add(list, ">> START <<", 0, NULL, NULL);
    variable_item_list_set_enter_callback(list, settings_enter_callback, app);
}

static uint32_t settings_previous_callback(void* context) {
    UNUSED(context);
    return ViewSubmenu;
}

// ---------- Список сигналів ----------

static void submenu_callback(void* context, uint32_t index) {
    App* app = context;
    app->selected = index;
    variable_item_list_set_selected_item(app->settings, SettingStart);
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewSettings);
}

static void fill_submenu(App* app) {
    submenu_reset(app->submenu);

    FuriString* file_name = furi_string_alloc();
    path_extract_filename(app->file_path, file_name, true);
    submenu_set_header(app->submenu, furi_string_get_cstr(file_name));
    furi_string_free(file_name);

    for(size_t i = 0; i < app->signal_count; i++) {
        submenu_add_item(app->submenu, app->signals[i].name, i, submenu_callback, app);
    }
}

// Back на списку сигналів закриває диспетчер і повертає до вибору файлу
static bool navigation_callback(void* context) {
    UNUSED(context);
    return false;
}

// ---------- Створення / звільнення ----------

static App* app_alloc(void) {
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));

    app->mode = ModeCount;
    app->count_idx = DEFAULT_COUNT_IDX;
    app->seconds_idx = DEFAULT_SECONDS_IDX;
    app->interval_idx = DEFAULT_INTERVAL_IDX;

    app->gui = furi_record_open(RECORD_GUI);
    app->dialogs = furi_record_open(RECORD_DIALOGS);
    app->storage = furi_record_open(RECORD_STORAGE);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);

    app->file_path = furi_string_alloc_set(IR_DIR);
    app->encoder = infrared_alloc_encoder();
    app->encode_buf = malloc(sizeof(uint32_t) * ENCODE_BUF_SIZE);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_navigation_event_callback(app->view_dispatcher, navigation_callback);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->submenu = submenu_alloc();
    view_dispatcher_add_view(app->view_dispatcher, ViewSubmenu, submenu_get_view(app->submenu));

    app->settings = variable_item_list_alloc();
    build_settings(app);
    View* settings_view = variable_item_list_get_view(app->settings);
    view_set_previous_callback(settings_view, settings_previous_callback);
    view_dispatcher_add_view(app->view_dispatcher, ViewSettings, settings_view);

    app->run_view = view_alloc();
    view_set_context(app->run_view, app);
    view_allocate_model(app->run_view, ViewModelTypeLocking, sizeof(RunModel));
    view_set_draw_callback(app->run_view, run_draw_callback);
    view_set_input_callback(app->run_view, run_input_callback);
    view_dispatcher_add_view(app->view_dispatcher, ViewRun, app->run_view);

    return app;
}

static void app_free(App* app) {
    stop_sending(app);

    view_dispatcher_remove_view(app->view_dispatcher, ViewSubmenu);
    view_dispatcher_remove_view(app->view_dispatcher, ViewSettings);
    view_dispatcher_remove_view(app->view_dispatcher, ViewRun);

    submenu_free(app->submenu);
    variable_item_list_free(app->settings);
    view_free(app->run_view);
    view_dispatcher_free(app->view_dispatcher);

    free_signals(app);
    infrared_free_encoder(app->encoder);
    free(app->encode_buf);
    furi_string_free(app->file_path);

    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_DIALOGS);
    furi_record_close(RECORD_GUI);

    free(app);
}

static void show_message(App* app, const char* text) {
    DialogMessage* msg = dialog_message_alloc();
    dialog_message_set_text(msg, text, 64, 28, AlignCenter, AlignCenter);
    dialog_message_set_buttons(msg, NULL, "OK", NULL);
    dialog_message_show(app->dialogs, msg);
    dialog_message_free(msg);
}

int32_t ir_repeater_app(void* p) {
    UNUSED(p);
    App* app = app_alloc();

    while(true) {
        DialogsFileBrowserOptions options;
        dialog_file_browser_set_basic_options(&options, ".ir", NULL);
        options.base_path = IR_DIR;

        if(!dialog_file_browser_show(app->dialogs, app->file_path, app->file_path, &options)) {
            break; // Back у файловому браузері: вихід
        }

        if(!load_signals(app)) {
            show_message(app, "No usable signals\nin this file");
            continue;
        }

        fill_submenu(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewSubmenu);
        view_dispatcher_run(app->view_dispatcher);
    }

    app_free(app);
    return 0;
}
