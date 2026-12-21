/*
 * Morse Course - learn Morse code on Flipper Zero, from E and T to phrases.
 *
 * Every lesson has four steps: Learn (see and hear), Listen (pick what you
 * heard with the arrows), Key (tap it yourself) and Exam. Passing the exam
 * with 80% opens the next lesson. Mistakes feed the "Weak letters" drill.
 */

#include <furi.h>
#include <furi_hal.h>

#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_DIR EXT_PATH("apps_data/morse_course")
#define SAVE_FILE EXT_PATH("apps_data/morse_course/save.bin")
#define SAVE_MAGIC 0x4D525331UL
#define TICK_MS 10
#define CODE_MAX 8
#define WEAK_MAX 9

/* ---------- alphabet ---------- */

typedef struct {
    char ch;
    const char* code;
    uint8_t glyph[5]; /* 5x7 columns, bit 0 = top */
} Sign;

static const Sign signs[] = {
    {'A', ".-", {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'B', "-...", {0x7F, 0x49, 0x49, 0x49, 0x36}},
    {'C', "-.-.", {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {'D', "-..", {0x7F, 0x41, 0x41, 0x22, 0x1C}},
    {'E', ".", {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', "..-.", {0x7F, 0x09, 0x09, 0x09, 0x01}},
    {'G', "--.", {0x3E, 0x41, 0x49, 0x49, 0x7A}},
    {'H', "....", {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'I', "..", {0x00, 0x41, 0x7F, 0x41, 0x00}},
    {'J', ".---", {0x20, 0x40, 0x41, 0x3F, 0x01}},
    {'K', "-.-", {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'L', ".-..", {0x7F, 0x40, 0x40, 0x40, 0x40}},
    {'M', "--", {0x7F, 0x02, 0x0C, 0x02, 0x7F}},
    {'N', "-.", {0x7F, 0x04, 0x08, 0x10, 0x7F}},
    {'O', "---", {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'P', ".--.", {0x7F, 0x09, 0x09, 0x09, 0x06}},
    {'Q', "--.-", {0x3E, 0x41, 0x51, 0x21, 0x5E}},
    {'R', ".-.", {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'S', "...", {0x46, 0x49, 0x49, 0x49, 0x31}},
    {'T', "-", {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'U', "..-", {0x3F, 0x40, 0x40, 0x40, 0x3F}},
    {'V', "...-", {0x1F, 0x20, 0x40, 0x20, 0x1F}},
    {'W', ".--", {0x3F, 0x40, 0x38, 0x40, 0x3F}},
    {'X', "-..-", {0x63, 0x14, 0x08, 0x14, 0x63}},
    {'Y', "-.--", {0x07, 0x08, 0x70, 0x08, 0x07}},
    {'Z', "--..", {0x61, 0x51, 0x49, 0x45, 0x43}},
    {'1', ".----", {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', "..---", {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', "...--", {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', "....-", {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', ".....", {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', "-....", {0x3C, 0x4A, 0x49, 0x49, 0x30}},
    {'7', "--...", {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', "---..", {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', "----.", {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {'0', "-----", {0x3E, 0x51, 0x49, 0x45, 0x3E}},
    {'.', ".-.-.-", {0x00, 0x60, 0x60, 0x00, 0x00}},
    {',', "--..--", {0x00, 0x50, 0x30, 0x00, 0x00}},
    {'?', "..--..", {0x02, 0x01, 0x51, 0x09, 0x06}},
    {'/', "-..-.", {0x20, 0x10, 0x08, 0x04, 0x02}},
};
#define SIGN_COUNT ((int)COUNT_OF(signs))

static int sign_index(char ch) {
    for(int i = 0; i < SIGN_COUNT; i++) {
        if(signs[i].ch == ch) return i;
    }
    return -1;
}

static const char* sign_code(char ch) {
    int i = sign_index(ch);
    return i < 0 ? "" : signs[i].code;
}

static char sign_decode(const char* code) {
    for(int i = 0; i < SIGN_COUNT; i++) {
        if(strcmp(signs[i].code, code) == 0) return signs[i].ch;
    }
    return '#';
}

/* ---------- course ---------- */

typedef struct {
    const char* title;
    const char* chars; /* new signs, NULL for word lessons */
    const char* const* words;
    uint8_t word_count;
} Lesson;

static const char* const w_short[] =
    {"TEA", "SUN", "MAP", "CAT", "DOG", "RED", "KEY", "SKY", "BOX", "ICE", "FOX", "NET"};
static const char* const w_radio[] =
    {"SOS", "CQ", "DE", "QTH", "QSL", "QRZ", "73", "88", "OK", "TNX", "QRM", "RST"};
static const char* const w_phrase[] = {
    "HI MAX",
    "GOOD DAY",
    "CQ CQ DE",
    "QTH UMAN",
    "TNX 73",
    "SEE YOU",
    "I AM OK",
    "SOS SOS",
};

static const Lesson lessons[] = {
    {"First: E T", "ET", NULL, 0},
    {"I M A N", "IMAN", NULL, 0},
    {"S and O", "SO", NULL, 0},
    {"U R W D", "URWD", NULL, 0},
    {"K G H V", "KGHV", NULL, 0},
    {"F L P J", "FLPJ", NULL, 0},
    {"B X C Y", "BXCY", NULL, 0},
    {"Z and Q", "ZQ", NULL, 0},
    {"Digits 1-5", "12345", NULL, 0},
    {"Digits 6-0", "67890", NULL, 0},
    {"Punctuation", ".,?/", NULL, 0},
    {"Short words", NULL, w_short, COUNT_OF(w_short)},
    {"Radio codes", NULL, w_radio, COUNT_OF(w_radio)},
    {"Phrases", NULL, w_phrase, COUNT_OF(w_phrase)},
    {"Final exam", NULL, NULL, 0},
};
#define LESSON_COUNT ((int)COUNT_OF(lessons))
#define FINAL_LESSON (LESSON_COUNT - 1)

/* ---------- settings ---------- */

static const uint8_t wpm_tab[] = {8, 10, 12, 15, 18, 20, 25};
static const uint16_t tone_tab[] = {450, 550, 600, 700, 800};
static const uint16_t dash_ms[] = {260, 200, 150}; /* press longer than this = dash */
static const uint16_t gap_ms[] = {1000, 700, 450}; /* pause that ends a letter */
static const char* const key_speed_name[] = {"Slow", "Normal", "Fast"};

typedef struct {
    uint32_t magic;
    uint8_t wpm;
    uint8_t tone;
    uint8_t sound;
    uint8_t vibro;
    uint8_t led;
    uint8_t wide_gaps;
    uint8_t paddle;
    uint8_t key_speed;
    uint8_t unlock_all;
    uint8_t stars[16];
    uint8_t weak[48];
} Save;

typedef enum {
    ScrMenu,
    ScrCourse,
    ScrLesson,
    ScrLearn,
    ScrListen,
    ScrKey,
    ScrResult,
    ScrFree,
    ScrTable,
    ScrSettings,
    ScrMessage,
} Screen;

typedef enum {
    ModeListen,
    ModeKey,
    ModeExam,
    ModeWeak,
} Mode;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    NotificationApp* notif;
    Save save;

    Screen screen;
    bool running;
    bool dirty;
    int menu_idx;
    int course_idx;
    int step_idx;
    int learn_idx;
    int table_top;
    int set_idx;

    /* playback */
    char pb_text[16];
    int pb_char;
    int pb_elem;
    bool pb_active;
    bool pb_on;
    uint32_t pb_next;

    /* keying */
    char code[CODE_MAX + 1];
    int code_len;
    bool key_down;
    uint32_t key_t0;
    uint32_t key_t1;
    bool tone_on;

    /* exercise */
    Mode mode;
    int q_num;
    int q_total;
    int score;
    char target[16];
    char last_target[16];
    int pos; /* letter being keyed inside target */
    bool is_listen;
    char options[4][16];
    int option_count;
    int chosen;
    bool answered;
    bool answer_ok;
    bool hinted;
    char got; /* last wrong decoded letter */

    char free_text[64];
} Morse;

/* ---------- storage ---------- */

static void save_defaults(Save* s) {
    memset(s, 0, sizeof(Save));
    s->magic = SAVE_MAGIC;
    s->wpm = 2;
    s->tone = 2;
    s->sound = 1;
    s->led = 1;
    s->wide_gaps = 1;
}

static void save_load(Morse* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    Save tmp;
    save_defaults(&app->save);
    if(storage_file_open(file, SAVE_FILE, FSAM_READ, FSOM_OPEN_EXISTING)) {
        if(storage_file_read(file, &tmp, sizeof(tmp)) == sizeof(tmp) && tmp.magic == SAVE_MAGIC &&
           tmp.wpm < COUNT_OF(wpm_tab) && tmp.tone < COUNT_OF(tone_tab) &&
           tmp.key_speed < COUNT_OF(dash_ms)) {
            app->save = tmp;
        }
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void save_store(Morse* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, EXT_PATH("apps_data"));
    storage_common_mkdir(storage, APP_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, SAVE_FILE, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(file, &app->save, sizeof(Save));
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static bool lesson_open(Morse* app, int i) {
    return i == 0 || app->save.unlock_all || app->save.stars[i - 1] > 0;
}

/* ---------- signal: sound, LED, vibro ---------- */

static void signal_set(Morse* app, bool on) {
    if(on == app->tone_on) return;
    app->tone_on = on;
    if(on) {
        if(app->save.sound && furi_hal_speaker_acquire(20)) {
            furi_hal_speaker_start((float)tone_tab[app->save.tone], 0.8f);
        }
        if(app->save.led) furi_hal_light_set(LightGreen, 0xFF);
        if(app->save.vibro) furi_hal_vibro_on(true);
    } else {
        if(furi_hal_speaker_is_mine()) {
            furi_hal_speaker_stop();
            furi_hal_speaker_release();
        }
        furi_hal_light_set(LightGreen, 0);
        furi_hal_vibro_on(false);
    }
}

static void play_stop(Morse* app) {
    app->pb_active = false;
    app->pb_on = false;
    signal_set(app, false);
}

static void play_start(Morse* app, const char* text) {
    play_stop(app);
    snprintf(app->pb_text, sizeof(app->pb_text), "%s", text);
    app->pb_char = 0;
    app->pb_elem = 0;
    app->pb_active = true;
    app->pb_next = furi_get_tick() + furi_ms_to_ticks(300);
}

static void play_char(Morse* app, char ch) {
    char s[2] = {ch, 0};
    play_start(app, s);
}

static void play_tick(Morse* app, uint32_t now) {
    if(!app->pb_active || (int32_t)(now - app->pb_next) < 0) return;
    uint32_t unit = 1200U / wpm_tab[app->save.wpm];
    uint32_t gap = app->save.wide_gaps ? 2 : 1;
    app->dirty = true;
    if(app->pb_on) {
        app->pb_on = false;
        signal_set(app, false);
        app->pb_elem++;
        if(sign_code(app->pb_text[app->pb_char])[app->pb_elem]) {
            app->pb_next = now + furi_ms_to_ticks(unit);
        } else {
            app->pb_elem = 0;
            app->pb_char++;
            uint32_t units = 3;
            if(app->pb_text[app->pb_char] == ' ') {
                app->pb_char++;
                units = 7;
            }
            if(!app->pb_text[app->pb_char]) app->pb_active = false;
            app->pb_next = now + furi_ms_to_ticks(units * unit * gap);
        }
    } else {
        char el = sign_code(app->pb_text[app->pb_char])[app->pb_elem];
        if(!el) {
            app->pb_active = false;
            return;
        }
        app->pb_on = true;
        signal_set(app, true);
        app->pb_next = now + furi_ms_to_ticks(el == '-' ? 3 * unit : unit);
    }
}

/* ---------- exercises ---------- */

static uint32_t rnd(uint32_t n) {
    return n ? furi_hal_random_get() % n : 0;
}

/* all signs taught up to and including the lesson */
static int lesson_pool(int lesson, char* out, int max) {
    int n = 0;
    for(int i = 0; i <= lesson && i < LESSON_COUNT; i++) {
        const char* c = lessons[i].chars;
        while(c && *c && n < max) {
            out[n++] = *c++;
        }
    }
    return n;
}

static int weak_total(Morse* app) {
    int n = 0;
    for(int i = 0; i < SIGN_COUNT; i++)
        n += app->save.weak[i];
    return n;
}

static char weak_pick(Morse* app) {
    int total = weak_total(app);
    int r = (int)rnd((uint32_t)total);
    for(int i = 0; i < SIGN_COUNT; i++) {
        r -= app->save.weak[i];
        if(r < 0) return signs[i].ch;
    }
    return signs[rnd((uint32_t)SIGN_COUNT)].ch;
}

static void make_target(Morse* app, char* out, size_t size) {
    int li = app->course_idx;
    const Lesson* l = &lessons[li];
    if(app->mode == ModeWeak) {
        snprintf(out, size, "%c", weak_total(app) ? weak_pick(app) : app->last_target[0]);
        return;
    }
    if(li == FINAL_LESSON && rnd(3) == 0) {
        l = &lessons[11 + rnd(3)];
    }
    if(l->words) {
        snprintf(out, size, "%s", l->words[rnd(l->word_count)]);
        return;
    }
    char pool[48];
    int n = lesson_pool(li, pool, sizeof(pool));
    char ch;
    if(l->chars && rnd(10) < 7) {
        ch = l->chars[rnd(strlen(l->chars))];
    } else {
        ch = pool[rnd((uint32_t)n)];
    }
    snprintf(out, size, "%c", ch);
}

static void make_options(Morse* app) {
    char pool[48];
    int li = app->mode == ModeWeak ? FINAL_LESSON : app->course_idx;
    int pool_n = lesson_pool(li, pool, sizeof(pool));
    bool word = strlen(app->target) > 1;
    int want = 4;
    if(!word && pool_n < want) want = pool_n;

    snprintf(app->options[0], 16, "%s", app->target);
    int n = 1;
    for(int guard = 0; n < want && guard < 300; guard++) {
        char cand[16];
        if(word) {
            const Lesson* l = &lessons[11 + rnd(3)];
            if(app->course_idx != FINAL_LESSON) l = &lessons[app->course_idx];
            snprintf(cand, sizeof(cand), "%s", l->words[rnd(l->word_count)]);
        } else {
            snprintf(cand, sizeof(cand), "%c", pool[rnd((uint32_t)pool_n)]);
        }
        bool dup = false;
        for(int i = 0; i < n; i++)
            if(strcmp(app->options[i], cand) == 0) dup = true;
        if(!dup) snprintf(app->options[n++], 16, "%s", cand);
    }
    app->option_count = n;
    for(int i = n - 1; i > 0; i--) {
        int j = (int)rnd((uint32_t)i + 1);
        char t[16];
        memcpy(t, app->options[i], 16);
        memcpy(app->options[i], app->options[j], 16);
        memcpy(app->options[j], t, 16);
    }
}

static void keying_reset(Morse* app) {
    app->code_len = 0;
    app->code[0] = 0;
    app->key_down = false;
}

static void next_question(Morse* app) {
    for(int guard = 0; guard < 2; guard++) {
        make_target(app, app->target, sizeof(app->target));
        if(strcmp(app->target, app->last_target) != 0) break;
    }
    memcpy(app->last_target, app->target, sizeof(app->target));
    app->answered = false;
    app->hinted = false;
    app->pos = 0;
    app->chosen = -1;
    app->got = 0;
    keying_reset(app);
    if(app->mode == ModeListen) {
        app->is_listen = true;
    } else if(app->mode == ModeKey) {
        app->is_listen = false;
    } else {
        app->is_listen = rnd(2) == 0;
    }
    if(app->is_listen) {
        app->screen = ScrListen;
        make_options(app);
        play_start(app, app->target);
    } else {
        app->screen = ScrKey;
        play_stop(app);
    }
}

static void start_exercise(Morse* app, Mode mode) {
    app->mode = mode;
    app->q_num = 0;
    app->score = 0;
    app->last_target[0] = 0;
    app->q_total = 10;
    if(mode == ModeExam) app->q_total = app->course_idx == FINAL_LESSON ? 25 : 15;
    if(lessons[app->course_idx].words == w_phrase && mode != ModeWeak) app->q_total = 8;
    next_question(app);
}

static void weak_note(Morse* app, char ch, bool ok) {
    int i = sign_index(ch);
    if(i < 0) return;
    if(ok) {
        if(app->save.weak[i] && app->mode == ModeWeak) app->save.weak[i]--;
    } else if(app->save.weak[i] < WEAK_MAX) {
        app->save.weak[i]++;
    }
}

static void answer(Morse* app, bool ok) {
    app->answered = true;
    app->answer_ok = ok;
    if(ok) app->score++;
    notification_message(app->notif, ok ? &sequence_blink_green_100 : &sequence_blink_red_100);
    if(!ok && !app->save.vibro) notification_message(app->notif, &sequence_single_vibro);
    app->dirty = true;
}

static void finish_exercise(Morse* app) {
    if(app->mode == ModeExam) {
        int pct = app->score * 100 / app->q_total;
        uint8_t stars = pct >= 100 ? 3 : pct >= 90 ? 2 : pct >= 80 ? 1 : 0;
        if(stars > app->save.stars[app->course_idx]) app->save.stars[app->course_idx] = stars;
        if(stars) notification_message(app->notif, &sequence_success);
    }
    save_store(app);
    play_stop(app);
    app->screen = ScrResult;
}

static void advance(Morse* app) {
    app->q_num++;
    if(app->q_num >= app->q_total || (app->mode == ModeWeak && !weak_total(app))) {
        app->q_total = app->q_num;
        finish_exercise(app);
    } else {
        next_question(app);
    }
}

/* a letter was fully keyed */
static void letter_done(Morse* app) {
    char ch = sign_decode(app->code);
    keying_reset(app);
    app->dirty = true;
    if(app->screen == ScrFree) {
        size_t n = strlen(app->free_text);
        if(n + 1 >= sizeof(app->free_text)) {
            memmove(app->free_text, app->free_text + 1, n);
            n--;
        }
        app->free_text[n] = ch;
        app->free_text[n + 1] = 0;
        return;
    }
    if(app->screen != ScrKey || app->answered) return;
    char need = app->target[app->pos];
    weak_note(app, need, ch == need);
    if(ch != need) {
        app->got = ch;
        answer(app, false);
        play_char(app, need);
        return;
    }
    app->pos++;
    if(app->target[app->pos] == ' ') app->pos++;
    if(!app->target[app->pos]) {
        answer(app, !app->hinted);
    }
}

static void add_element(Morse* app, char el) {
    if(app->code_len < CODE_MAX) {
        app->code[app->code_len++] = el;
        app->code[app->code_len] = 0;
    }
    app->key_t1 = furi_get_tick();
    app->dirty = true;
}

static void keying_tick(Morse* app, uint32_t now) {
    if(app->key_down || !app->code_len) return;
    if(app->screen != ScrKey && app->screen != ScrFree) return;
    if(now - app->key_t1 >= furi_ms_to_ticks(gap_ms[app->save.key_speed])) letter_done(app);
}

/* returns true if the event was used as a Morse key */
static bool keying_input(Morse* app, const InputEvent* in) {
    if(!app->save.paddle) {
        if(in->key != InputKeyOk) return false;
        if(in->type == InputTypePress) {
            play_stop(app);
            app->key_down = true;
            app->key_t0 = furi_get_tick();
            signal_set(app, true);
        } else if(in->type == InputTypeRelease && app->key_down) {
            app->key_down = false;
            signal_set(app, false);
            uint32_t held = furi_get_tick() - app->key_t0;
            add_element(
                app, held >= furi_ms_to_ticks(dash_ms[app->save.key_speed]) ? '-' : '.');
        }
        app->dirty = true;
        return true;
    }
    if(in->key == InputKeyOk) {
        if(in->type == InputTypeShort && app->code_len) letter_done(app);
        return true;
    }
    if(in->key != InputKeyLeft && in->key != InputKeyRight) return false;
    if(in->type == InputTypePress) {
        play_stop(app);
        add_element(app, in->key == InputKeyLeft ? '.' : '-');
        /* short beep of the element */
        uint32_t unit = 1200U / wpm_tab[app->save.wpm];
        signal_set(app, true);
        furi_delay_ms(in->key == InputKeyLeft ? unit : 3 * unit);
        signal_set(app, false);
        app->key_t1 = furi_get_tick();
    }
    return true;
}

/* ---------- drawing ---------- */

static void draw_glyph(Canvas* c, int x, int y, char ch, int scale) {
    int i = sign_index(ch);
    if(i < 0) return;
    for(int col = 0; col < 5; col++) {
        for(int row = 0; row < 7; row++) {
            if(signs[i].glyph[col] & (1 << row)) {
                canvas_draw_box(c, x + col * scale, y + row * scale, scale, scale);
            }
        }
    }
}

/* dots and dashes centred at cx; hi = element currently sounding */
static void draw_code(Canvas* c, int cx, int y, const char* code, int hi) {
    int w = 0;
    for(const char* p = code; *p; p++)
        w += (*p == '-' ? 13 : 5) + 3;
    int x = cx - (w - 3) / 2;
    for(int i = 0; code[i]; i++) {
        int len = code[i] == '-' ? 13 : 5;
        canvas_draw_rbox(c, x, y, len, 5, 1);
        if(i == hi) canvas_draw_rframe(c, x - 2, y - 2, len + 4, 9, 2);
        x += len + 3;
    }
}

static void draw_header(Canvas* c, const char* title, const char* right) {
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 1, 9, title);
    if(right) {
        canvas_set_font(c, FontSecondary);
        canvas_draw_str_aligned(c, 127, 9, AlignRight, AlignBottom, right);
    }
    canvas_draw_line(c, 0, 11, 127, 11);
}

static void draw_list(Canvas* c, int y0, int rows, int count, int sel, const char** labels) {
    int first = sel >= rows ? sel - rows + 1 : 0;
    canvas_set_font(c, FontSecondary);
    for(int r = 0; r < rows && first + r < count; r++) {
        int i = first + r;
        int y = y0 + r * 10;
        if(i == sel) {
            canvas_draw_rbox(c, 0, y, 124, 10, 2);
            canvas_set_color(c, ColorWhite);
        }
        canvas_draw_str(c, 4, y + 8, labels[i]);
        canvas_set_color(c, ColorBlack);
    }
    if(count > rows) elements_scrollbar_pos(c, 127, y0, rows * 10, sel, count);
}

static void draw_menu(Canvas* c, Morse* app) {
    static const char* items[] = {
        "Course", "Weak letters", "Free keying", "Code table", "Settings"};
    int stars = 0;
    for(int i = 0; i < LESSON_COUNT; i++)
        stars += app->save.stars[i];
    char buf[24];
    snprintf(buf, sizeof(buf), "%d/%d *", stars, LESSON_COUNT * 3);
    draw_header(c, "Morse Course", buf);
    draw_list(c, 13, 5, 5, app->menu_idx, items);
}

static void draw_course(Canvas* c, Morse* app) {
    draw_header(c, "Lessons", "OK: open");
    int first = app->course_idx >= 5 ? app->course_idx - 4 : 0;
    canvas_set_font(c, FontSecondary);
    for(int r = 0; r < 5; r++) {
        int i = first + r;
        int y = 13 + r * 10;
        if(i == app->course_idx) {
            canvas_draw_rbox(c, 0, y, 124, 10, 2);
            canvas_set_color(c, ColorWhite);
        }
        char buf[32];
        snprintf(buf, sizeof(buf), "%d. %s", i + 1, lessons[i].title);
        canvas_draw_str(c, 4, y + 8, buf);
        if(!lesson_open(app, i)) {
            canvas_draw_str(c, 100, y + 8, "lock");
        } else {
            for(int s = 0; s < app->save.stars[i]; s++)
                canvas_draw_str(c, 102 + s * 7, y + 9, "*");
        }
        canvas_set_color(c, ColorBlack);
    }
    elements_scrollbar_pos(c, 127, 13, 50, app->course_idx, LESSON_COUNT);
}

static void draw_lesson(Canvas* c, Morse* app) {
    static const char* steps[] = {
        "1. Learn", "2. Listen", "3. Key it", "4. Exam (80% to pass)"};
    draw_header(c, lessons[app->course_idx].title, NULL);
    draw_list(c, 16, 4, 4, app->step_idx, steps);
}

static int learn_count(Morse* app) {
    const Lesson* l = &lessons[app->course_idx];
    if(l->words) return l->word_count;
    if(l->chars) return (int)strlen(l->chars);
    return SIGN_COUNT;
}

static void learn_item(Morse* app, char* out, size_t size) {
    const Lesson* l = &lessons[app->course_idx];
    if(l->words) {
        snprintf(out, size, "%s", l->words[app->learn_idx]);
    } else if(l->chars) {
        snprintf(out, size, "%c", l->chars[app->learn_idx]);
    } else {
        snprintf(out, size, "%c", signs[app->learn_idx].ch);
    }
}

static void draw_learn(Canvas* c, Morse* app) {
    char item[16], right[24];
    learn_item(app, item, sizeof(item));
    snprintf(right, sizeof(right), "%d/%d", app->learn_idx + 1, learn_count(app));
    draw_header(c, "Learn", right);
    if(item[1] == 0) {
        draw_glyph(c, 54, 15, item[0], 4);
        draw_code(c, 64, 46, sign_code(item[0]), app->pb_on ? app->pb_elem : -1);
    } else {
        canvas_set_font(c, FontPrimary);
        canvas_draw_str_aligned(c, 64, 24, AlignCenter, AlignBottom, item);
        int i = app->pb_active ? app->pb_char : 0;
        char ch = app->pb_text[i] && app->pb_active ? app->pb_text[i] : item[0];
        draw_glyph(c, 12, 30, ch, 2);
        draw_code(c, 72, 35, sign_code(ch), app->pb_on ? app->pb_elem : -1);
    }
    canvas_set_font(c, FontSecondary);
    canvas_draw_str(c, 1, 63, "<");
    canvas_draw_str_aligned(c, 64, 64, AlignCenter, AlignBottom, "OK: play");
    canvas_draw_str_aligned(c, 127, 64, AlignRight, AlignBottom, ">");
}

/* options sit where the arrows are: up, left, right, down */
static void draw_listen(Canvas* c, Morse* app) {
    static const uint8_t ox[4] = {64, 26, 102, 64};
    static const uint8_t oy[4] = {19, 34, 34, 49};
    char right[24];
    snprintf(right, sizeof(right), "%d/%d", app->q_num + 1, app->q_total);
    draw_header(c, "What was it?", right);
    canvas_set_font(c, FontPrimary);
    for(int i = 0; i < app->option_count; i++) {
        int x = ox[i], y = oy[i];
        bool good = app->answered && strcmp(app->options[i], app->target) == 0;
        if(good) {
            canvas_draw_rbox(c, x - 25, y - 7, 50, 14, 3);
            canvas_set_color(c, ColorWhite);
        } else {
            canvas_draw_rframe(c, x - 25, y - 7, 50, 14, 3);
            if(app->answered && i == app->chosen) {
                canvas_draw_line(c, x - 23, y, x + 22, y);
            }
        }
        canvas_draw_str_aligned(c, x, y, AlignCenter, AlignCenter, app->options[i]);
        canvas_set_color(c, ColorBlack);
    }
    canvas_set_font(c, FontSecondary);
    if(app->answered) {
        if(strlen(app->target) == 1) {
            draw_code(c, 64, 58, sign_code(app->target[0]), app->pb_on ? app->pb_elem : -1);
        } else {
            canvas_draw_str_aligned(
                c, 64, 64, AlignCenter, AlignBottom, app->answer_ok ? "Right! OK >" : "Wrong. OK >");
        }
    } else {
        canvas_draw_str_aligned(c, 64, 64, AlignCenter, AlignBottom, "OK: replay");
    }
}

static void draw_key(Canvas* c, Morse* app) {
    char right[24];
    snprintf(right, sizeof(right), "%d/%d", app->q_num + 1, app->q_total);
    draw_header(c, "Key this", right);
    size_t len = strlen(app->target);
    if(len == 1) {
        draw_glyph(c, 56, 14, app->target[0], 3);
    } else {
        int x = 65 - (int)len * 6;
        for(int i = 0; i < (int)len; i++) {
            draw_glyph(c, x + i * 12, 16, app->target[i], 2);
            if(i == app->pos && !app->answered) canvas_draw_box(c, x + i * 12, 32, 10, 2);
        }
    }
    char need = app->target[app->pos] ? app->target[app->pos] : app->target[len - 1];
    canvas_set_font(c, FontSecondary);
    if(app->answered) {
        if(app->answer_ok) {
            canvas_draw_str_aligned(c, 64, 46, AlignCenter, AlignBottom, "Right!");
        } else if(app->got) {
            char buf[32];
            if(app->got == '#') {
                snprintf(buf, sizeof(buf), "No such code. Correct:");
            } else {
                snprintf(buf, sizeof(buf), "Got %c. Correct code:", app->got);
            }
            canvas_draw_str_aligned(c, 64, 45, AlignCenter, AlignBottom, buf);
            draw_code(c, 64, 48, sign_code(need), app->pb_on ? app->pb_elem : -1);
        } else {
            canvas_draw_str_aligned(c, 64, 46, AlignCenter, AlignBottom, "Done with a hint");
        }
        canvas_draw_str_aligned(c, 64, 64, AlignCenter, AlignBottom, "Down: next");
    } else {
        if(app->hinted) draw_code(c, 64, 38, sign_code(need), app->pb_on ? app->pb_elem : -1);
        if(app->code_len) draw_code(c, 64, 47, app->code, -1);
        const char* help = app->save.paddle ? "<dot  >dash  OK end" : "OK: short . long -";
        canvas_draw_str(c, 0, 63, help);
        if(app->mode != ModeExam) {
            canvas_draw_str_aligned(c, 127, 64, AlignRight, AlignBottom, "^hint");
        }
    }
}

static void draw_result(Canvas* c, Morse* app) {
    draw_header(c, app->mode == ModeExam ? "Exam result" : "Result", NULL);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d / %d", app->score, app->q_total);
    canvas_set_font(c, FontPrimary);
    canvas_draw_str_aligned(c, 64, 26, AlignCenter, AlignBottom, buf);
    canvas_set_font(c, FontSecondary);
    int pct = app->q_total ? app->score * 100 / app->q_total : 0;
    const char* msg = "Keep practicing";
    if(app->mode == ModeExam) {
        msg = pct >= 80 ? (app->course_idx == FINAL_LESSON ? "Course complete!" :
                                                             "Passed! Next is open") :
                          "Need 80% to pass";
    } else if(pct >= 90 && app->mode != ModeWeak) {
        msg = "Great, try the next step";
    }
    canvas_draw_str_aligned(c, 64, 39, AlignCenter, AlignBottom, msg);
    snprintf(buf, sizeof(buf), "%d%%", pct);
    canvas_draw_str_aligned(c, 64, 49, AlignCenter, AlignBottom, buf);
    elements_button_center(c, "OK");
}

static void draw_free(Canvas* c, Morse* app) {
    draw_header(c, "Free keying", "v: clear");
    canvas_set_font(c, FontPrimary);
    size_t n = strlen(app->free_text);
    char line[17];
    size_t start = n > 32 ? (n - 1) / 16 * 16 - 16 : 0;
    for(int row = 0; row < 2; row++) {
        size_t from = start + (size_t)row * 16;
        if(from >= n) break;
        snprintf(line, sizeof(line), "%.16s", app->free_text + from);
        canvas_draw_str(c, 2, 23 + row * 12, line);
    }
    if(app->code_len) draw_code(c, 64, 44, app->code, -1);
    canvas_set_font(c, FontSecondary);
    canvas_draw_str_aligned(
        c,
        64,
        63,
        AlignCenter,
        AlignBottom,
        app->save.paddle ? "<dot  >dash  ^space" : "OK: key  ^space");
}

static void draw_table(Canvas* c, Morse* app) {
    draw_header(c, "Code table", "OK: play");
    for(int r = 0; r < 5; r++) {
        int i = (app->table_top + r) % SIGN_COUNT;
        int y = 14 + r * 10;
        draw_glyph(c, 6, y, signs[i].ch, 1);
        draw_code(c, 70, y + 1, signs[i].code, -1);
        if(r == 0) canvas_draw_rframe(c, 0, y - 2, 124, 11, 2);
    }
    elements_scrollbar_pos(c, 127, 13, 50, app->table_top, SIGN_COUNT);
}

#define SET_COUNT 10

static void settings_label(Morse* app, int i, char* out, size_t size) {
    const Save* s = &app->save;
    switch(i) {
    case 0:
        snprintf(out, size, "Speed: %u WPM", wpm_tab[s->wpm]);
        break;
    case 1:
        snprintf(out, size, "Pauses: %s", s->wide_gaps ? "wide" : "normal");
        break;
    case 2:
        snprintf(out, size, "Tone: %u Hz", tone_tab[s->tone]);
        break;
    case 3:
        snprintf(out, size, "Sound: %s", s->sound ? "on" : "off");
        break;
    case 4:
        snprintf(out, size, "Vibro: %s", s->vibro ? "on" : "off");
        break;
    case 5:
        snprintf(out, size, "LED: %s", s->led ? "on" : "off");
        break;
    case 6:
        snprintf(out, size, "Key: %s", s->paddle ? "arrows < >" : "OK button");
        break;
    case 7:
        snprintf(out, size, "Keying: %s", key_speed_name[s->key_speed]);
        break;
    case 8:
        snprintf(out, size, "All lessons: %s", s->unlock_all ? "open" : "locked");
        break;
    default:
        snprintf(out, size, "Reset progress (hold OK)");
        break;
    }
}

static void draw_settings(Canvas* c, Morse* app) {
    draw_header(c, "Settings", "< >");
    char text[SET_COUNT][32];
    const char* labels[SET_COUNT];
    for(int i = 0; i < SET_COUNT; i++) {
        settings_label(app, i, text[i], sizeof(text[i]));
        labels[i] = text[i];
    }
    draw_list(c, 13, 5, SET_COUNT, app->set_idx, labels);
}

static void draw_message(Canvas* c) {
    draw_header(c, "Weak letters", NULL);
    canvas_set_font(c, FontSecondary);
    canvas_draw_str_aligned(c, 64, 30, AlignCenter, AlignBottom, "No mistakes to fix yet.");
    canvas_draw_str_aligned(c, 64, 42, AlignCenter, AlignBottom, "Take a lesson first.");
    elements_button_center(c, "OK");
}

static void draw_cb(Canvas* c, void* ctx) {
    Morse* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    canvas_clear(c);
    canvas_set_color(c, ColorBlack);
    switch(app->screen) {
    case ScrMenu:
        draw_menu(c, app);
        break;
    case ScrCourse:
        draw_course(c, app);
        break;
    case ScrLesson:
        draw_lesson(c, app);
        break;
    case ScrLearn:
        draw_learn(c, app);
        break;
    case ScrListen:
        draw_listen(c, app);
        break;
    case ScrKey:
        draw_key(c, app);
        break;
    case ScrResult:
        draw_result(c, app);
        break;
    case ScrFree:
        draw_free(c, app);
        break;
    case ScrTable:
        draw_table(c, app);
        break;
    case ScrSettings:
        draw_settings(c, app);
        break;
    case ScrMessage:
        draw_message(c);
        break;
    }
    furi_mutex_release(app->mutex);
}

/* ---------- input ---------- */

static void learn_play(Morse* app) {
    char item[16];
    learn_item(app, item, sizeof(item));
    play_start(app, item);
}

static void settings_change(Morse* app, int d) {
    Save* s = &app->save;
    switch(app->set_idx) {
    case 0:
        s->wpm = (s->wpm + COUNT_OF(wpm_tab) + d) % COUNT_OF(wpm_tab);
        break;
    case 1:
        s->wide_gaps = !s->wide_gaps;
        break;
    case 2:
        s->tone = (s->tone + COUNT_OF(tone_tab) + d) % COUNT_OF(tone_tab);
        break;
    case 3:
        s->sound = !s->sound;
        break;
    case 4:
        s->vibro = !s->vibro;
        break;
    case 5:
        s->led = !s->led;
        break;
    case 6:
        s->paddle = !s->paddle;
        break;
    case 7:
        s->key_speed = (s->key_speed + COUNT_OF(dash_ms) + d) % COUNT_OF(dash_ms);
        break;
    case 8:
        s->unlock_all = !s->unlock_all;
        break;
    default:
        return;
    }
    play_char(app, 'K');
}

static void leave_exercise(Morse* app) {
    play_stop(app);
    keying_reset(app);
    save_store(app);
    app->screen = app->mode == ModeWeak ? ScrMenu : ScrLesson;
}

static void handle_input(Morse* app, const InputEvent* in) {
    bool press = in->type == InputTypeShort;
    bool nav = press || in->type == InputTypeRepeat;
    InputKey k = in->key;
    int d = (k == InputKeyDown || k == InputKeyRight) ? 1 : -1;
    bool vert = k == InputKeyUp || k == InputKeyDown;
    bool horz = k == InputKeyLeft || k == InputKeyRight;
    app->dirty = true;

    switch(app->screen) {
    case ScrMenu:
        if(press && k == InputKeyBack) {
            app->running = false;
        } else if(nav && vert) {
            app->menu_idx = (app->menu_idx + 5 + d) % 5;
        } else if(press && k == InputKeyOk) {
            if(app->menu_idx == 0) {
                app->screen = ScrCourse;
            } else if(app->menu_idx == 1) {
                if(weak_total(app)) {
                    app->course_idx = FINAL_LESSON;
                    start_exercise(app, ModeWeak);
                } else {
                    app->screen = ScrMessage;
                }
            } else if(app->menu_idx == 2) {
                app->free_text[0] = 0;
                keying_reset(app);
                app->screen = ScrFree;
            } else if(app->menu_idx == 3) {
                app->screen = ScrTable;
            } else {
                app->screen = ScrSettings;
            }
        }
        break;
    case ScrCourse:
        if(press && k == InputKeyBack) {
            app->screen = ScrMenu;
        } else if(nav && vert) {
            app->course_idx = (app->course_idx + LESSON_COUNT + d) % LESSON_COUNT;
        } else if(press && k == InputKeyOk) {
            if(lesson_open(app, app->course_idx)) {
                app->step_idx = 0;
                app->screen = ScrLesson;
            } else {
                notification_message(app->notif, &sequence_single_vibro);
            }
        }
        break;
    case ScrLesson:
        if(press && k == InputKeyBack) {
            app->screen = ScrCourse;
        } else if(nav && vert) {
            app->step_idx = (app->step_idx + 4 + d) % 4;
        } else if(press && k == InputKeyOk) {
            if(app->step_idx == 0) {
                app->learn_idx = 0;
                app->screen = ScrLearn;
                learn_play(app);
            } else {
                start_exercise(app, (Mode)(app->step_idx - 1));
            }
        }
        break;
    case ScrLearn:
        if(press && k == InputKeyBack) {
            play_stop(app);
            app->screen = ScrLesson;
        } else if(nav && horz) {
            int n = learn_count(app);
            app->learn_idx = (app->learn_idx + n + d) % n;
            learn_play(app);
        } else if(press && k == InputKeyOk) {
            learn_play(app);
        }
        break;
    case ScrListen:
        if(press && k == InputKeyBack) {
            leave_exercise(app);
        } else if(app->answered) {
            if(press && k == InputKeyOk) advance(app);
        } else if(press && k == InputKeyOk) {
            play_start(app, app->target);
        } else if(press) {
            int i = k == InputKeyUp ? 0 : k == InputKeyLeft ? 1 : k == InputKeyRight ? 2 : 3;
            if(i >= app->option_count) break;
            app->chosen = i;
            bool ok = strcmp(app->options[i], app->target) == 0;
            if(app->target[1] == 0) {
                weak_note(app, app->target[0], ok);
                if(!ok) weak_note(app, app->options[i][0], false);
            }
            answer(app, ok);
            if(!ok) play_start(app, app->target);
        }
        break;
    case ScrKey:
        if(press && k == InputKeyBack) {
            leave_exercise(app);
        } else if(app->answered) {
            if(press && k == InputKeyDown) advance(app);
        } else if(keying_input(app, in)) {
            break;
        } else if(press && k == InputKeyUp && app->mode != ModeExam) {
            app->hinted = true;
            play_char(app, app->target[app->pos]);
        } else if(press && k == InputKeyDown) {
            keying_reset(app);
        }
        break;
    case ScrResult:
        if(press && (k == InputKeyOk || k == InputKeyBack)) {
            app->screen = app->mode == ModeWeak ? ScrMenu : ScrLesson;
            if(app->mode == ModeExam && app->save.stars[app->course_idx] &&
               app->score * 100 >= app->q_total * 80) {
                if(app->course_idx < FINAL_LESSON) app->course_idx++;
                app->screen = ScrCourse;
            } else if(app->mode != ModeWeak && app->step_idx < 3 && app->score * 10 >= app->q_total * 8) {
                app->step_idx++;
            }
        }
        break;
    case ScrFree:
        if(press && k == InputKeyBack) {
            signal_set(app, false);
            keying_reset(app);
            app->screen = ScrMenu;
        } else if(keying_input(app, in)) {
            break;
        } else if(press && k == InputKeyDown) {
            app->free_text[0] = 0;
            keying_reset(app);
        } else if(press && k == InputKeyUp) {
            if(app->code_len) letter_done(app);
            size_t n = strlen(app->free_text);
            if(n && n + 1 < sizeof(app->free_text)) {
                app->free_text[n] = ' ';
                app->free_text[n + 1] = 0;
            }
        }
        break;
    case ScrTable:
        if(press && k == InputKeyBack) {
            play_stop(app);
            app->screen = ScrMenu;
        } else if(nav && vert) {
            app->table_top = (app->table_top + SIGN_COUNT + d) % SIGN_COUNT;
        } else if(nav && horz) {
            app->table_top = (app->table_top + SIGN_COUNT + 5 * d) % SIGN_COUNT;
        } else if(press && k == InputKeyOk) {
            play_char(app, signs[app->table_top].ch);
        }
        break;
    case ScrSettings:
        if(press && k == InputKeyBack) {
            play_stop(app);
            save_store(app);
            app->screen = ScrMenu;
        } else if(nav && vert) {
            app->set_idx = (app->set_idx + SET_COUNT + d) % SET_COUNT;
        } else if(press && (horz || k == InputKeyOk) && app->set_idx < SET_COUNT - 1) {
            settings_change(app, k == InputKeyLeft ? -1 : 1);
        } else if(in->type == InputTypeLong && k == InputKeyOk && app->set_idx == SET_COUNT - 1) {
            memset(app->save.stars, 0, sizeof(app->save.stars));
            memset(app->save.weak, 0, sizeof(app->save.weak));
            save_store(app);
            notification_message(app->notif, &sequence_success);
        }
        break;
    case ScrMessage:
        if(press) app->screen = ScrMenu;
        break;
    }
}

/* ---------- lifecycle ---------- */

static void input_cb(InputEvent* input, void* ctx) {
    Morse* app = ctx;
    furi_message_queue_put(app->queue, input, FuriWaitForever);
}

int32_t morse_course_app(void* p) {
    UNUSED(p);
    Morse* app = malloc(sizeof(Morse));
    memset(app, 0, sizeof(Morse));
    app->queue = furi_message_queue_alloc(16, sizeof(InputEvent));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->running = true;
    save_load(app);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_cb, app);
    view_port_input_callback_set(app->view_port, input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    app->notif = furi_record_open(RECORD_NOTIFICATION);
    notification_message(app->notif, &sequence_display_backlight_enforce_on);

    InputEvent ev;
    while(app->running) {
        bool got = furi_message_queue_get(app->queue, &ev, furi_ms_to_ticks(TICK_MS)) ==
                   FuriStatusOk;
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(got) handle_input(app, &ev);
        uint32_t now = furi_get_tick();
        play_tick(app, now);
        keying_tick(app, now);
        bool redraw = app->dirty;
        app->dirty = false;
        furi_mutex_release(app->mutex);
        if(redraw) view_port_update(app->view_port);
    }

    play_stop(app);
    save_store(app);
    notification_message(app->notif, &sequence_display_backlight_enforce_auto);
    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_mutex_free(app->mutex);
    furi_message_queue_free(app->queue);
    free(app);
    return 0;
}
