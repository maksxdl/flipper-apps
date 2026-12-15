// Terminal: a small Linux-like shell for the Flipper Zero.
// Screen keyboard, history, tab completion, files, GPIO/ADC/PWM/I2C/UART,
// IR, Sub-GHz RSSI, LED/vibro/speaker, scripts and `watch`.

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <input/input.h>
#include <storage/storage.h>
#include <notification/notification_messages.h>
#include <power/power_service/power.h>
#include <expansion/expansion.h>
#include <infrared.h>
#include <infrared_transmit.h>
#include <furi_hal_infrared.h>
#include <furi_hal_spi.h>
#include <furi_hal_rfid.h>
#include <furi_hal_bt.h>
#include <one_wire/one_wire_host.h>
#include <lib/subghz/devices/cc1101_configs.h>
#include <toolbox/version.h>

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "fonts.h"

#define LINES_MAX    200
#define COLS_MAX     32
#define IN_MAX       120
#define HIST_MAX     20
#define ARGV_MAX     16
#define PATH_LEN     256
#define SH_DEPTH_MAX 4

#define DATA_DIR     EXT_PATH("apps_data/terminal")
#define HISTORY_FILE DATA_DIR "/history.txt"
#define PROFILE_FILE DATA_DIR "/profile.sh"

typedef enum {
    ModeTerm,
    ModeKbd,
    ModeMenu,
} Mode;

typedef enum {
    ActNone,
    ActExec,
    ActExit,
} Action;

typedef struct {
    FuriMutex* mutex;
    FuriMessageQueue* queue;
    ViewPort* vp;
    Gui* gui;
    Storage* storage;

    // scrollback ring
    char lines[LINES_MAX][COLS_MAX + 1];
    uint16_t head;
    uint16_t count;
    int scroll;

    Mode mode;
    char input[IN_MAX + 1];
    size_t in_len;
    uint8_t krow, kcol, klayer;

    char hist[HIST_MAX][IN_MAX + 1];
    int hist_count;
    int hist_pos;

    int menu_idx;

    char cwd[PATH_LEN];
    char exec_buf[IN_MAX + 1];
    bool big_font;

    bool busy; // a command is running
    bool abort; // user asked to stop it
    bool interactive; // running command accepts typed lines (uart)
    bool pending; // a typed line is waiting in pending_buf
    char pending_buf[IN_MAX + 1];

    bool running;
    uint32_t back_tick;
    const char* status;
    uint32_t status_until;

    File* redirect;
    int sh_depth;
    bool gpio_user_mode[32];
    bool rfid_on;
} Term;

static Term* T;

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

static int term_cols(void) {
    return T->big_font ? 25 : 32;
}

static int term_lh(void) {
    return T->big_font ? 8 : 6;
}

static const char* line_get(int n) {
    return T->lines[(T->head + LINES_MAX - T->count + n) % LINES_MAX];
}

static void term_putline(const char* s, size_t len) {
    char* dst = T->lines[T->head];
    size_t i = 0;
    for(; i < len && i < COLS_MAX; i++) {
        char c = s[i];
        if(c == '\t') c = ' ';
        dst[i] = (c >= 32 && c < 127) ? c : '.';
    }
    dst[i] = 0;
    T->head = (T->head + 1) % LINES_MAX;
    if(T->count < LINES_MAX) T->count++;
}

static void term_update(void) {
    if(T->vp) view_port_update(T->vp);
}

// Print text; every call ends with a newline. Long lines are wrapped.
static void term_write(const char* text) {
    furi_mutex_acquire(T->mutex, FuriWaitForever);
    if(T->redirect) {
        storage_file_write(T->redirect, text, strlen(text));
        storage_file_write(T->redirect, "\n", 1);
    }
    int cols = term_cols();
    const char* p = text;
    while(true) {
        const char* nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if(len && p[len - 1] == '\r') len--;
        if(len == 0) term_putline("", 0);
        while(len > 0) {
            size_t chunk = len > (size_t)cols ? (size_t)cols : len;
            term_putline(p, chunk);
            p += chunk;
            len -= chunk;
        }
        if(!nl) break;
        p = nl + 1;
    }
    T->scroll = 0;
    furi_mutex_release(T->mutex);
    term_update();
}

static void term_printf(const char* fmt, ...) {
    FuriString* s = furi_string_alloc();
    va_list args;
    va_start(args, fmt);
    furi_string_vprintf(s, fmt, args);
    va_end(args);
    term_write(furi_string_get_cstr(s));
    furi_string_free(s);
}

static void term_clear(void) {
    furi_mutex_acquire(T->mutex, FuriWaitForever);
    T->count = 0;
    T->head = 0;
    T->scroll = 0;
    furi_mutex_release(T->mutex);
    term_update();
}

static void term_status(const char* msg, uint32_t ms) {
    T->status = msg;
    T->status_until = furi_get_tick() + ms;
}

/* ------------------------------------------------------------------ */
/* Keyboard                                                            */
/* ------------------------------------------------------------------ */

// QWERTY layout. Rows have different lengths, so navigation clamps the
// column to the current row. Row 4 (KB_SPECIAL_ROW) holds the control keys.
#define KB_ROWS        4
#define KB_SPECIAL_ROW KB_ROWS
#define KB_KEY_W       12
#define KB_RH          7
#define KB_Y0          29
#define KB_H           KB_RH

static const char* const KB[3][KB_ROWS] = {
    {"1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"},
    {"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"},
    {"~!@#$%^&*(", ")-_=+[]{};", ":'\",.<>/?\\", "|`"},
};

static int kb_row_len(int r) {
    return (int)strlen(KB[0][r]);
}

// x of the first key in a row so the row is centred on the 128px screen.
static int kb_row_x0(int r) {
    return (128 - kb_row_len(r) * KB_KEY_W) / 2;
}

typedef enum {
    SkShift,
    SkSym,
    SkSpace,
    SkTab,
    SkDel,
    SkEnter,
    SkCount,
} SpecialKey;

static const uint8_t SK_W[SkCount] = {2, 2, 3, 2, 2, 2};

static int sk_start(int idx) {
    int c = 0;
    for(int i = 0; i < idx; i++)
        c += SK_W[i];
    return c;
}

static int sk_at(int col) {
    int c = 0;
    for(int i = 0; i < SkCount; i++) {
        c += SK_W[i];
        if(col < c) return i;
    }
    return SkCount - 1;
}

static const char* sk_label(int idx) {
    switch(idx) {
    case SkShift:
        return T->klayer == 1 ? "abc" : "ABC";
    case SkSym:
        return T->klayer == 2 ? "abc" : "#+=";
    case SkSpace:
        return "space";
    case SkTab:
        return "tab";
    case SkDel:
        return "del";
    default:
        return "ent";
    }
}

static void input_add(char c) {
    if(T->in_len < IN_MAX) {
        T->input[T->in_len++] = c;
        T->input[T->in_len] = 0;
    }
}

static void input_set(const char* s) {
    strlcpy(T->input, s, sizeof(T->input));
    T->in_len = strlen(T->input);
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

static void draw_prompt_line(Canvas* canvas, int y_top, bool cursor) {
    int cols = term_cols();
    int cw = T->big_font ? 5 : 4;
    int base = y_top + (T->big_font ? 6 : 5);
    const char* name = strrchr(T->cwd, '/');
    name = (name && name[1]) ? name + 1 : T->cwd;
    char full[PATH_LEN + IN_MAX + 4];
    snprintf(full, sizeof(full), "%s$ %s", name, T->input);
    size_t len = strlen(full);
    size_t room = cols - 1;
    const char* shown = len > room ? full + (len - room) : full;
    canvas_draw_str(canvas, 0, base, shown);
    if(cursor) {
        int x = strlen(shown) * cw;
        canvas_draw_box(canvas, x, y_top, cw - 1, T->big_font ? 7 : 6);
    }
}

static void draw_status_bar(Canvas* canvas, int y_top, const char* text) {
    int lh = term_lh();
    canvas_draw_box(canvas, 0, y_top, 128, lh);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_str(canvas, 1, y_top + (T->big_font ? 6 : 5), text);
    canvas_set_color(canvas, ColorBlack);
}

// Draws up to `rows` lines of scrollback, top-aligned. Returns rows used.
static int draw_output(Canvas* canvas, int rows) {
    int lh = term_lh();
    int base = T->big_font ? 6 : 5;
    int last = (int)T->count - 1 - T->scroll;
    int first = last - rows + 1;
    if(first < 0) first = 0;
    int used = 0;
    for(int n = first; n <= last; n++, used++)
        canvas_draw_str(canvas, 0, used * lh + base, line_get(n));
    if(T->scroll > 0 && T->count > rows) {
        int h = rows * lh;
        int bar = h * rows / T->count;
        if(bar < 3) bar = 3;
        int maxs = T->count - rows;
        int pos = (h - bar) * (maxs - T->scroll) / maxs;
        canvas_draw_box(canvas, 126, pos, 2, bar);
    }
    return used;
}

static void draw_keyboard(Canvas* canvas) {
    canvas_set_custom_u8g2_font(canvas, term_u8g2_font_4x6_tr);
    canvas_draw_line(canvas, 0, KB_Y0 - 1, 127, KB_Y0 - 1);
    for(int r = 0; r < KB_ROWS; r++) {
        int len = kb_row_len(r);
        int x0 = kb_row_x0(r);
        int y = KB_Y0 + r * KB_RH;
        for(int c = 0; c < len; c++) {
            int x = x0 + c * KB_KEY_W;
            bool sel = (T->krow == r && T->kcol == c);
            char s[2] = {KB[T->klayer][r][c], 0};
            if(sel) {
                canvas_draw_box(canvas, x, y, KB_KEY_W, KB_RH);
                canvas_set_color(canvas, ColorWhite);
            }
            canvas_draw_str(canvas, x + (KB_KEY_W - 4) / 2, y + 6, s);
            canvas_set_color(canvas, ColorBlack);
        }
    }
    // special-key row spans the whole width
    int total = 0;
    for(int i = 0; i < SkCount; i++)
        total += SK_W[i];
    int unit = 128 / total;
    int y = KB_Y0 + KB_ROWS * KB_RH;
    int h = 64 - y;
    int sel_key = T->krow == KB_SPECIAL_ROW ? sk_at(T->kcol) : -1;
    for(int i = 0; i < SkCount; i++) {
        int x = sk_start(i) * unit;
        int w = SK_W[i] * unit;
        if(i == SkCount - 1) w = 128 - x;
        const char* lbl = sk_label(i);
        int tx = x + (w - (int)strlen(lbl) * 4) / 2;
        if(i == sel_key) {
            canvas_draw_box(canvas, x, y, w, h);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_draw_frame(canvas, x, y, w, h);
        }
        canvas_draw_str(canvas, tx, y + 6, lbl);
        canvas_set_color(canvas, ColorBlack);
    }
}

typedef struct {
    const char* cmd;
    bool run; // run at once, or put into the input line for editing
} MenuItem;

static const MenuItem MENU[] = {
    {"help", true},
    {"ls -l", true},
    {"cd ", false},
    {"cat ", false},
    {"df", true},
    {"info", true},
    {"bat", true},
    {"free", true},
    {"ps", true},
    {"date", true},
    {"uptime", true},
    {"gpio", true},
    {"gpio mode PA7 out", false},
    {"gpio set PA7 1", false},
    {"gpio read PA7", false},
    {"adc PA7", false},
    {"pwm PA7 1000 50", false},
    {"pwm stop PA7", false},
    {"5v on", true},
    {"5v off", true},
    {"i2c scan", true},
    {"i2c read 0x3c 0x00 4", false},
    {"uart 115200", false},
    {"uart hex 115200", false},
    {"uart tx 115200 hello", false},
    {"ir list", true},
    {"ir NEC 0x04 0x08", false},
    {"irrx", true},
    {"rssi 433.92", false},
    {"rfid detect", true},
    {"rfid on", true},
    {"rfid off", true},
    {"spi subghz 0xB1 0x00", false},
    {"cc1101 0x31", false},
    {"nfcreg 0x3f", false},
    {"charger 0x00", false},
    {"gauge 0x08", false},
    {"bt", true},
    {"backlight 255", false},
    {"led 0 0 255", false},
    {"led off", true},
    {"vibro 200", false},
    {"beep 1000 200", false},
    {"watch 1000 bat", false},
    {"calc 0xff*2", false},
    {"echo hi > /ext/hi.txt", false},
    {"sh " PROFILE_FILE, false},
    {"history", true},
    {"font big", true},
    {"font small", true},
    {"clear", true},
    {"exit", true},
};
#define MENU_COUNT (int)(sizeof(MENU) / sizeof(MENU[0]))

static void draw_menu(Canvas* canvas) {
    canvas_set_custom_u8g2_font(canvas, term_u8g2_font_5x7_tr);
    canvas_draw_box(canvas, 0, 0, 128, 9);
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_str(canvas, 2, 7, "Commands  OK=run >=edit");
    canvas_set_color(canvas, ColorBlack);
    const int rows = 6;
    int top = T->menu_idx - rows / 2;
    if(top > MENU_COUNT - rows) top = MENU_COUNT - rows;
    if(top < 0) top = 0;
    for(int i = 0; i < rows && top + i < MENU_COUNT; i++) {
        int idx = top + i;
        int y = 10 + i * 9;
        if(idx == T->menu_idx) {
            canvas_draw_box(canvas, 0, y, 124, 9);
            canvas_set_color(canvas, ColorWhite);
        }
        char buf[30];
        snprintf(buf, sizeof(buf), "%s%s", MENU[idx].cmd, MENU[idx].run ? "" : "..");
        canvas_draw_str(canvas, 2, y + 7, buf);
        canvas_set_color(canvas, ColorBlack);
    }
    int h = 54 * rows / MENU_COUNT;
    int pos = 10 + (54 - h) * T->menu_idx / (MENU_COUNT - 1);
    canvas_draw_box(canvas, 126, pos, 2, h);
}

static void draw_cb(Canvas* canvas, void* ctx) {
    UNUSED(ctx);
    furi_mutex_acquire(T->mutex, FuriWaitForever);
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    if(T->mode == ModeMenu) {
        draw_menu(canvas);
        furi_mutex_release(T->mutex);
        return;
    }

    canvas_set_custom_u8g2_font(
        canvas, T->big_font ? term_u8g2_font_5x7_tr : term_u8g2_font_4x6_tr);
    int lh = term_lh();
    bool show_status = T->status && furi_get_tick() < T->status_until;

    if(T->mode == ModeKbd) {
        int top_rows = (KB_Y0 - 1) / lh;
        int used = draw_output(canvas, top_rows - 1);
        draw_prompt_line(canvas, used * lh, true);
        draw_keyboard(canvas);
    } else {
        int rows = 64 / lh;
        int used = draw_output(canvas, rows - 1);
        int y = used * lh;
        if(show_status) {
            draw_status_bar(canvas, y, T->status);
        } else if(T->busy) {
            draw_status_bar(
                canvas, y, T->interactive ? "running: OK=type Back=stop" : "running... Back=stop");
        } else {
            draw_prompt_line(canvas, y, true);
        }
    }
    furi_mutex_release(T->mutex);
}

static void input_cb(InputEvent* event, void* ctx) {
    FuriMessageQueue* queue = ctx;
    furi_message_queue_put(queue, event, FuriWaitForever);
}

/* ------------------------------------------------------------------ */
/* History                                                             */
/* ------------------------------------------------------------------ */

static void hist_add(const char* line) {
    if(!line[0]) return;
    if(T->hist_count && strcmp(T->hist[T->hist_count - 1], line) == 0) {
        T->hist_pos = T->hist_count;
        return;
    }
    if(T->hist_count == HIST_MAX) {
        memmove(T->hist[0], T->hist[1], sizeof(T->hist[0]) * (HIST_MAX - 1));
        T->hist_count--;
    }
    strlcpy(T->hist[T->hist_count++], line, IN_MAX + 1);
    T->hist_pos = T->hist_count;
}

static void hist_prev(void) {
    if(T->hist_pos > 0) {
        T->hist_pos--;
        input_set(T->hist[T->hist_pos]);
    }
}

static void hist_next(void) {
    if(T->hist_pos < T->hist_count - 1) {
        T->hist_pos++;
        input_set(T->hist[T->hist_pos]);
    } else {
        T->hist_pos = T->hist_count;
        input_set("");
    }
}

static void hist_load(void) {
    File* f = storage_file_alloc(T->storage);
    if(storage_file_open(f, HISTORY_FILE, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char line[IN_MAX + 1];
        size_t n = 0;
        char c;
        while(storage_file_read(f, &c, 1) == 1) {
            if(c == '\n') {
                line[n] = 0;
                hist_add(line);
                n = 0;
            } else if(n < IN_MAX && c != '\r') {
                line[n++] = c;
            }
        }
    }
    storage_file_close(f);
    storage_file_free(f);
}

static void hist_save(void) {
    storage_simply_mkdir(T->storage, DATA_DIR);
    File* f = storage_file_alloc(T->storage);
    if(storage_file_open(f, HISTORY_FILE, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        for(int i = 0; i < T->hist_count; i++) {
            storage_file_write(f, T->hist[i], strlen(T->hist[i]));
            storage_file_write(f, "\n", 1);
        }
    }
    storage_file_close(f);
    storage_file_free(f);
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

static void path_resolve(const char* in, char* out, size_t out_size) {
    char tmp[PATH_LEN * 2];
    if(in[0] == '~') {
        snprintf(tmp, sizeof(tmp), "/ext%s", in + 1);
    } else if(in[0] == '/') {
        strlcpy(tmp, in, sizeof(tmp));
    } else {
        snprintf(tmp, sizeof(tmp), "%s/%s", T->cwd, in);
    }
    char* parts[32];
    int n = 0;
    char* save = NULL;
    for(char* p = strtok_r(tmp, "/", &save); p; p = strtok_r(NULL, "/", &save)) {
        if(strcmp(p, ".") == 0) continue;
        if(strcmp(p, "..") == 0) {
            if(n > 0) n--;
            continue;
        }
        if(n < 32) parts[n++] = p;
    }
    out[0] = 0;
    if(n == 0) {
        strlcpy(out, "/", out_size);
        return;
    }
    for(int i = 0; i < n; i++) {
        strlcat(out, "/", out_size);
        strlcat(out, parts[i], out_size);
    }
}

static bool path_is_dir(const char* path) {
    if(strcmp(path, "/") == 0) return true;
    FileInfo fi;
    return storage_common_stat(T->storage, path, &fi) == FSE_OK && (fi.flags & FSF_DIRECTORY);
}

static const char* path_base(const char* path) {
    const char* b = strrchr(path, '/');
    return b ? b + 1 : path;
}

static void size_str(uint64_t size, char* out, size_t n) {
    if(size < 1024)
        snprintf(out, n, "%luB", (unsigned long)size);
    else if(size < 1024 * 1024)
        snprintf(out, n, "%.1fK", (double)size / (double)1024);
    else if(size < 1024ULL * 1024 * 1024)
        snprintf(out, n, "%.1fM", (double)size / (double)(1024 * 1024));
    else
        snprintf(out, n, "%.2fG", (double)size / (double)(1024UL * 1024 * 1024));
}

/* ------------------------------------------------------------------ */
/* Running state: polling input while a command works                  */
/* ------------------------------------------------------------------ */

static Action handle_event(InputEvent* ev);

// Wait up to `ms` while handling buttons. Returns true if the user aborted.
static bool term_poll(uint32_t ms) {
    uint32_t start = furi_get_tick();
    do {
        uint32_t spent = furi_get_tick() - start;
        uint32_t left = spent >= ms ? 0 : ms - spent;
        InputEvent ev;
        if(furi_message_queue_get(T->queue, &ev, left > 50 ? 50 : left) == FuriStatusOk) {
            handle_event(&ev);
        }
        if(T->abort) return true;
    } while(furi_get_tick() - start < ms);
    return T->abort;
}

/* ------------------------------------------------------------------ */
/* Command table                                                       */
/* ------------------------------------------------------------------ */

typedef void (*CmdFn)(int argc, char** argv);

typedef struct {
    const char* name;
    CmdFn fn;
    const char* usage;
    const char* help;
} Cmd;

static const Cmd* cmd_find(const char* name);
static void exec_argv(int argc, char** argv);
static void exec_line(const char* line);

static double strtod_s(const char* s) {
    return strtod(s, NULL);
}

static long num(const char* s) {
    return strtol(s, NULL, 0);
}

static bool streq(const char* a, const char* b) {
    return strcasecmp(a, b) == 0;
}

/* ---------- general ---------- */

static void cmd_help(int argc, char** argv);

static void cmd_clear(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    term_clear();
}

static void cmd_echo(int argc, char** argv) {
    char buf[IN_MAX + 1] = {0};
    for(int i = 1; i < argc; i++) {
        if(i > 1) strlcat(buf, " ", sizeof(buf));
        strlcat(buf, argv[i], sizeof(buf));
    }
    term_write(buf);
}

static void cmd_history(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    for(int i = 0; i < T->hist_count; i++)
        term_printf("%2d %s", i + 1, T->hist[i]);
}

static void cmd_info(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    const Version* v = furi_hal_version_get_firmware_version();
    term_printf("name: %s", furi_hal_version_get_name_ptr());
    if(v) {
        term_printf("fw: %s", version_get_version(v));
        term_printf("branch: %s", version_get_gitbranch(v));
        term_printf("git: %s", version_get_githash(v));
        term_printf("built: %s", version_get_builddate(v));
    }
    term_printf("hw: %u", furi_hal_version_get_hw_version());
    const uint8_t* mac = furi_hal_version_get_ble_mac();
    term_printf(
        "ble: %02X:%02X:%02X:%02X:%02X:%02X", mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);
}

static void cmd_uptime(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    uint32_t s = furi_get_tick() / furi_kernel_get_tick_frequency();
    term_printf(
        "up %lud %02lu:%02lu:%02lu", s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60);
}

static void cmd_date(int argc, char** argv) {
    DateTime dt;
    if(argc >= 3) {
        unsigned y, mo, d, h, mi, se;
        if(sscanf(argv[1], "%u-%u-%u", &y, &mo, &d) != 3 ||
           sscanf(argv[2], "%u:%u:%u", &h, &mi, &se) != 3) {
            term_write("usage: date YYYY-MM-DD HH:MM:SS");
            return;
        }
        dt = (DateTime){
            .year = y, .month = mo, .day = d, .hour = h, .minute = mi, .second = se, .weekday = 1};
        uint32_t ts = datetime_datetime_to_timestamp(&dt);
        datetime_timestamp_to_datetime(ts, &dt);
        if(!datetime_validate_datetime(&dt)) {
            term_write("bad date");
            return;
        }
        furi_hal_rtc_set_datetime(&dt);
    }
    furi_hal_rtc_get_datetime(&dt);
    static const char* const WD[] = {"?", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    term_printf(
        "%s %04u-%02u-%02u %02u:%02u:%02u",
        WD[dt.weekday <= 7 ? dt.weekday : 0],
        dt.year,
        dt.month,
        dt.day,
        dt.hour,
        dt.minute,
        dt.second);
}

static void cmd_free(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    term_printf("heap total: %u", (unsigned)memmgr_get_total_heap());
    term_printf("heap free:  %u", (unsigned)memmgr_get_free_heap());
    term_printf("min free:   %u", (unsigned)memmgr_get_minimum_free_heap());
}

static void cmd_ps(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    FuriThreadList* list = furi_thread_list_alloc();
    furi_thread_enumerate(list);
    term_write("NAME         STKFR STATE");
    for(size_t i = 0; i < furi_thread_list_size(list); i++) {
        FuriThreadListItem* it = furi_thread_list_get_at(list, i);
        term_printf(
            "%-12.12s %5lu %s",
            it->name ? it->name : "?",
            (unsigned long)it->stack_min_free,
            it->state ? it->state : "?");
    }
    term_printf("%u threads", (unsigned)furi_thread_list_size(list));
    furi_thread_list_free(list);
}

static void cmd_bat(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    term_printf(
        "charge: %u%% %s",
        furi_hal_power_get_pct(),
        furi_hal_power_is_charging() ? "(charging)" : "");
    term_printf(
        "voltage: %.2f V", (double)furi_hal_power_get_battery_voltage(FuriHalPowerICFuelGauge));
    term_printf(
        "current: %.0f mA",
        (double)(furi_hal_power_get_battery_current(FuriHalPowerICFuelGauge) * 1000.0f));
    term_printf(
        "temp: %.1f C", (double)furi_hal_power_get_battery_temperature(FuriHalPowerICFuelGauge));
    term_printf("usb: %.2f V", (double)furi_hal_power_get_usb_voltage());
    term_printf("5v out: %s", furi_hal_power_is_otg_enabled() ? "on" : "off");
}

static void cmd_sleep(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: sleep <ms>");
        return;
    }
    term_poll(num(argv[1]));
}

static void cmd_rand(int argc, char** argv) {
    uint32_t r = furi_hal_random_get();
    if(argc > 1 && num(argv[1]) > 0) r %= (uint32_t)num(argv[1]);
    term_printf("%lu", (unsigned long)r);
}

static void cmd_font(int argc, char** argv) {
    if(argc < 2) {
        term_printf("font: %s", T->big_font ? "big" : "small");
        return;
    }
    T->big_font = streq(argv[1], "big");
    term_update();
}

static void cmd_reboot(int argc, char** argv) {
    hist_save();
    Power* power = furi_record_open(RECORD_POWER);
    power_reboot(power, (argc > 1 && streq(argv[1], "dfu")) ? PowerBootModeDfu : PowerBootModeNormal);
}

static void cmd_exit(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    T->running = false;
}

static void cmd_watch(int argc, char** argv) {
    if(argc < 3) {
        term_write("usage: watch <ms> <command...>");
        return;
    }
    uint32_t ms = num(argv[1]);
    if(ms < 50) ms = 50;
    while(!T->abort && T->running) {
        term_clear();
        exec_argv(argc - 2, argv + 2);
        if(term_poll(ms)) break;
    }
}

static void cmd_sh(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: sh <file>");
        return;
    }
    if(T->sh_depth >= SH_DEPTH_MAX) {
        term_write("sh: too deep");
        return;
    }
    char path[PATH_LEN];
    path_resolve(argv[1], path, sizeof(path));
    File* f = storage_file_alloc(T->storage);
    if(!storage_file_open(f, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        term_printf("sh: %s: not found", path);
        storage_file_free(f);
        return;
    }
    // read the whole script first so nested commands can use storage freely
    size_t size = storage_file_size(f);
    if(size > 8192) size = 8192;
    char* buf = malloc(size + 1);
    size_t got = storage_file_read(f, buf, size);
    buf[got] = 0;
    storage_file_close(f);
    storage_file_free(f);

    T->sh_depth++;
    char* save = NULL;
    for(char* line = strtok_r(buf, "\n", &save); line && !T->abort && T->running;
        line = strtok_r(NULL, "\n", &save)) {
        size_t l = strlen(line);
        if(l && line[l - 1] == '\r') line[l - 1] = 0;
        while(*line == ' ')
            line++;
        if(!*line || *line == '#') continue;
        exec_line(line);
    }
    T->sh_depth--;
    free(buf);
}

/* ---------- calc ---------- */

typedef struct {
    const char* p;
    bool err;
} Calc;

static double calc_or(Calc* c);

static void calc_ws(Calc* c) {
    while(*c->p == ' ')
        c->p++;
}

static double calc_primary(Calc* c) {
    calc_ws(c);
    if(*c->p == '(') {
        c->p++;
        double v = calc_or(c);
        calc_ws(c);
        if(*c->p == ')')
            c->p++;
        else
            c->err = true;
        return v;
    }
    if(*c->p == '-') {
        c->p++;
        return -calc_primary(c);
    }
    if(*c->p == '+') {
        c->p++;
        return calc_primary(c);
    }
    if(*c->p == '~') {
        c->p++;
        return (double)(~(int64_t)calc_primary(c));
    }
    if(c->p[0] == '0' && (c->p[1] == 'x' || c->p[1] == 'X')) {
        char* end;
        double v = (double)strtoull(c->p + 2, &end, 16);
        if(end == c->p + 2) c->err = true;
        c->p = end;
        return v;
    }
    if(c->p[0] == '0' && (c->p[1] == 'b' || c->p[1] == 'B')) {
        char* end;
        double v = (double)strtoull(c->p + 2, &end, 2);
        if(end == c->p + 2) c->err = true;
        c->p = end;
        return v;
    }
    char* end;
    double v = strtod(c->p, &end);
    if(end == c->p) c->err = true;
    c->p = end;
    return v;
}

static double calc_mul(Calc* c) {
    double v = calc_primary(c);
    while(!c->err) {
        calc_ws(c);
        char op = *c->p;
        if(op != '*' && op != '/' && op != '%') break;
        c->p++;
        double r = calc_primary(c);
        if(op == '*')
            v *= r;
        else if(op == '/')
            v = r == 0 ? (c->err = true, 0) : v / r;
        else
            v = r == 0 ? (c->err = true, 0) : v - r * (double)(int64_t)(v / r);
    }
    return v;
}

static double calc_add(Calc* c) {
    double v = calc_mul(c);
    while(!c->err) {
        calc_ws(c);
        char op = *c->p;
        if(op != '+' && op != '-') break;
        c->p++;
        double r = calc_mul(c);
        v = op == '+' ? v + r : v - r;
    }
    return v;
}

static double calc_shift(Calc* c) {
    double v = calc_add(c);
    while(!c->err) {
        calc_ws(c);
        if(c->p[0] == '<' && c->p[1] == '<') {
            c->p += 2;
            v = (double)((int64_t)v << (int)calc_add(c));
        } else if(c->p[0] == '>' && c->p[1] == '>') {
            c->p += 2;
            v = (double)((int64_t)v >> (int)calc_add(c));
        } else
            break;
    }
    return v;
}

static double calc_and(Calc* c) {
    double v = calc_shift(c);
    while(!c->err) {
        calc_ws(c);
        if(*c->p != '&') break;
        c->p++;
        v = (double)((int64_t)v & (int64_t)calc_shift(c));
    }
    return v;
}

static double calc_xor(Calc* c) {
    double v = calc_and(c);
    while(!c->err) {
        calc_ws(c);
        if(*c->p != '^') break;
        c->p++;
        v = (double)((int64_t)v ^ (int64_t)calc_and(c));
    }
    return v;
}

static double calc_or(Calc* c) {
    double v = calc_xor(c);
    while(!c->err) {
        calc_ws(c);
        if(*c->p != '|') break;
        c->p++;
        v = (double)((int64_t)v | (int64_t)calc_xor(c));
    }
    return v;
}

static void cmd_calc(int argc, char** argv) {
    char expr[IN_MAX + 1] = {0};
    for(int i = 1; i < argc; i++) {
        strlcat(expr, argv[i], sizeof(expr));
        strlcat(expr, " ", sizeof(expr));
    }
    Calc c = {.p = expr, .err = false};
    double v = calc_or(&c);
    calc_ws(&c);
    if(c.err || *c.p) {
        term_write("calc: syntax error");
        return;
    }
    if(v > -(double)2147483647 && v < (double)2147483647 && v == (double)(int64_t)v) {
        long i = (long)v;
        term_printf("= %ld", i);
        term_printf("hex 0x%lX", (unsigned long)i);
        if(i >= 0 && i <= 0xFFFF) {
            char bin[24];
            int n = 0;
            int bits = i > 0xFF ? 16 : 8;
            for(int b = bits - 1; b >= 0; b--)
                bin[n++] = (i >> b) & 1 ? '1' : '0';
            bin[n] = 0;
            term_printf("bin 0b%s", bin);
        }
    } else {
        term_printf("= %.6f", v);
    }
}

/* ---------- files ---------- */

static void cmd_pwd(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    term_write(T->cwd);
}

static void cmd_cd(int argc, char** argv) {
    char path[PATH_LEN];
    path_resolve(argc > 1 ? argv[1] : "/ext", path, sizeof(path));
    if(!path_is_dir(path)) {
        term_printf("cd: %s: no such dir", path);
        return;
    }
    strlcpy(T->cwd, path, sizeof(T->cwd));
}

static void cmd_ls(int argc, char** argv) {
    bool lng = false;
    const char* target = ".";
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "-l") == 0)
            lng = true;
        else
            target = argv[i];
    }
    char path[PATH_LEN];
    path_resolve(target, path, sizeof(path));
    FileInfo fi;
    if(strcmp(path, "/") != 0 && storage_common_stat(T->storage, path, &fi) == FSE_OK &&
       !(fi.flags & FSF_DIRECTORY)) {
        char sz[12];
        size_str(fi.size, sz, sizeof(sz));
        term_printf("%7s %s", sz, path_base(path));
        return;
    }
    File* dir = storage_file_alloc(T->storage);
    int n = 0;
    if(storage_dir_open(dir, path)) {
        char name[128];
        while(storage_dir_read(dir, &fi, name, sizeof(name))) {
            bool is_dir = fi.flags & FSF_DIRECTORY;
            if(lng) {
                char sz[12];
                if(is_dir)
                    strlcpy(sz, "<dir>", sizeof(sz));
                else
                    size_str(fi.size, sz, sizeof(sz));
                term_printf("%7s %s%s", sz, name, is_dir ? "/" : "");
            } else {
                term_printf("%s%s", name, is_dir ? "/" : "");
            }
            n++;
            if((n & 15) == 0 && term_poll(0)) break;
        }
    } else {
        term_printf("ls: %s: cannot open", path);
    }
    storage_dir_close(dir);
    storage_file_free(dir);
}

static void cmd_cat(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: cat <file>");
        return;
    }
    char path[PATH_LEN];
    path_resolve(argv[1], path, sizeof(path));
    File* f = storage_file_alloc(T->storage);
    if(storage_file_open(f, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char line[128];
        size_t n = 0;
        uint8_t buf[64];
        size_t got;
        while((got = storage_file_read(f, buf, sizeof(buf))) > 0) {
            for(size_t i = 0; i < got; i++) {
                if(buf[i] == '\n' || n == sizeof(line) - 1) {
                    line[n] = 0;
                    term_write(line);
                    n = 0;
                    if(buf[i] == '\n') continue;
                }
                line[n++] = buf[i];
            }
            if(term_poll(0)) break;
        }
        if(n) {
            line[n] = 0;
            term_write(line);
        }
    } else {
        term_printf("cat: %s: not found", path);
    }
    storage_file_close(f);
    storage_file_free(f);
}

static void cmd_hexdump(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: hexdump <file> [bytes]");
        return;
    }
    char path[PATH_LEN];
    path_resolve(argv[1], path, sizeof(path));
    long limit = argc > 2 ? num(argv[2]) : 256;
    File* f = storage_file_alloc(T->storage);
    if(storage_file_open(f, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        int per = (term_cols() - 5) / 3;
        uint8_t buf[16];
        long off = 0;
        size_t got;
        while(off < limit && (got = storage_file_read(f, buf, per)) > 0) {
            char line[64];
            int p = snprintf(line, sizeof(line), "%04lX", (unsigned long)off);
            for(size_t i = 0; i < got; i++)
                p += snprintf(line + p, sizeof(line) - p, " %02X", buf[i]);
            term_write(line);
            off += got;
            if(term_poll(0)) break;
        }
    } else {
        term_printf("hexdump: %s: not found", path);
    }
    storage_file_close(f);
    storage_file_free(f);
}

static void cmd_touch(int argc, char** argv) {
    for(int i = 1; i < argc; i++) {
        char path[PATH_LEN];
        path_resolve(argv[i], path, sizeof(path));
        File* f = storage_file_alloc(T->storage);
        if(!storage_file_open(f, path, FSAM_WRITE, FSOM_OPEN_ALWAYS))
            term_printf("touch: %s: failed", path);
        storage_file_close(f);
        storage_file_free(f);
    }
}

static void cmd_mkdir(int argc, char** argv) {
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "-p") == 0) continue;
        char path[PATH_LEN];
        path_resolve(argv[i], path, sizeof(path));
        if(!storage_simply_mkdir(T->storage, path)) term_printf("mkdir: %s: failed", path);
    }
}

static void cmd_rm(int argc, char** argv) {
    bool rec = false;
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "-rf") == 0) {
            rec = true;
            continue;
        }
        char path[PATH_LEN];
        path_resolve(argv[i], path, sizeof(path));
        if(strcmp(path, "/") == 0 || strcmp(path, "/ext") == 0 || strcmp(path, "/int") == 0) {
            term_printf("rm: refusing to remove %s", path);
            continue;
        }
        bool ok;
        if(rec)
            ok = storage_simply_remove_recursive(T->storage, path);
        else
            ok = storage_common_remove(T->storage, path) == FSE_OK;
        if(!ok) term_printf("rm: %s: failed%s", path, rec ? "" : " (dir? use -r)");
    }
}

static void two_paths(char** argv, char* src, char* dst) {
    path_resolve(argv[1], src, PATH_LEN);
    path_resolve(argv[2], dst, PATH_LEN);
    if(path_is_dir(dst)) {
        strlcat(dst, "/", PATH_LEN);
        strlcat(dst, path_base(src), PATH_LEN);
    }
}

static void cmd_mv(int argc, char** argv) {
    if(argc < 3) {
        term_write("usage: mv <src> <dst>");
        return;
    }
    char src[PATH_LEN], dst[PATH_LEN];
    two_paths(argv, src, dst);
    FS_Error e = storage_common_rename(T->storage, src, dst);
    if(e != FSE_OK) term_printf("mv: %s", storage_error_get_desc(e));
}

static void cmd_cp(int argc, char** argv) {
    if(argc < 3) {
        term_write("usage: cp <src> <dst>");
        return;
    }
    char src[PATH_LEN], dst[PATH_LEN];
    two_paths(argv, src, dst);
    FS_Error e = storage_common_copy(T->storage, src, dst);
    if(e != FSE_OK) term_printf("cp: %s", storage_error_get_desc(e));
}

static void cmd_df(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    const char* fs[] = {"/ext", "/int"};
    for(int i = 0; i < 2; i++) {
        uint64_t total = 0, free_ = 0;
        if(storage_common_fs_info(T->storage, fs[i], &total, &free_) == FSE_OK) {
            char a[12], b[12];
            size_str(total, a, sizeof(a));
            size_str(free_, b, sizeof(b));
            term_printf("%s %s, free %s", fs[i], a, b);
        }
    }
}

static void cmd_stat(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: stat <path>");
        return;
    }
    char path[PATH_LEN];
    path_resolve(argv[1], path, sizeof(path));
    FileInfo fi;
    FS_Error e = storage_common_stat(T->storage, path, &fi);
    if(e != FSE_OK) {
        term_printf("stat: %s", storage_error_get_desc(e));
        return;
    }
    term_write(path);
    term_printf("type: %s", (fi.flags & FSF_DIRECTORY) ? "dir" : "file");
    if(!(fi.flags & FSF_DIRECTORY)) term_printf("size: %lu bytes", (unsigned long)fi.size);
    uint32_t ts;
    if(storage_common_timestamp(T->storage, path, &ts) == FSE_OK) {
        DateTime dt;
        datetime_timestamp_to_datetime(ts, &dt);
        term_printf(
            "mod: %04u-%02u-%02u %02u:%02u",
            dt.year,
            dt.month,
            dt.day,
            dt.hour,
            dt.minute);
    }
}

/* ---------- GPIO / ADC / PWM ---------- */

static int pin_find(const char* s) {
    long n = isdigit((unsigned char)s[0]) ? strtol(s, NULL, 10) : -1;
    for(size_t i = 0; i < gpio_pins_count; i++) {
        if(streq(gpio_pins[i].name, s) || (n >= 0 && gpio_pins[i].number == n)) return i;
    }
    term_printf("unknown pin '%s' (try: gpio)", s);
    return -1;
}

static void cmd_gpio(int argc, char** argv) {
    if(argc < 2) {
        term_write("PIN NAME LVL  EXTRA");
        for(size_t i = 0; i < gpio_pins_count; i++) {
            const GpioPinRecord* r = &gpio_pins[i];
            term_printf(
                "%3u %-4s  %d   %s%s%s",
                r->number,
                r->name,
                furi_hal_gpio_read(r->pin) ? 1 : 0,
                r->channel != FuriHalAdcChannelNone ? "adc " : "",
                r->pwm_output != FuriHalPwmOutputIdNone ? "pwm " : "",
                r->debug ? "swd" : "");
        }
        term_write("gpio mode|set|read|toggle <pin>");
        return;
    }
    const char* sub = argv[1];
    if(argc < 3) {
        term_write("usage: gpio mode|set|read|toggle <pin> ...");
        return;
    }
    int idx = pin_find(argv[2]);
    if(idx < 0) return;
    const GpioPinRecord* r = &gpio_pins[idx];

    if(streq(sub, "mode")) {
        if(argc < 4) {
            term_write("modes: in pu pd out od an");
            return;
        }
        const char* m = argv[3];
        GpioMode mode = GpioModeInput;
        GpioPull pull = GpioPullNo;
        if(streq(m, "in")) {
        } else if(streq(m, "pu")) {
            pull = GpioPullUp;
        } else if(streq(m, "pd")) {
            pull = GpioPullDown;
        } else if(streq(m, "out")) {
            mode = GpioModeOutputPushPull;
        } else if(streq(m, "od")) {
            mode = GpioModeOutputOpenDrain;
            pull = GpioPullUp;
        } else if(streq(m, "an")) {
            mode = GpioModeAnalog;
        } else {
            term_write("modes: in pu pd out od an");
            return;
        }
        furi_hal_gpio_init(r->pin, mode, pull, GpioSpeedVeryHigh);
        T->gpio_user_mode[idx] = true;
        term_printf("%s -> %s", r->name, m);
    } else if(streq(sub, "set") || streq(sub, "toggle")) {
        if(!T->gpio_user_mode[idx]) {
            furi_hal_gpio_init(r->pin, GpioModeOutputPushPull, GpioPullNo, GpioSpeedVeryHigh);
            T->gpio_user_mode[idx] = true;
        }
        bool lvl;
        if(streq(sub, "toggle"))
            lvl = !furi_hal_gpio_read(r->pin);
        else if(argc >= 4)
            lvl = num(argv[3]) != 0 || streq(argv[3], "on") || streq(argv[3], "high");
        else {
            term_write("usage: gpio set <pin> 0|1");
            return;
        }
        furi_hal_gpio_write(r->pin, lvl);
        term_printf("%s = %d", r->name, lvl ? 1 : 0);
    } else if(streq(sub, "read")) {
        if(!T->gpio_user_mode[idx]) {
            furi_hal_gpio_init(r->pin, GpioModeInput, GpioPullNo, GpioSpeedVeryHigh);
            T->gpio_user_mode[idx] = true;
        }
        term_printf("%s = %d", r->name, furi_hal_gpio_read(r->pin) ? 1 : 0);
    } else {
        term_write("usage: gpio mode|set|read|toggle <pin> ...");
    }
}

static void cmd_adc(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: adc <pin>|temp|vref|vbat");
        return;
    }
    FuriHalAdcHandle* h = furi_hal_adc_acquire();
    furi_hal_adc_configure_ex(
        h,
        FuriHalAdcScale2500,
        FuriHalAdcClockSync64,
        FuriHalAdcOversample64,
        FuriHalAdcSamplingtime247_5);
    if(streq(argv[1], "temp")) {
        uint16_t raw = furi_hal_adc_read(h, FuriHalAdcChannelTEMPSENSOR);
        term_printf("cpu temp: %.1f C", (double)furi_hal_adc_convert_temp(h, raw));
    } else if(streq(argv[1], "vref")) {
        uint16_t raw = furi_hal_adc_read(h, FuriHalAdcChannelVREFINT);
        term_printf("vref: %.3f V", (double)(furi_hal_adc_convert_vref(h, raw) / 1000.0f));
    } else if(streq(argv[1], "vbat")) {
        uint16_t raw = furi_hal_adc_read(h, FuriHalAdcChannelVBAT);
        term_printf("vbat: %.3f V", (double)(furi_hal_adc_convert_vbat(h, raw) / 1000.0f));
    } else {
        int idx = pin_find(argv[1]);
        if(idx >= 0) {
            const GpioPinRecord* r = &gpio_pins[idx];
            if(r->channel == FuriHalAdcChannelNone) {
                term_printf("%s has no ADC", r->name);
            } else {
                furi_hal_gpio_init(r->pin, GpioModeAnalog, GpioPullNo, GpioSpeedVeryHigh);
                T->gpio_user_mode[idx] = true;
                uint16_t raw = furi_hal_adc_read(h, r->channel);
                float mv = furi_hal_adc_convert_to_voltage(h, raw);
                term_printf("%s: %.3f V (raw %u)", r->name, (double)(mv / 1000.0f), raw);
            }
        }
    }
    furi_hal_adc_release(h);
}

static void cmd_pwm(int argc, char** argv) {
    if(argc < 3) {
        term_write("usage: pwm <pin> <hz> [duty%]");
        term_write("       pwm stop <pin>");
        return;
    }
    bool stop = streq(argv[1], "stop");
    int idx = pin_find(stop ? argv[2] : argv[1]);
    if(idx < 0) return;
    const GpioPinRecord* r = &gpio_pins[idx];
    if(r->pwm_output == FuriHalPwmOutputIdNone) {
        term_printf("%s has no PWM (use PA7 or PA4)", r->name);
        return;
    }
    if(stop) {
        if(furi_hal_pwm_is_running(r->pwm_output)) furi_hal_pwm_stop(r->pwm_output);
        term_printf("pwm %s off", r->name);
        return;
    }
    uint32_t freq = num(argv[2]);
    long duty = argc > 3 ? num(argv[3]) : 50;
    if(duty < 0) duty = 0;
    if(duty > 100) duty = 100;
    if(freq < 1) {
        term_write("bad frequency");
        return;
    }
    if(furi_hal_pwm_is_running(r->pwm_output))
        furi_hal_pwm_set_params(r->pwm_output, freq, duty);
    else
        furi_hal_pwm_start(r->pwm_output, freq, duty);
    T->gpio_user_mode[idx] = true;
    term_printf("pwm %s %lu Hz %ld%%", r->name, (unsigned long)freq, duty);
}

static void cmd_5v(int argc, char** argv) {
    if(argc > 1) {
        if(streq(argv[1], "on") || streq(argv[1], "1")) {
            if(!furi_hal_power_is_otg_enabled()) furi_hal_power_enable_otg();
        } else {
            if(furi_hal_power_is_otg_enabled()) furi_hal_power_disable_otg();
        }
        furi_delay_ms(20);
    }
    term_printf("5v (pin 1): %s", furi_hal_power_is_otg_enabled() ? "on" : "off");
}

/* ---------- I2C ---------- */

static void cmd_i2c(int argc, char** argv) {
    const FuriHalI2cBusHandle* bus = &furi_hal_i2c_handle_external;
    if(argc < 2) {
        term_write("i2c scan (pins 15=SCL 16=SDA)");
        term_write("i2c read <addr> <reg> [n]");
        term_write("i2c write <addr> <reg> <b...>");
        return;
    }
    if(streq(argv[1], "scan")) {
        furi_hal_i2c_acquire(bus);
        char line[40] = {0};
        int found = 0;
        for(uint8_t a = 0x08; a < 0x78; a++) {
            if(furi_hal_i2c_is_device_ready(bus, a << 1, 5)) {
                char s[6];
                snprintf(s, sizeof(s), "0x%02X ", a);
                strlcat(line, s, sizeof(line));
                if(++found % 6 == 0) {
                    term_write(line);
                    line[0] = 0;
                }
            }
        }
        furi_hal_i2c_release(bus);
        if(line[0]) term_write(line);
        term_printf("%d device(s)", found);
        return;
    }
    if(argc < 4) {
        term_write("usage: i2c read|write <addr> <reg> ...");
        return;
    }
    uint8_t addr = num(argv[2]) << 1;
    uint8_t reg = num(argv[3]);
    if(streq(argv[1], "read")) {
        long n = argc > 4 ? num(argv[4]) : 1;
        if(n < 1) n = 1;
        if(n > 32) n = 32;
        uint8_t data[32];
        furi_hal_i2c_acquire(bus);
        bool ok = furi_hal_i2c_tx(bus, addr, &reg, 1, 50) &&
                  furi_hal_i2c_rx(bus, addr, data, n, 50);
        furi_hal_i2c_release(bus);
        if(!ok) {
            term_write("i2c: no answer");
            return;
        }
        char line[64];
        int p = 0;
        for(long i = 0; i < n; i++) {
            p += snprintf(line + p, sizeof(line) - p, "%02X ", data[i]);
            if((i + 1) % 8 == 0 || i == n - 1) {
                term_write(line);
                p = 0;
            }
        }
    } else if(streq(argv[1], "write")) {
        uint8_t data[17];
        int n = 0;
        data[n++] = reg;
        for(int i = 4; i < argc && n < 17; i++)
            data[n++] = num(argv[i]);
        furi_hal_i2c_acquire(bus);
        bool ok = furi_hal_i2c_tx(bus, addr, data, n, 50);
        furi_hal_i2c_release(bus);
        term_write(ok ? "ok" : "i2c: no answer");
    }
}

/* ---------- UART ---------- */

static void uart_rx_cb(FuriHalSerialHandle* h, FuriHalSerialRxEvent ev, void* ctx) {
    if(ev & FuriHalSerialRxEventData) {
        uint8_t b = furi_hal_serial_async_rx(h);
        furi_stream_buffer_send(ctx, &b, 1, 0);
    }
}

static void cmd_uart(int argc, char** argv) {
    bool hex = false, tx_only = false;
    int ai = 1;
    if(argc > ai && streq(argv[ai], "hex")) {
        hex = true;
        ai++;
    } else if(argc > ai && streq(argv[ai], "tx")) {
        tx_only = true;
        ai++;
    }
    uint32_t baud = 115200;
    if(argc > ai && isdigit((unsigned char)argv[ai][0])) baud = num(argv[ai++]);

    Expansion* expansion = furi_record_open(RECORD_EXPANSION);
    expansion_disable(expansion);
    FuriHalSerialHandle* h = furi_hal_serial_control_acquire(FuriHalSerialIdUsart);
    if(!h) {
        term_write("uart: busy");
        expansion_enable(expansion);
        furi_record_close(RECORD_EXPANSION);
        return;
    }
    furi_hal_serial_init(h, baud);

    if(tx_only) {
        char buf[IN_MAX + 3] = {0};
        for(int i = ai; i < argc; i++) {
            if(i > ai) strlcat(buf, " ", sizeof(buf));
            strlcat(buf, argv[i], sizeof(buf));
        }
        strlcat(buf, "\r\n", sizeof(buf));
        furi_hal_serial_tx(h, (uint8_t*)buf, strlen(buf));
        furi_hal_serial_tx_wait_complete(h);
        term_printf("sent %u bytes @%lu", (unsigned)strlen(buf), (unsigned long)baud);
    } else {
        FuriStreamBuffer* rx = furi_stream_buffer_alloc(512, 1);
        furi_hal_serial_async_rx_start(h, uart_rx_cb, rx, false);
        term_printf("uart %lu 8N1, TX=13 RX=14", (unsigned long)baud);
        term_write("OK: type & send, Back: stop");
        T->interactive = true;
        char line[COLS_MAX + 16];
        int n = 0;
        int cols = term_cols();
        int per = cols / 3;
        while(!term_poll(0)) {
            uint8_t buf[64];
            size_t got = furi_stream_buffer_receive(rx, buf, sizeof(buf), 30);
            for(size_t i = 0; i < got; i++) {
                if(hex) {
                    n += snprintf(line + n, sizeof(line) - n, "%02X ", buf[i]);
                    if(n / 3 >= per) {
                        term_write(line);
                        n = 0;
                    }
                } else {
                    char c = buf[i];
                    if(c == '\r') continue;
                    if(c == '\n' || n >= cols) {
                        line[n] = 0;
                        term_write(line);
                        n = 0;
                        if(c == '\n') continue;
                    }
                    line[n++] = c;
                }
            }
            if(got == 0 && n > 0 && !hex) {
                // show partial line (e.g. a prompt without newline)
                line[n] = 0;
                term_write(line);
                n = 0;
            }
            if(T->pending) {
                T->pending = false;
                char out[IN_MAX + 3];
                snprintf(out, sizeof(out), "%s\r\n", T->pending_buf);
                furi_hal_serial_tx(h, (uint8_t*)out, strlen(out));
                term_printf("> %s", T->pending_buf);
            }
        }
        if(n > 0) {
            line[n] = 0;
            term_write(line);
        }
        T->interactive = false;
        furi_hal_serial_async_rx_stop(h);
        furi_stream_buffer_free(rx);
    }
    furi_hal_serial_deinit(h);
    furi_hal_serial_control_release(h);
    expansion_enable(expansion);
    furi_record_close(RECORD_EXPANSION);
}

/* ---------- IR ---------- */

static void cmd_ir(int argc, char** argv) {
    if(argc < 2 || streq(argv[1], "list")) {
        term_write("ir <proto> <addr> <cmd> [times]");
        char line[40] = {0};
        for(int p = 0; p < InfraredProtocolMAX; p++) {
            if(strlen(line) + strlen(infrared_get_protocol_name(p)) + 1 >= (size_t)term_cols()) {
                term_write(line);
                line[0] = 0;
            }
            strlcat(line, infrared_get_protocol_name(p), sizeof(line));
            strlcat(line, " ", sizeof(line));
        }
        if(line[0]) term_write(line);
        return;
    }
    if(argc < 4) {
        term_write("usage: ir <proto> <addr> <cmd> [times]");
        return;
    }
    InfraredProtocol proto = InfraredProtocolUnknown;
    for(int p = 0; p < InfraredProtocolMAX; p++) {
        if(streq(argv[1], infrared_get_protocol_name(p))) proto = p;
    }
    if(proto == InfraredProtocolUnknown) {
        term_write("ir: unknown protocol (ir list)");
        return;
    }
    InfraredMessage msg = {
        .protocol = proto,
        .address = (uint32_t)strtoul(argv[2], NULL, 0),
        .command = (uint32_t)strtoul(argv[3], NULL, 0),
        .repeat = false,
    };
    long times = argc > 4 ? num(argv[4]) : 1;
    if(times < 1) times = 1;
    if(furi_hal_infrared_is_busy()) {
        term_write("ir: busy");
        return;
    }
    infrared_send(&msg, times);
    term_printf(
        "sent %s a=0x%lX c=0x%lX",
        infrared_get_protocol_name(proto),
        (unsigned long)msg.address,
        (unsigned long)msg.command);
}

/* ---------- Sub-GHz ---------- */

static void cmd_rssi(int argc, char** argv) {
    if(argc < 2) {
        term_write("usage: rssi <MHz>   e.g. rssi 433.92");
        return;
    }
    uint32_t freq = (uint32_t)(strtod_s(argv[1]) * (double)1000000);
    if(!furi_hal_subghz_is_frequency_valid(freq)) {
        term_write("rssi: frequency not supported");
        return;
    }
    furi_hal_subghz_reset();
    furi_hal_subghz_idle();
    furi_hal_subghz_load_custom_preset(subghz_device_cc1101_preset_ook_650khz_async_regs);
    furi_hal_subghz_set_frequency_and_path(freq);
    furi_hal_subghz_rx();
    term_printf("RSSI @ %lu.%02lu MHz", freq / 1000000, (freq % 1000000) / 10000);
    while(!term_poll(250)) {
        float rssi = furi_hal_subghz_get_rssi();
        char bar[20];
        int n = (int)((rssi + 100.0f) / 4.0f);
        if(n < 0) n = 0;
        if(n > 16) n = 16;
        if(n > term_cols() - 11) n = term_cols() - 11;
        memset(bar, '#', n);
        bar[n] = 0;
        term_printf("%6.1f dBm %s", (double)rssi, bar);
    }
    furi_hal_subghz_idle();
    furi_hal_subghz_sleep();
}

/* ---------- LED / vibro / speaker ---------- */

static void cmd_led(int argc, char** argv) {
    uint8_t r = 0, g = 0, b = 0;
    if(argc >= 4) {
        r = num(argv[1]);
        g = num(argv[2]);
        b = num(argv[3]);
    } else if(argc == 2 && !streq(argv[1], "off")) {
        term_write("usage: led <r> <g> <b> | led off");
        return;
    }
    furi_hal_light_set(LightRed, r);
    furi_hal_light_set(LightGreen, g);
    furi_hal_light_set(LightBlue, b);
}

static void cmd_vibro(int argc, char** argv) {
    long ms = argc > 1 ? num(argv[1]) : 200;
    furi_hal_vibro_on(true);
    term_poll(ms);
    furi_hal_vibro_on(false);
}

static void cmd_beep(int argc, char** argv) {
    float freq = argc > 1 ? (float)strtod_s(argv[1]) : 1000.0f;
    long ms = argc > 2 ? num(argv[2]) : 200;
    float vol = argc > 3 ? (float)strtod_s(argv[3]) : 1.0f;
    if(furi_hal_speaker_acquire(500)) {
        furi_hal_speaker_start(freq, vol);
        term_poll(ms);
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
    } else {
        term_write("beep: speaker busy");
    }
}

/* ---------- raw buses & internal chips ---------- */

static int parse_bytes(int argc, char** argv, int start, uint8_t* buf, int max) {
    int n = 0;
    for(int i = start; i < argc && n < max; i++) {
        const char* s = argv[i];
        if(s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        buf[n++] = (uint8_t)strtoul(s, NULL, 16);
    }
    return n;
}

static void print_hex(const uint8_t* b, int n) {
    char line[64];
    int p = 0;
    for(int i = 0; i < n; i++) {
        p += snprintf(line + p, sizeof(line) - p, "%02X ", b[i]);
        if((i + 1) % 8 == 0 || i == n - 1) {
            term_write(line);
            p = 0;
        }
    }
}

static const FuriHalSpiBusHandle* spi_bus(const char* name) {
    if(streq(name, "ext") || streq(name, "external")) return &furi_hal_spi_bus_handle_external;
    if(streq(name, "subghz") || streq(name, "radio")) return &furi_hal_spi_bus_handle_subghz;
    if(streq(name, "nfc")) return &furi_hal_spi_bus_handle_nfc;
    if(streq(name, "display")) return &furi_hal_spi_bus_handle_display;
    return NULL;
}

static void cmd_spi(int argc, char** argv) {
    if(argc < 3) {
        term_write("spi <bus> <hex...>");
        term_write("bus: ext subghz nfc display");
        term_write("ext pins: 2=MOSI 3=MISO 5=SCK");
        term_write("sends bytes, prints what comes back");
        return;
    }
    const FuriHalSpiBusHandle* h = spi_bus(argv[1]);
    if(!h) {
        term_write("unknown bus (ext subghz nfc display)");
        return;
    }
    uint8_t tx[32], rx[32];
    int n = parse_bytes(argc, argv, 2, tx, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    furi_hal_spi_acquire(h);
    bool ok = furi_hal_spi_bus_trx(h, tx, rx, n, 1000);
    furi_hal_spi_release(h);
    if(!ok) {
        term_write("spi: transfer failed");
        return;
    }
    print_hex(rx, n);
}

// CC1101 = the built-in Sub-GHz radio. Raw register access.
static uint8_t cc1101_rw(uint8_t header, uint8_t data) {
    const FuriHalSpiBusHandle* h = &furi_hal_spi_bus_handle_subghz;
    uint8_t tx[2] = {header, data}, rx[2] = {0, 0};
    furi_hal_spi_acquire(h);
    furi_hal_spi_bus_trx(h, tx, rx, 2, 1000);
    furi_hal_spi_release(h);
    return rx[1];
}

static void cmd_cc1101(int argc, char** argv) {
    if(argc < 2) {
        term_write("cc1101 <reg> [val]   (hex)");
        term_write("raw CC1101 register r/w");
        term_write("0x30 PARTNUM 0x31 VERSION");
        return;
    }
    uint8_t reg = (uint8_t)strtoul(argv[1], NULL, 0);
    if(argc >= 3) {
        uint8_t val = (uint8_t)strtoul(argv[2], NULL, 0);
        cc1101_rw(reg & 0x3F, val);
        term_printf("CC1101[0x%02X] <- 0x%02X", reg, val);
    } else {
        uint8_t header = reg | 0x80; // read bit
        if(reg >= 0x30 && reg <= 0x3D) header |= 0x40; // status regs: burst
        uint8_t val = cc1101_rw(header, 0);
        term_printf("CC1101[0x%02X] = 0x%02X", reg, val);
    }
}

// NFC chip ST25R3916: raw space-A register access (0x00-0x3F).
static void cmd_nfcreg(int argc, char** argv) {
    if(argc < 2) {
        term_write("nfcreg <reg> [val]   (hex)");
        term_write("raw ST25R3916 register r/w");
        return;
    }
    const FuriHalSpiBusHandle* h = &furi_hal_spi_bus_handle_nfc;
    uint8_t reg = (uint8_t)strtoul(argv[1], NULL, 0) & 0x3F;
    uint8_t tx[2], rx[2] = {0, 0};
    furi_hal_spi_acquire(h);
    if(argc >= 3) {
        uint8_t val = (uint8_t)strtoul(argv[2], NULL, 0);
        tx[0] = 0x00 | reg; // register write mode
        tx[1] = val;
        furi_hal_spi_bus_trx(h, tx, rx, 2, 1000);
        furi_hal_spi_release(h);
        term_printf("NFC[0x%02X] <- 0x%02X", reg, val);
    } else {
        tx[0] = 0x40 | reg; // register read mode
        tx[1] = 0;
        furi_hal_spi_bus_trx(h, tx, rx, 2, 1000);
        furi_hal_spi_release(h);
        term_printf("NFC[0x%02X] = 0x%02X", reg, rx[1]);
    }
}

// Internal power I2C bus: charger (bq25896 @0x6B) and gauge (bq27220 @0x55).
static void pmu_reg(int argc, char** argv, uint8_t addr7, const char* who) {
    if(argc < 2) {
        term_printf("%s <reg> [val]   (hex)", argv[0]);
        return;
    }
    const FuriHalI2cBusHandle* bus = &furi_hal_i2c_handle_power;
    uint8_t reg = (uint8_t)strtoul(argv[1], NULL, 0);
    furi_hal_i2c_acquire(bus);
    if(argc >= 3) {
        uint8_t val = (uint8_t)strtoul(argv[2], NULL, 0);
        bool ok = furi_hal_i2c_write_reg_8(bus, addr7 << 1, reg, val, 50);
        furi_hal_i2c_release(bus);
        term_printf("%s[0x%02X] <- 0x%02X %s", who, reg, val, ok ? "" : "(fail)");
    } else {
        uint8_t val = 0;
        bool ok = furi_hal_i2c_read_reg_8(bus, addr7 << 1, reg, &val, 50);
        furi_hal_i2c_release(bus);
        if(ok)
            term_printf("%s[0x%02X] = 0x%02X", who, reg, val);
        else
            term_printf("%s: no answer", who);
    }
}

static void cmd_charger(int argc, char** argv) {
    pmu_reg(argc, argv, 0x6B, "CHG");
}

static void cmd_gauge(int argc, char** argv) {
    pmu_reg(argc, argv, 0x55, "GAUGE");
}

// 125 kHz RFID: manual control of the LF field.
static void cmd_rfid(int argc, char** argv) {
    if(argc < 2) {
        term_write("rfid on [freq] [duty]");
        term_write("rfid off");
        term_write("rfid detect  (reader near?)");
        return;
    }
    if(streq(argv[1], "on")) {
        float freq = argc > 2 ? (float)num(argv[2]) : 125000.0f;
        float duty = argc > 3 ? (float)num(argv[3]) / 100.0f : 0.5f;
        furi_hal_rfid_pins_reset();
        furi_hal_rfid_tim_read_start(freq, duty);
        T->rfid_on = true;
        term_printf("LF field ON %.0f Hz", (double)freq);
    } else if(streq(argv[1], "off")) {
        furi_hal_rfid_tim_read_stop();
        furi_hal_rfid_pins_reset();
        T->rfid_on = false;
        term_write("LF field off");
    } else if(streq(argv[1], "detect")) {
        furi_hal_rfid_field_detect_start();
        term_poll(100);
        uint32_t f = 0;
        bool p = furi_hal_rfid_field_is_present(&f);
        furi_hal_rfid_field_detect_stop();
        if(p)
            term_printf("external field: %lu Hz", (unsigned long)f);
        else
            term_write("no external field");
    } else {
        term_write("usage: rfid on|off|detect");
    }
}

// Infrared receive: print raw edge timings until Back.
static volatile FuriStreamBuffer* ir_stream;
static void ir_capture_cb(void* ctx, bool level, uint32_t duration) {
    UNUSED(ctx);
    uint32_t v = (duration << 1) | (level ? 1 : 0);
    furi_stream_buffer_send((FuriStreamBuffer*)ir_stream, &v, sizeof(v), 0);
}

static void cmd_irrx(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    if(furi_hal_infrared_is_busy()) {
        term_write("ir: busy");
        return;
    }
    FuriStreamBuffer* sb = furi_stream_buffer_alloc(256 * sizeof(uint32_t), sizeof(uint32_t));
    ir_stream = sb;
    furi_hal_infrared_async_rx_set_capture_isr_callback(ir_capture_cb, NULL);
    furi_hal_infrared_async_rx_set_timeout(15000);
    furi_hal_infrared_async_rx_start();
    term_write("IR RX: point a remote, Back=stop");
    char line[COLS_MAX + 1];
    int n = 0;
    while(!term_poll(0)) {
        uint32_t v;
        if(furi_stream_buffer_receive(sb, &v, sizeof(v), 30) == sizeof(v)) {
            n += snprintf(
                line + n, sizeof(line) - n, "%c%lu ", (v & 1) ? '+' : '-', (unsigned long)(v >> 1));
            if(n > term_cols() - 7) {
                term_write(line);
                n = 0;
            }
        }
    }
    if(n) term_write(line);
    furi_hal_infrared_async_rx_stop();
    ir_stream = NULL;
    furi_stream_buffer_free(sb);
}

static void cmd_bt(int argc, char** argv) {
    UNUSED(argc);
    UNUSED(argv);
    term_printf("bt active: %s", furi_hal_bt_is_active() ? "yes" : "no");
    term_printf("rssi: %.0f dBm", (double)furi_hal_bt_get_rssi());
    term_printf("tx packets: %lu", (unsigned long)furi_hal_bt_get_transmitted_packets());
    const uint8_t* m = furi_hal_version_get_ble_mac();
    term_printf("mac: %02X:%02X:%02X:%02X:%02X:%02X", m[5], m[4], m[3], m[2], m[1], m[0]);
}

static void cmd_backlight(int argc, char** argv) {
    uint8_t v = argc > 1 ? num(argv[1]) : 255;
    furi_hal_light_set(LightBacklight, v);
    term_printf("backlight: %u", v);
}

/* ---------- table ---------- */

static const Cmd CMDS[] = {
    {"help", cmd_help, "help [cmd]", "list commands"},
    {"clear", cmd_clear, "clear", "clear screen"},
    {"echo", cmd_echo, "echo <text>", "print text"},
    {"history", cmd_history, "history", "command history"},
    {"info", cmd_info, "info", "device & firmware"},
    {"uname", cmd_info, "uname", "same as info"},
    {"uptime", cmd_uptime, "uptime", "time since boot"},
    {"date", cmd_date, "date [YYYY-MM-DD HH:MM:SS]", "show/set clock"},
    {"free", cmd_free, "free", "heap memory"},
    {"ps", cmd_ps, "ps", "running threads"},
    {"bat", cmd_bat, "bat", "battery & power"},
    {"sleep", cmd_sleep, "sleep <ms>", "wait"},
    {"rand", cmd_rand, "rand [max]", "hardware random"},
    {"calc", cmd_calc, "calc <expr>", "math, hex 0x, bin 0b, & | ^ << >>"},
    {"font", cmd_font, "font small|big", "text size"},
    {"watch", cmd_watch, "watch <ms> <cmd>", "repeat a command"},
    {"sh", cmd_sh, "sh <file>", "run a script"},
    {"reboot", cmd_reboot, "reboot [dfu]", "restart Flipper"},
    {"exit", cmd_exit, "exit", "quit terminal"},
    {"pwd", cmd_pwd, "pwd", "current dir"},
    {"cd", cmd_cd, "cd [dir]", "change dir (~ = /ext)"},
    {"ls", cmd_ls, "ls [-l] [path]", "list files"},
    {"cat", cmd_cat, "cat <file>", "print file"},
    {"hexdump", cmd_hexdump, "hexdump <file> [n]", "hex view"},
    {"touch", cmd_touch, "touch <file>", "create file"},
    {"mkdir", cmd_mkdir, "mkdir <dir>", "make dir"},
    {"rm", cmd_rm, "rm [-r] <path>", "delete"},
    {"mv", cmd_mv, "mv <src> <dst>", "move/rename"},
    {"cp", cmd_cp, "cp <src> <dst>", "copy"},
    {"df", cmd_df, "df", "free space"},
    {"stat", cmd_stat, "stat <path>", "file info"},
    {"gpio", cmd_gpio, "gpio [mode|set|read|toggle] <pin>", "GPIO pins"},
    {"adc", cmd_adc, "adc <pin>|temp|vref|vbat", "measure voltage"},
    {"pwm", cmd_pwm, "pwm <pin> <hz> [duty] | pwm stop <pin>", "PWM on PA7/PA4"},
    {"5v", cmd_5v, "5v on|off", "5V on pin 1"},
    {"i2c", cmd_i2c, "i2c scan|read|write", "I2C bus pins 15/16"},
    {"uart", cmd_uart, "uart [hex|tx] [baud] [text]", "serial pins 13/14"},
    {"ir", cmd_ir, "ir <proto> <addr> <cmd> [n]", "send infrared"},
    {"irrx", cmd_irrx, "irrx", "receive raw IR timings"},
    {"rssi", cmd_rssi, "rssi <MHz>", "Sub-GHz signal level"},
    {"rfid", cmd_rfid, "rfid on|off|detect", "125kHz LF field control"},
    {"spi", cmd_spi, "spi <bus> <hex...>", "raw SPI (ext/subghz/nfc/display)"},
    {"cc1101", cmd_cc1101, "cc1101 <reg> [val]", "raw Sub-GHz radio register"},
    {"nfcreg", cmd_nfcreg, "nfcreg <reg> [val]", "raw NFC chip register"},
    {"charger", cmd_charger, "charger <reg> [val]", "charger IC register (bq25896)"},
    {"gauge", cmd_gauge, "gauge <reg> [val]", "fuel gauge register (bq27220)"},
    {"bt", cmd_bt, "bt", "Bluetooth state & RSSI"},
    {"led", cmd_led, "led <r> <g> <b> | off", "RGB LED"},
    {"backlight", cmd_backlight, "backlight [0-255]", "screen backlight"},
    {"vibro", cmd_vibro, "vibro [ms]", "vibration"},
    {"beep", cmd_beep, "beep [hz] [ms] [vol]", "speaker tone"},
};
#define CMD_COUNT (int)(sizeof(CMDS) / sizeof(CMDS[0]))

static const Cmd* cmd_find(const char* name) {
    for(int i = 0; i < CMD_COUNT; i++)
        if(strcmp(CMDS[i].name, name) == 0) return &CMDS[i];
    return NULL;
}

static void cmd_help(int argc, char** argv) {
    if(argc > 1) {
        const Cmd* c = cmd_find(argv[1]);
        if(c) {
            term_write(c->usage);
            term_write(c->help);
        } else {
            term_printf("help: no command %s", argv[1]);
        }
        return;
    }
    for(int i = 0; i < CMD_COUNT; i++)
        term_printf("%-7s %s", CMDS[i].name, CMDS[i].help);
    term_write("cmd > file saves output too");
    term_write("a; b runs both");
}

/* ------------------------------------------------------------------ */
/* Parser & execution                                                  */
/* ------------------------------------------------------------------ */

static int tokenize(char* s, char** argv) {
    int argc = 0;
    while(*s && argc < ARGV_MAX) {
        while(*s == ' ')
            s++;
        if(!*s) break;
        if(*s == '"' || *s == '\'') {
            char q = *s++;
            argv[argc++] = s;
            while(*s && *s != q)
                s++;
        } else {
            argv[argc++] = s;
            while(*s && *s != ' ')
                s++;
        }
        if(*s) *s++ = 0;
    }
    return argc;
}

static void exec_argv(int argc, char** argv) {
    if(argc == 0) return;
    const Cmd* c = cmd_find(argv[0]);
    if(!c) {
        term_printf("%s: command not found", argv[0]);
        return;
    }
    c->fn(argc, argv);
}

static void exec_one(char* s) {
    // find redirect outside quotes
    char q = 0;
    char* redir = NULL;
    bool append = false;
    for(char* p = s; *p; p++) {
        if(q) {
            if(*p == q) q = 0;
        } else if(*p == '"' || *p == '\'') {
            q = *p;
        } else if(*p == '>') {
            redir = p;
            break;
        }
    }
    char path[PATH_LEN] = {0};
    if(redir) {
        *redir++ = 0;
        if(*redir == '>') {
            append = true;
            redir++;
        }
        while(*redir == ' ')
            redir++;
        char* e = redir + strlen(redir);
        while(e > redir && e[-1] == ' ')
            *--e = 0;
        if(!*redir) {
            term_write("syntax error near >");
            return;
        }
        path_resolve(redir, path, sizeof(path));
    }

    char* argv[ARGV_MAX];
    int argc = tokenize(s, argv);
    if(argc == 0) return;

    File* f = NULL;
    if(path[0]) {
        f = storage_file_alloc(T->storage);
        if(!storage_file_open(f, path, FSAM_WRITE, append ? FSOM_OPEN_APPEND : FSOM_CREATE_ALWAYS)) {
            term_printf("cannot write %s", path);
            storage_file_free(f);
            return;
        }
        T->redirect = f;
    }
    exec_argv(argc, argv);
    if(f) {
        furi_mutex_acquire(T->mutex, FuriWaitForever);
        T->redirect = NULL;
        furi_mutex_release(T->mutex);
        storage_file_close(f);
        storage_file_free(f);
    }
}

static void exec_line(const char* line) {
    char buf[IN_MAX + 1];
    strlcpy(buf, line, sizeof(buf));
    char* start = buf;
    char q = 0;
    for(char* p = buf;; p++) {
        if(q) {
            if(*p == q) q = 0;
            if(*p) continue;
        }
        if(*p == '"' || *p == '\'') {
            q = *p;
            continue;
        }
        if(*p == ';' || *p == 0) {
            bool end = *p == 0;
            *p = 0;
            exec_one(start);
            if(end || T->abort || !T->running) break;
            start = p + 1;
        }
    }
}

static void run_command(const char* line) {
    T->abort = false;
    T->busy = true;
    term_update();
    exec_line(line);
    T->busy = false;
    T->interactive = false;
    T->pending = false;
    if(T->abort) term_write("^C");
    T->abort = false;
    term_update();
}

/* ------------------------------------------------------------------ */
/* Tab completion                                                      */
/* ------------------------------------------------------------------ */

static size_t common_prefix(const char* a, const char* b) {
    size_t i = 0;
    while(a[i] && a[i] == b[i])
        i++;
    return i;
}

static void kbd_tab(void) {
    char* word = strrchr(T->input, ' ');
    word = word ? word + 1 : T->input;
    bool first = (word == T->input);
    size_t wlen = strlen(word);
    char best[128] = {0};
    int matches = 0;
    bool best_dir = false;
    char shown[COLS_MAX * 4] = {0};

    if(first) {
        for(int i = 0; i < CMD_COUNT; i++) {
            if(strncmp(CMDS[i].name, word, wlen) != 0) continue;
            if(matches++ == 0)
                strlcpy(best, CMDS[i].name, sizeof(best));
            else
                best[common_prefix(best, CMDS[i].name)] = 0;
            strlcat(shown, CMDS[i].name, sizeof(shown));
            strlcat(shown, " ", sizeof(shown));
        }
    } else {
        char dirpart[PATH_LEN] = ".";
        const char* prefix = word;
        const char* slash = strrchr(word, '/');
        if(slash) {
            size_t dl = slash - word;
            if(dl == 0)
                strlcpy(dirpart, "/", sizeof(dirpart));
            else {
                memcpy(dirpart, word, dl);
                dirpart[dl] = 0;
            }
            prefix = slash + 1;
        }
        size_t plen = strlen(prefix);
        char dir[PATH_LEN];
        path_resolve(dirpart, dir, sizeof(dir));
        File* d = storage_file_alloc(T->storage);
        if(storage_dir_open(d, dir)) {
            FileInfo fi;
            char name[128];
            while(storage_dir_read(d, &fi, name, sizeof(name))) {
                if(strncmp(name, prefix, plen) != 0) continue;
                if(matches++ == 0) {
                    strlcpy(best, name, sizeof(best));
                    best_dir = fi.flags & FSF_DIRECTORY;
                } else {
                    best[common_prefix(best, name)] = 0;
                }
                strlcat(shown, name, sizeof(shown));
                strlcat(shown, " ", sizeof(shown));
            }
        }
        storage_dir_close(d);
        storage_file_free(d);
        wlen = plen;
    }

    if(matches == 0) return;
    // append the missing part of the completion
    for(size_t i = wlen; best[i]; i++)
        input_add(best[i]);
    if(matches == 1)
        input_add(first ? ' ' : (best_dir ? '/' : ' '));
    else
        term_write(shown);
}

/* ------------------------------------------------------------------ */
/* Input handling                                                      */
/* ------------------------------------------------------------------ */

static void kbd_move(int dr, int dc) {
    if(dr) {
        T->krow = (T->krow + (KB_ROWS + 1) + dr) % (KB_ROWS + 1);
        if(T->krow < KB_ROWS) {
            int len = kb_row_len(T->krow);
            if(T->kcol >= len) T->kcol = len - 1;
        } else {
            T->kcol = sk_start(sk_at(T->kcol));
        }
    }
    if(dc) {
        if(T->krow < KB_ROWS) {
            int len = kb_row_len(T->krow);
            T->kcol = (T->kcol + len + dc) % len;
        } else {
            int k = (sk_at(T->kcol) + SkCount + dc) % SkCount;
            T->kcol = sk_start(k);
        }
    }
}

// Returns ActExec when Enter was pressed and the line is ready in exec_buf.
static Action kbd_press(bool lng) {
    if(T->krow < KB_ROWS) {
        char c = KB[T->klayer][T->krow][T->kcol];
        if(lng && islower((unsigned char)c)) c = toupper((unsigned char)c);
        input_add(c);
        return ActNone;
    }
    switch(sk_at(T->kcol)) {
    case SkShift:
        T->klayer = T->klayer == 1 ? 0 : 1;
        break;
    case SkSym:
        T->klayer = T->klayer == 2 ? 0 : 2;
        break;
    case SkSpace:
        input_add(' ');
        break;
    case SkTab:
        kbd_tab();
        break;
    case SkDel:
        if(lng) {
            input_set("");
        } else if(T->in_len) {
            T->input[--T->in_len] = 0;
        }
        break;
    case SkEnter:
        strlcpy(T->exec_buf, T->input, sizeof(T->exec_buf));
        input_set("");
        T->mode = ModeTerm;
        return ActExec;
    }
    return ActNone;
}

static Action handle_event(InputEvent* ev) {
    Action act = ActNone;
    bool shortish = ev->type == InputTypeShort || ev->type == InputTypeRepeat;
    furi_mutex_acquire(T->mutex, FuriWaitForever);

    if(T->mode == ModeKbd) {
        switch(ev->key) {
        case InputKeyUp:
            if(ev->type == InputTypeShort)
                kbd_move(-1, 0);
            else if(ev->type == InputTypeLong)
                hist_prev();
            break;
        case InputKeyDown:
            if(ev->type == InputTypeShort)
                kbd_move(1, 0);
            else if(ev->type == InputTypeLong)
                hist_next();
            break;
        case InputKeyLeft:
            if(shortish) kbd_move(0, -1);
            break;
        case InputKeyRight:
            if(shortish) kbd_move(0, 1);
            break;
        case InputKeyOk:
            if(ev->type == InputTypeShort)
                act = kbd_press(false);
            else if(ev->type == InputTypeLong)
                act = kbd_press(true);
            else if(
                ev->type == InputTypeRepeat && T->krow == KB_SPECIAL_ROW &&
                sk_at(T->kcol) == SkDel)
                act = kbd_press(false);
            break;
        case InputKeyBack:
            if(ev->type == InputTypeShort)
                T->mode = ModeTerm;
            else if(ev->type == InputTypeLong)
                input_set("");
            break;
        default:
            break;
        }
        if(act == ActExec && T->busy) {
            // a running command (uart) takes the typed line
            strlcpy(T->pending_buf, T->exec_buf, sizeof(T->pending_buf));
            T->pending = true;
            act = ActNone;
        }
    } else if(T->mode == ModeMenu) {
        if(ev->key == InputKeyUp && shortish) {
            T->menu_idx = (T->menu_idx + MENU_COUNT - 1) % MENU_COUNT;
        } else if(ev->key == InputKeyDown && shortish) {
            T->menu_idx = (T->menu_idx + 1) % MENU_COUNT;
        } else if(ev->key == InputKeyOk && ev->type == InputTypeShort) {
            const MenuItem* m = &MENU[T->menu_idx];
            if(m->run) {
                strlcpy(T->exec_buf, m->cmd, sizeof(T->exec_buf));
                T->mode = ModeTerm;
                act = ActExec;
            } else {
                input_set(m->cmd);
                T->mode = ModeKbd;
            }
        } else if(ev->key == InputKeyRight && ev->type == InputTypeShort) {
            input_set(MENU[T->menu_idx].cmd);
            T->mode = ModeKbd;
        } else if(ev->key == InputKeyBack && ev->type == InputTypeShort) {
            T->mode = ModeTerm;
        }
    } else {
        int rows = 64 / term_lh() - 1;
        int maxs = T->count > rows ? T->count - rows : 0;
        switch(ev->key) {
        case InputKeyUp:
            if(shortish && T->scroll < maxs) T->scroll++;
            if(ev->type == InputTypeLong) T->scroll = maxs;
            break;
        case InputKeyDown:
            if(shortish && T->scroll > 0) T->scroll--;
            if(ev->type == InputTypeLong) T->scroll = 0;
            break;
        case InputKeyOk:
            if(T->busy) {
                if(ev->type == InputTypeShort && T->interactive) T->mode = ModeKbd;
            } else if(ev->type == InputTypeShort) {
                T->mode = ModeKbd;
            } else if(ev->type == InputTypeLong && T->hist_count) {
                strlcpy(T->exec_buf, T->hist[T->hist_count - 1], sizeof(T->exec_buf));
                act = ActExec;
            }
            break;
        case InputKeyLeft:
            if(!T->busy && ev->type == InputTypeShort) {
                if(T->in_len == 0) hist_prev();
                T->mode = ModeKbd;
            }
            break;
        case InputKeyRight:
            if(!T->busy && ev->type == InputTypeShort) T->mode = ModeMenu;
            break;
        case InputKeyBack:
            if(ev->type != InputTypeShort) break;
            if(T->busy) {
                T->abort = true;
            } else if(T->status_until > furi_get_tick() && T->back_tick) {
                act = ActExit;
            } else {
                T->back_tick = furi_get_tick();
                term_status("press Back again to exit", 2000);
            }
            break;
        default:
            break;
        }
    }
    furi_mutex_release(T->mutex);
    term_update();
    return act;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int32_t flip_terminal_app(void* p) {
    UNUSED(p);
    T = malloc(sizeof(Term));
    memset(T, 0, sizeof(Term));
    T->mutex = furi_mutex_alloc(FuriMutexTypeRecursive);
    T->queue = furi_message_queue_alloc(16, sizeof(InputEvent));
    T->storage = furi_record_open(RECORD_STORAGE);
    strlcpy(T->cwd, "/ext", sizeof(T->cwd));
    T->running = true;

    T->vp = view_port_alloc();
    view_port_draw_callback_set(T->vp, draw_cb, NULL);
    view_port_input_callback_set(T->vp, input_cb, T->queue);
    T->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(T->gui, T->vp, GuiLayerFullscreen);

    hist_load();
    term_write("Flipper Terminal 1.0");
    term_write("OK=keyboard >=menu <=history");
    term_write("type 'help' for commands");
    if(storage_file_exists(T->storage, PROFILE_FILE)) run_command("sh " PROFILE_FILE);

    while(T->running) {
        InputEvent ev;
        if(furi_message_queue_get(T->queue, &ev, 200) == FuriStatusOk) {
            Action act = handle_event(&ev);
            if(act == ActExit) break;
            if(act == ActExec) {
                char line[IN_MAX + 1];
                strlcpy(line, T->exec_buf, sizeof(line));
                hist_add(line);
                const char* name = strrchr(T->cwd, '/');
                name = (name && name[1]) ? name + 1 : T->cwd;
                term_printf("%s$ %s", name, line);
                run_command(line);
            }
        } else if(T->status && furi_get_tick() >= T->status_until) {
            T->status = NULL;
            T->back_tick = 0;
            term_update();
        }
    }

    hist_save();
    // stop PWM timers we may have left running
    if(furi_hal_pwm_is_running(FuriHalPwmOutputIdTim1PA7))
        furi_hal_pwm_stop(FuriHalPwmOutputIdTim1PA7);
    if(furi_hal_pwm_is_running(FuriHalPwmOutputIdLptim2PA4))
        furi_hal_pwm_stop(FuriHalPwmOutputIdLptim2PA4);
    if(T->rfid_on) {
        furi_hal_rfid_tim_read_stop();
        furi_hal_rfid_pins_reset();
    }
    furi_hal_light_set(LightRed | LightGreen | LightBlue, 0);

    gui_remove_view_port(T->gui, T->vp);
    view_port_free(T->vp);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_STORAGE);
    furi_message_queue_free(T->queue);
    furi_mutex_free(T->mutex);
    free(T);
    T = NULL;
    return 0;
}
