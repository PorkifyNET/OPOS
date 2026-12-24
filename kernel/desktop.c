#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "accounts.h"
#include "appearance.h"
#include "block.h"
#include "cmos.h"
#include "console.h"
#include "desktop.h"
#include "i2c_hid.h"
#include "fat16.h"
#include "font.h"
#include "installer.h"
#include "iso9660.h"
#include "keyboard.h"
#include "permission_grants.h"
#include "permissions.h"
#include "package.h"
#include "memory.h"
#include "mouse.h"
#include "optical.h"
#include "power.h"
#include "recovery.h"
#include "scheduler.h"
#include "storage.h"
#include "sound.h"
#include "system_sounds.h"
#include "notify.h"
#include "svga.h"
#include "boot_display.h"
#include "vmware.h"
#include "net.h"
#include "timer.h"
#include "update.h"
#include "user.h"
#include "vfs.h"

/*
 * OPOS desktop: a small window manager with floating and Hyprland-style
 * dwindle tiling layouts, a taskbar with a start menu, and built-in apps.
 * Every redraw renders the whole scene into the console back buffer and
 * presents it in one copy, so windows can overlap without flicker.
 */

#define CHAR_WIDTH ((FONT_WIDTH + 1) * 2)
#define CHAR_HEIGHT (FONT_HEIGHT * 2)
#define TASKBAR_HEIGHT 40
#define TASKBAR_SIDE_WIDTH (TASK_BUTTON_WIDTH + 12)
#define TASKBAR_MENU_WIDTH (18 * CHAR_WIDTH + 44)
#define TITLE_HEIGHT 28
#define BORDER 2
#define GAP 10
#define LINE_HEIGHT 24
#define MENU_WIDTH 280
#define MENU_ITEM_HEIGHT 32
#define TASK_BUTTON_WIDTH 150
#define START_BUTTON_WIDTH 90
#define LAYOUT_BUTTON_WIDTH 110
#define CLOCK_WIDTH 290
#define MIN_WINDOW_WIDTH 240
#define MIN_WINDOW_HEIGHT 140

struct rect {
    int64_t x;
    int64_t y;
    int64_t width;
    int64_t height;
};

enum window_kind {
    WINDOW_TERMINAL,
    WINDOW_FILES,
    WINDOW_WELCOME,
    WINDOW_SETTINGS,
    WINDOW_EDITOR,
    WINDOW_INSTALLER,
    WINDOW_TASKS,
    WINDOW_IMAGE,
    WINDOW_SECURITY,
    WINDOW_STORE,
    /* Program windows: one kind per slot (see "program windows"). */
    WINDOW_APP,
    WINDOW_APP_LAST = WINDOW_APP + 3,
    WINDOW_COUNT
};
#define APP_WINDOW_COUNT ((size_t)(WINDOW_APP_LAST - WINDOW_APP + 1))

static bool window_is_app(enum window_kind kind) {
    return kind >= WINDOW_APP && kind <= WINDOW_APP_LAST;
}

static const char *const window_titles[WINDOW_COUNT] = {
    "TERMINAL", "FILES", "WELCOME", "SETTINGS", "TEXT EDITOR",
    "INSTALL OPOS", "TASK MANAGER", "IMAGE VIEWER", "SECURITY CENTER",
    "OPOS STORE", "PROGRAM"
};

static const char *app_window_title(size_t slot);

/* A program's window shows the title the program chose. */
static const char *window_title(enum window_kind kind) {
    return window_is_app(kind) ? app_window_title(kind - WINDOW_APP)
                               : window_titles[kind];
}

struct window {
    bool open;
    /* A minimized window keeps its taskbar button and its tile slot, but
       leaves z_order, so it is not drawn, hit or focused. */
    bool minimized;
    /* A maximized window covers the whole desktop area, in either layout. */
    bool maximized;
    /* A full-screen program window (DESKTOP_APP_FULLSCREEN) covers the
       whole screen; its frame lies outside it. */
    bool fullscreen;
    struct rect floating;
};

static struct window windows[WINDOW_COUNT];
/* Stacking order, bottom first; the last entry has keyboard focus. */
static enum window_kind z_order[WINDOW_COUNT];
static size_t z_count;
/* Tiling order: windows in the order they were opened. */
static enum window_kind tile_order[WINDOW_COUNT];
static size_t tile_count;
/* Taskbar button order: opening order too, but the user can drag the
   buttons around without moving the tiles. Holds the same windows as
   tile_order. */
static enum window_kind bar_order[WINDOW_COUNT];
static size_t bar_count;
static bool tiled_layout = true;
/* Dwindle split i gives tile_order[i] this share of its area, in permille. */
#define SPLIT_DEFAULT 500
#define SPLIT_MIN 150
#define SPLIT_MAX 850
static uint16_t split_ratio[WINDOW_COUNT];
static void layout_load(void);
static void layout_toggle(void);
static void taskbar_move(enum taskbar_position position);
static void taskbar_set_autohide(bool hide);
static void welcome_open_first_time(void);
static bool start_menu_open;
static bool programs_open; /* Start > PROGRAMS submenu (see programs_*) */
static size_t menu_selection;
static size_t settings_selection;
static bool exit_to_shell;
static char status_text[64];
/* When the status message was set; it disappears STATUS_TICKS later. */
static uint64_t status_tick;
#define STATUS_TICKS 1000

/* A protected-file confirmation grants exactly one queued built-in action. */
enum protected_action {
    PROTECTED_ACTION_NONE,
    PROTECTED_ACTION_EDITOR_SAVE,
    PROTECTED_ACTION_FILES_PROMPT,
    PROTECTED_ACTION_FILES_MOVE,
    /* Not a protected file: a program asks for a capability. The same
       modal panel keeps the program and everything else from input. */
    PROTECTED_ACTION_APP_PERMISSION,
};

/* A program waiting in desktop_app_ask_permission. */
static struct {
    uint64_t owner;
    uint32_t capability;
    /* 0 waiting, 1 allowed, 2 denied. */
    int result;
    bool open_pending;
    /* The program stopped waiting; only the desktop frees the slot. */
    bool withdrawn;
    /* Clicks this soon after the panel opens are ignored, so a click
       meant for something else cannot answer it. */
    uint64_t opened_tick;
    char name[72];
} app_permission;

static bool protected_active;
static enum protected_action protected_action;
static enum protected_action protected_grant;
#define PROTECTED_PATH_CAPACITY 256
static char protected_path[PROTECTED_PATH_CAPACITY];
static size_t protected_path_length;
static const char *protected_message;

static bool protected_take(enum protected_action action);
static void protected_request(enum protected_action action,
                              const char *path, size_t length,
                              const char *message);

enum menu_action {
    MENU_TERMINAL,
    MENU_FILES,
    MENU_TEXT_EDITOR,
    MENU_TASK_MANAGER,
    MENU_SECURITY,
    MENU_PROGRAMS,
    MENU_STORE,
    MENU_SETTINGS,
    MENU_INSTALL,
    MENU_LOG_OUT,
    MENU_REBOOT,
    MENU_SHUTDOWN,
    MENU_COUNT
};

static const char *const menu_labels[MENU_COUNT] = {
    "TERMINAL", "FILES", "TEXT EDITOR", "TASK MANAGER", "SECURITY CENTER", "PROGRAMS", "OPOS STORE", "SETTINGS", "INSTALL OPOS", "LOG OUT", "REBOOT", "SHUT DOWN"
};

/* ---------------------------------------------------------------- text */

static size_t text_length(const char *text) {
    size_t length = 0;
    while (text[length] != '\0') {
        length++;
    }
    return length;
}

static void text_copy(char *destination, size_t capacity, const char *source) {
    size_t i = 0;
    while (source[i] != '\0' && i + 1 < capacity) {
        destination[i] = source[i];
        i++;
    }
    destination[i] = '\0';
}

static size_t append_text(char *buffer, size_t capacity, size_t offset,
                          const char *text) {
    while (*text != '\0' && offset + 1 < capacity) {
        buffer[offset++] = *text++;
    }
    buffer[offset] = '\0';
    return offset;
}

static size_t append_decimal(char *buffer, size_t capacity, size_t offset,
                             uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = '0' + value % 10;
        value /= 10;
    } while (value != 0 && count < sizeof(digits));

    while (count != 0 && offset + 1 < capacity) {
        buffer[offset++] = digits[--count];
    }
    buffer[offset] = '\0';
    return offset;
}

static size_t append_two_digits(char *buffer, size_t capacity, size_t offset,
                                uint64_t value) {
    if (value < 10) {
        offset = append_text(buffer, capacity, offset, "0");
    }
    return append_decimal(buffer, capacity, offset, value);
}

static bool text_equals(const char *text, size_t length, const char *expected) {
    size_t i = 0;
    while (i < length && expected[i] != '\0' && text[i] == expected[i]) {
        i++;
    }
    return i == length && expected[i] == '\0';
}

/* Draws text clipped to max_width pixels. */
static void draw_text_clipped(int64_t x, int64_t y, int64_t max_width,
                              const char *text,
                              uint8_t red, uint8_t green, uint8_t blue) {
    if (x < 0 || y < 0 || max_width < CHAR_WIDTH) {
        return;
    }
    char clipped[160];
    size_t limit = (size_t)(max_width / CHAR_WIDTH);
    if (limit >= sizeof(clipped)) {
        limit = sizeof(clipped) - 1;
    }
    size_t i = 0;
    while (i < limit && text[i] != '\0') {
        clipped[i] = text[i];
        i++;
    }
    clipped[i] = '\0';
    appearance_map_color(&red, &green, &blue);
    console_draw_text((uint64_t)x, (uint64_t)y, clipped, red, green, blue);
}

static void fill(struct rect area, uint8_t red, uint8_t green, uint8_t blue) {
    if (area.width <= 0 || area.height <= 0) {
        return;
    }
    if (area.x < 0) {
        area.width += area.x;
        area.x = 0;
    }
    if (area.y < 0) {
        area.height += area.y;
        area.y = 0;
    }
    if (area.width <= 0 || area.height <= 0) {
        return;
    }
    appearance_map_color(&red, &green, &blue);
    console_draw_rectangle((uint64_t)area.x, (uint64_t)area.y,
                           (uint64_t)area.width, (uint64_t)area.height,
                           red, green, blue);
}

/* A grey square outline, 2 px thick at the top like a window's title. */
static void draw_frame_outline(struct rect area, uint8_t shade) {
    fill((struct rect){area.x, area.y, area.width, 2}, shade, shade, shade);
    fill((struct rect){area.x, area.y + area.height - 1, area.width, 1},
         shade, shade, shade);
    fill((struct rect){area.x, area.y, 1, area.height}, shade, shade, shade);
    fill((struct rect){area.x + area.width - 1, area.y, 1, area.height},
         shade, shade, shade);
}

static bool rect_contains(struct rect area, int32_t x, int32_t y) {
    return x >= area.x && x < area.x + area.width
        && y >= area.y && y < area.y + area.height;
}

static int64_t screen_width(void) {
    return (int64_t)console_screen_width();
}

static int64_t screen_height(void) {
    return (int64_t)console_screen_height();
}

static void set_status(const char *text) {
    text_copy(status_text, sizeof(status_text), text);
    status_tick = timer_ticks();
}

static bool text_contains(const char *text, const char *needle) {
    for (; *text != '\0'; text++) {
        size_t i = 0;
        while (needle[i] != '\0' && text[i] == needle[i]) {
            i++;
        }
        if (needle[i] == '\0') {
            return true;
        }
    }
    return false;
}

/* ----------------------------------------------------------- clipboard */

/* One clipboard for every text input in the desktop (Ctrl+C/X/V). */
#define CLIPBOARD_CAPACITY (64 * 1024)

static char clipboard[CLIPBOARD_CAPACITY];
static size_t clipboard_length;
/* Counts clipboard changes, so VMware copy and paste can tell when to send
   the text to the host. */
static uint32_t clipboard_generation;

static void clipboard_set(const char *text, size_t length) {
    if (length > CLIPBOARD_CAPACITY) {
        length = CLIPBOARD_CAPACITY;
    }
    for (size_t i = 0; i < length; i++) {
        clipboard[i] = text[i];
    }
    clipboard_length = length;
    clipboard_generation++;
}

uint32_t desktop_clipboard_generation(void) {
    return clipboard_generation;
}

void desktop_clipboard_set(const char *text, size_t length) {
    clipboard_set(text, length);
}

size_t desktop_clipboard_get(char *out, size_t capacity) {
    size_t count = clipboard_length < capacity ? clipboard_length : capacity;
    for (size_t i = 0; i < count; i++) {
        out[i] = clipboard[i];
    }
    return clipboard_length;
}

/*
 * Ctrl shortcuts for one-line inputs, which type and delete at the end of
 * the text: Ctrl+C copies the whole text, Ctrl+X cuts it, Ctrl+V pastes the
 * first clipboard line, Ctrl+Backspace deletes the last word. Secret
 * (password) text is never copied. Returns true for any Ctrl combination,
 * so callers do not type the letter.
 */
static bool line_ctrl_key(char *text, size_t *length, size_t limit,
                          bool secret, char character) {
    if (!keyboard_last_ctrl()) {
        return false;
    }
    switch (character) {
    case 'c':
    case 'C':
        if (!secret) {
            clipboard_set(text, *length);
        }
        break;
    case 'x':
    case 'X':
        if (!secret) {
            clipboard_set(text, *length);
            *length = 0;
            text[0] = '\0';
        }
        break;
    case 'v':
    case 'V':
        for (size_t i = 0; i < clipboard_length && *length < limit; i++) {
            char c = clipboard[i];
            if (c == '\n' || c == '\r') {
                break;
            }
            if (c == '\t') {
                c = ' ';
            }
            if (c >= ' ' && c <= '~') {
                text[(*length)++] = c;
            }
        }
        text[*length] = '\0';
        break;
    case '\b':
        while (*length > 0 && text[*length - 1] == ' ') {
            (*length)--;
        }
        while (*length > 0 && text[*length - 1] != ' ') {
            (*length)--;
        }
        text[*length] = '\0';
        break;
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------ terminal */

#define TERMINAL_HISTORY 1000
#define TERMINAL_COLUMNS 96
#define TERMINAL_INPUT_CAPACITY 512

static char terminal_line[TERMINAL_INPUT_CAPACITY];
static size_t terminal_length;
/* Scrollback is a ring: terminal_line_at(0) is the oldest kept line. Every
   line has an absolute number (terminal_dropped + index) so a selection
   survives older lines falling off the front. */
static char terminal_history[TERMINAL_HISTORY][TERMINAL_COLUMNS + 1];
/* Colors of each cell (TERMINAL_ATTR_*), 0 for plain text. */
static uint16_t terminal_attrs[TERMINAL_HISTORY][TERMINAL_COLUMNS];
static size_t terminal_history_count;
static size_t terminal_history_start;
static uint64_t terminal_dropped;
/* Lines the view is scrolled up from the bottom. */
static size_t terminal_scroll;
/* Rows the Terminal showed last draw (PgUp/PgDn step). */
static size_t terminal_page_rows = 10;
/* Mouse selection: anchor and cursor as (absolute line, column). */
static bool terminal_selecting;
static uint64_t terminal_anchor_line, terminal_cursor_line;
static size_t terminal_anchor_column, terminal_cursor_column;

static char *terminal_line_at(size_t index) {
    return terminal_history[(terminal_history_start + index)
                            % TERMINAL_HISTORY];
}

static uint16_t *terminal_attrs_at(size_t index) {
    return terminal_attrs[(terminal_history_start + index)
                          % TERMINAL_HISTORY];
}

/*
 * The Terminal is a small VT100/xterm (docs/linux-programs.md, step 5):
 * the screen is the last `rows` lines of the scrollback, and programs move
 * a cursor over it. A cursor line at the end that nothing was written to
 * yet does not exist; it is made when written. Lines that scroll off the
 * top of the screen stay in the scrollback, except in the alternate
 * screen or a scroll region, which scroll in place.
 */
#define TERMINAL_SCREEN_MAX 128
#define TERMINAL_ATTR_FG_SET 0x0010u
#define TERMINAL_ATTR_BG_SHIFT 5
#define TERMINAL_ATTR_BG_SET 0x0200u
#define TERMINAL_ATTR_REVERSE 0x0400u
#define TERMINAL_ATTR_BOLD 0x0800u
#define TERMINAL_PARAMETERS 16

enum terminal_parse {
    TERMINAL_PARSE_TEXT,
    TERMINAL_PARSE_ESCAPE,
    TERMINAL_PARSE_CSI,
    TERMINAL_PARSE_OSC,
    TERMINAL_PARSE_OSC_ESCAPE,
    TERMINAL_PARSE_SKIP_ONE,
};

static struct {
    uint64_t cursor_line; /* absolute: terminal_dropped + index */
    size_t column;
    bool wrap_pending;
    uint16_t attr;
    size_t rows;
    size_t columns;
    size_t region_top;    /* screen rows, inclusive */
    size_t region_bottom;
    bool cursor_hidden;
    bool application_keys;
    size_t saved_row;
    size_t saved_column;
    uint16_t saved_attr;
    bool alternate;
    size_t alternate_rows;
    size_t alternate_row;
    size_t alternate_column;
    enum terminal_parse parse;
    char private_mark;
    uint32_t parameters[TERMINAL_PARAMETERS];
    size_t parameter_count;
    size_t utf8_skip;
} term = {.rows = 24, .columns = TERMINAL_COLUMNS, .region_bottom = 23};
static char term_alternate_lines[TERMINAL_SCREEN_MAX][TERMINAL_COLUMNS + 1];
static uint16_t term_alternate_attrs[TERMINAL_SCREEN_MAX][TERMINAL_COLUMNS];

/* Adds a line at the end of the scrollback; the oldest falls off. */
static void terminal_append(const char *text) {
    if (terminal_history_count == TERMINAL_HISTORY) {
        terminal_history_start = (terminal_history_start + 1)
                               % TERMINAL_HISTORY;
        terminal_dropped++;
        terminal_history_count--;
    }
    size_t index = terminal_history_count++;
    text_copy(terminal_line_at(index), TERMINAL_COLUMNS + 1, text);
    uint16_t *attrs = terminal_attrs_at(index);
    for (size_t i = 0; i < TERMINAL_COLUMNS; i++) {
        attrs[i] = 0;
    }
    /* A scrolled view stays on the same text while output arrives. */
    if (terminal_scroll != 0 && terminal_scroll + 1 < terminal_history_count) {
        terminal_scroll++;
    }
}

static uint64_t term_count_end(void) {
    return terminal_dropped + terminal_history_count;
}

/* The next line after the scrollback, where printing continues. */
static void terminal_finish_line(void) {
    term.cursor_line = term_count_end();
    term.column = 0;
    term.wrap_pending = false;
}

static void terminal_print(const char *text) {
    terminal_finish_line();
    terminal_append(text);
    terminal_finish_line();
}

static void terminal_state_reset(void) {
    term.attr = 0;
    term.wrap_pending = false;
    term.region_top = 0;
    term.region_bottom = term.rows - 1;
    term.cursor_hidden = false;
    term.application_keys = false;
    term.saved_row = 0;
    term.saved_column = 0;
    term.saved_attr = 0;
    term.parse = TERMINAL_PARSE_TEXT;
    term.utf8_skip = 0;
}

static void terminal_reset(void) {
    terminal_length = 0;
    terminal_line[0] = '\0';
    terminal_dropped += terminal_history_count;
    terminal_history_count = 0;
    terminal_history_start = 0;
    terminal_scroll = 0;
    terminal_selecting = false;
    term.alternate = false;
    terminal_state_reset();
    terminal_print("OPOS TERMINAL - TYPE HELP");
}

/* Text area of the Terminal window and how many history rows fit. */
static size_t terminal_visible_rows(struct rect area) {
    int64_t rows = (area.height - LINE_HEIGHT - 4 - 8) / LINE_HEIGHT;
    return rows > 0 ? (size_t)rows : 0;
}

/* While a program runs, the prompt row is part of its screen. */
static bool terminal_program_running(void);

static size_t terminal_view_rows(struct rect area) {
    return terminal_visible_rows(area)
        + (terminal_program_running() ? 1 : 0);
}

/* Lines the view can show: the scrollback, and a program's cursor line. */
static size_t terminal_view_lines(void) {
    if (!terminal_program_running()
        || term.cursor_line < term_count_end()) {
        return terminal_history_count;
    }
    return (size_t)(term.cursor_line + 1 - terminal_dropped);
}

static size_t terminal_max_scroll(struct rect area) {
    size_t visible = terminal_view_rows(area);
    size_t lines = terminal_view_lines();
    return lines > visible ? lines - visible : 0;
}

/* Index of the history line drawn in the top row. */
static size_t terminal_first_row(struct rect area) {
    size_t max = terminal_max_scroll(area);
    if (terminal_scroll > max) {
        terminal_scroll = max;
    }
    return max - terminal_scroll;
}

static void terminal_scroll_by(struct rect area, int64_t lines) {
    int64_t next = (int64_t)terminal_scroll + lines;
    int64_t max = (int64_t)terminal_max_scroll(area);
    terminal_scroll = (size_t)(next < 0 ? 0 : next > max ? max : next);
}

/* Maps a pointer position to (absolute line, column), clamped to the text. */
static void terminal_hit(struct rect area, int32_t x, int32_t y,
                         uint64_t *line, size_t *column) {
    size_t visible = terminal_view_rows(area);
    if (terminal_history_count == 0 || visible == 0) {
        *line = terminal_dropped;
        *column = 0;
        return;
    }
    int64_t row = (y - (area.y + 8)) / LINE_HEIGHT;
    if (y < area.y + 8) {
        row = 0;
    }
    if (row >= (int64_t)visible) {
        row = (int64_t)visible - 1;
    }
    size_t index = terminal_first_row(area) + (size_t)row;
    if (index >= terminal_history_count) {
        index = terminal_history_count - 1;
    }
    int64_t col = (x - (area.x + 10) + CHAR_WIDTH / 2) / CHAR_WIDTH;
    size_t length = text_length(terminal_line_at(index));
    if (x < area.x + 10 || col < 0) {
        col = 0;
    }
    *line = terminal_dropped + index;
    *column = (size_t)col > length ? length : (size_t)col;
}

/* Selection ends in reading order; false when nothing is selected. */
static bool terminal_selection_range(uint64_t *first_line, size_t *first_col,
                                     uint64_t *last_line, size_t *last_col) {
    if (!terminal_selecting
        || (terminal_anchor_line == terminal_cursor_line
            && terminal_anchor_column == terminal_cursor_column)) {
        return false;
    }
    bool anchor_first = terminal_anchor_line < terminal_cursor_line
        || (terminal_anchor_line == terminal_cursor_line
            && terminal_anchor_column < terminal_cursor_column);
    *first_line = anchor_first ? terminal_anchor_line : terminal_cursor_line;
    *first_col = anchor_first ? terminal_anchor_column : terminal_cursor_column;
    *last_line = anchor_first ? terminal_cursor_line : terminal_anchor_line;
    *last_col = anchor_first ? terminal_cursor_column : terminal_anchor_column;
    return true;
}

/* Copies the selected text (lines joined with \n) to the clipboard. */
static bool terminal_copy_selection(void) {
    uint64_t first_line, last_line;
    size_t first_col, last_col;
    if (!terminal_selection_range(&first_line, &first_col, &last_line,
                                  &last_col)) {
        return false;
    }
    static char text[TERMINAL_HISTORY * (TERMINAL_COLUMNS + 1)];
    size_t length = 0;
    for (uint64_t line = first_line; line <= last_line; line++) {
        if (line < terminal_dropped
            || line - terminal_dropped >= terminal_history_count) {
            continue;
        }
        const char *source = terminal_line_at((size_t)(line - terminal_dropped));
        size_t from = line == first_line ? first_col : 0;
        size_t to = line == last_line ? last_col : text_length(source);
        size_t end = text_length(source);
        if (to > end) {
            to = end;
        }
        for (size_t i = from; i < to; i++) {
            text[length++] = source[i];
        }
        if (line != last_line) {
            text[length++] = '\n';
        }
    }
    clipboard_set(text, length);
    return true;
}

static void terminal_click(struct rect area, int32_t x, int32_t y) {
    terminal_hit(area, x, y, &terminal_anchor_line, &terminal_anchor_column);
    terminal_cursor_line = terminal_anchor_line;
    terminal_cursor_column = terminal_anchor_column;
    terminal_selecting = true;
}

static bool terminal_drag_motion(struct rect area, int32_t x, int32_t y) {
    /* Past the top or bottom edge the view scrolls along. */
    if (y < area.y + 8) {
        terminal_scroll_by(area, 1);
    } else if (y >= area.y + area.height - LINE_HEIGHT - 4) {
        terminal_scroll_by(area, -1);
    }
    uint64_t line;
    size_t column;
    terminal_hit(area, x, y, &line, &column);
    if (line == terminal_cursor_line && column == terminal_cursor_column) {
        return y < area.y + 8 || y >= area.y + area.height - LINE_HEIGHT - 4;
    }
    terminal_cursor_line = line;
    terminal_cursor_column = column;
    return true;
}

/*
 * Programs run next to the desktop (see "program windows" at the end of
 * this file). Their standard output and error go through the terminal
 * emulator below.
 */
static void draw_scene(void);
static void window_open(enum window_kind kind);
static void window_raise(enum window_kind kind);
static void files_picker_cancel(void);
static bool desktop_active;
/* Programs waiting to read a line typed into the Terminal. */
static size_t app_input_readers;
static void app_window_closed(size_t slot);
static void window_close_request(enum window_kind kind);
static void app_key(size_t slot, char character);
static void app_mouse_press(size_t slot, int32_t x, int32_t y,
                            uint32_t button);
static void draw_app(size_t slot, struct rect area);
static void tasks_open(void);
static void draw_tasks(struct rect area, bool focused);
static void tasks_click(struct rect area, int32_t x, int32_t y);
static void tasks_key(char character);
static void security_open(void);
static void security_reload(void);
static void draw_security(struct rect area, bool focused);
static void security_click(struct rect area, int32_t x, int32_t y);
static void security_key(char character);
static void store_open(void);
static void draw_store(struct rect area, bool focused);
static void store_click(struct rect area, int32_t x, int32_t y);
static void store_key(char character);
static const char *window_title(enum window_kind kind);

static void app_input_push_text(const char *text);

/* First line of the screen (absolute). */
static uint64_t term_top(void) {
    uint64_t end = term_count_end();
    if (term.cursor_line + 1 > end) {
        end = term.cursor_line + 1;
    }
    return end >= terminal_dropped + term.rows ? end - term.rows
                                               : terminal_dropped;
}

/* The scrollback index of an absolute line, made (blank) if needed. */
static size_t term_line(uint64_t line) {
    if (line < terminal_dropped) {
        line = terminal_dropped;
    }
    while (term_count_end() <= line) {
        terminal_append("");
    }
    if (line < terminal_dropped) {
        line = terminal_dropped;
    }
    return (size_t)(line - terminal_dropped);
}

/* Screen row of the cursor; moves a cursor lost off the top back on. */
static size_t term_row(void) {
    uint64_t top = term_top();
    if (term.cursor_line < top) {
        term.cursor_line = top;
    }
    size_t row = (size_t)(term.cursor_line - top);
    return row < term.rows ? row : term.rows - 1;
}

static void term_set_row(size_t row) {
    uint64_t top = term_top();
    term.cursor_line = top + (row < term.rows ? row : term.rows - 1);
    term.wrap_pending = false;
}

static void term_set_cell(uint64_t line, size_t column, char character,
                          uint16_t attr) {
    if (column >= TERMINAL_COLUMNS) {
        return;
    }
    size_t index = term_line(line);
    char *text = terminal_line_at(index);
    uint16_t *attrs = terminal_attrs_at(index);
    size_t length = text_length(text);
    while (length < column) {
        text[length] = ' ';
        attrs[length] = 0;
        length++;
    }
    text[column] = character;
    attrs[column] = attr;
    if (column == length) {
        text[column + 1] = '\0';
    }
}

/* Clears columns [from, to) of a line; to past the text truncates it.
   With a background color (or reverse) the cells keep it, as in xterm. */
static void term_erase_colored(uint64_t line, size_t from, size_t to,
                               uint16_t attr) {
    if ((attr & (TERMINAL_ATTR_BG_SET | TERMINAL_ATTR_REVERSE)) != 0) {
        if (to > term.columns) {
            to = term.columns;
        }
        for (size_t column = from; column < to; column++) {
            term_set_cell(line, column, ' ', attr);
        }
        return;
    }
    if (line >= term_count_end() || line < terminal_dropped) {
        return;
    }
    size_t index = (size_t)(line - terminal_dropped);
    char *text = terminal_line_at(index);
    uint16_t *attrs = terminal_attrs_at(index);
    size_t length = text_length(text);
    if (from >= length) {
        return;
    }
    if (to >= length) {
        text[from] = '\0';
        return;
    }
    for (size_t i = from; i < to; i++) {
        text[i] = ' ';
        attrs[i] = 0;
    }
}

static void term_erase(uint64_t line, size_t from, size_t to) {
    term_erase_colored(line, from, to, 0);
}

static void term_copy_line(uint64_t to, uint64_t from) {
    size_t to_index = term_line(to);
    size_t from_index = term_line(from);
    text_copy(terminal_line_at(to_index), TERMINAL_COLUMNS + 1,
              terminal_line_at(from_index));
    for (size_t i = 0; i < TERMINAL_COLUMNS; i++) {
        terminal_attrs_at(to_index)[i] = terminal_attrs_at(from_index)[i];
    }
}

/* Moves screen rows [top, bottom] up (count > 0) or down, in place. */
static void term_scroll_region(size_t top, size_t bottom, int64_t count) {
    if (top > bottom || bottom >= term.rows) {
        return;
    }
    uint64_t first = term_top();
    (void)term_line(first + bottom);
    first = term_top();
    size_t height = bottom - top + 1;
    size_t amount = (size_t)(count < 0 ? -count : count);
    if (amount > height) {
        amount = height;
    }
    if (count > 0) {
        for (size_t row = top; row + amount <= bottom; row++) {
            term_copy_line(first + row, first + row + amount);
        }
        for (size_t row = bottom + 1 - amount; row <= bottom; row++) {
            term_erase(first + row, 0, TERMINAL_COLUMNS);
        }
    } else {
        for (size_t row = bottom; row >= top + amount; row--) {
            term_copy_line(first + row, first + row - amount);
        }
        for (size_t row = top; row < top + amount; row++) {
            term_erase(first + row, 0, TERMINAL_COLUMNS);
        }
    }
}

static bool term_region_full(void) {
    return term.region_top == 0 && term.region_bottom + 1 >= term.rows;
}

/* Cursor down one line: scroll the region at its bottom, else grow the
   screen into the scrollback. */
static void term_line_feed(void) {
    size_t row = term_row();
    term.wrap_pending = false;
    if (row == term.region_bottom && (term.alternate || !term_region_full())) {
        term_scroll_region(term.region_top, term.region_bottom, 1);
    } else if (row + 1 < term.rows || (!term.alternate && term_region_full())) {
        term.cursor_line++;
    }
}

static void term_reverse_feed(void) {
    size_t row = term_row();
    if (row == term.region_top) {
        term_scroll_region(term.region_top, term.region_bottom, -1);
    } else if (row > 0) {
        term.cursor_line--;
    }
}

static void term_put(char character) {
    if (term.wrap_pending) {
        term.column = 0;
        term_line_feed();
    }
    term_set_cell(term.cursor_line, term.column, character, term.attr);
    if (term.column + 1 >= term.columns) {
        term.wrap_pending = true;
    } else {
        term.column++;
    }
}

static void term_alternate(bool enter) {
    if (enter == term.alternate) {
        return;
    }
    size_t rows = term.rows < TERMINAL_SCREEN_MAX ? term.rows
                                                  : TERMINAL_SCREEN_MAX;
    if (enter) {
        (void)term_line(term_top() + rows - 1);
        uint64_t top = term_top();
        term.alternate_row = term_row();
        term.alternate_column = term.column;
        term.alternate_rows = rows;
        for (size_t row = 0; row < rows; row++) {
            size_t index = term_line(top + row);
            text_copy(term_alternate_lines[row], TERMINAL_COLUMNS + 1,
                      terminal_line_at(index));
            for (size_t i = 0; i < TERMINAL_COLUMNS; i++) {
                term_alternate_attrs[row][i] = terminal_attrs_at(index)[i];
            }
            term_erase(top + row, 0, TERMINAL_COLUMNS);
        }
        term.alternate = true;
        term.cursor_line = top;
        term.column = 0;
    } else {
        uint64_t top = term_top();
        size_t restore = term.alternate_rows < rows ? term.alternate_rows
                                                    : rows;
        for (size_t row = 0; row < restore; row++) {
            size_t index = term_line(top + row);
            text_copy(terminal_line_at(index), TERMINAL_COLUMNS + 1,
                      term_alternate_lines[row]);
            for (size_t i = 0; i < TERMINAL_COLUMNS; i++) {
                terminal_attrs_at(index)[i] = term_alternate_attrs[row][i];
            }
        }
        term.alternate = false;
        term.cursor_line = top + term.alternate_row;
        term.column = term.alternate_column;
        /* Blank lines the screen added below the old text go again. */
        while (terminal_history_count != 0
               && term_count_end() - 1 > term.cursor_line
               && terminal_line_at(terminal_history_count - 1)[0] == '\0') {
            terminal_history_count--;
        }
    }
    term.wrap_pending = false;
    term.region_top = 0;
    term.region_bottom = term.rows - 1;
}

static uint32_t term_parameter(size_t index, uint32_t fallback) {
    return index < term.parameter_count && term.parameters[index] != 0
        ? term.parameters[index] : fallback;
}

static void term_select_graphic(void) {
    if (term.parameter_count == 0) {
        term.attr = 0;
        return;
    }
    for (size_t i = 0; i < term.parameter_count; i++) {
        uint32_t value = term.parameters[i];
        if (value == 0) {
            term.attr = 0;
        } else if (value == 1) {
            term.attr |= TERMINAL_ATTR_BOLD;
        } else if (value == 22) {
            term.attr &= (uint16_t)~TERMINAL_ATTR_BOLD;
        } else if (value == 7) {
            term.attr |= TERMINAL_ATTR_REVERSE;
        } else if (value == 27) {
            term.attr &= (uint16_t)~TERMINAL_ATTR_REVERSE;
        } else if ((value >= 30 && value <= 37) || (value >= 90 && value <= 97)) {
            uint16_t color = (uint16_t)(value >= 90 ? value - 90 + 8 : value - 30);
            term.attr = (uint16_t)((term.attr & ~0x001fu) | color
                                   | TERMINAL_ATTR_FG_SET);
        } else if (value == 39) {
            term.attr &= (uint16_t)~0x001fu;
        } else if ((value >= 40 && value <= 47)
                   || (value >= 100 && value <= 107)) {
            uint16_t color = (uint16_t)(value >= 100 ? value - 100 + 8
                                                     : value - 40);
            term.attr = (uint16_t)((term.attr & ~0x03e0u)
                                   | (color << TERMINAL_ATTR_BG_SHIFT)
                                   | TERMINAL_ATTR_BG_SET);
        } else if (value == 49) {
            term.attr &= (uint16_t)~0x03e0u;
        } else if ((value == 38 || value == 48) && i + 1 < term.parameter_count) {
            /* 256 colors (5;n) use the first 16; true color (2;r;g;b) is
               skipped. */
            if (term.parameters[i + 1] == 5 && i + 2 < term.parameter_count) {
                uint16_t color = (uint16_t)(term.parameters[i + 2] & 15);
                if (term.parameters[i + 2] < 16) {
                    term.attr = value == 38
                        ? (uint16_t)((term.attr & ~0x001fu) | color
                                     | TERMINAL_ATTR_FG_SET)
                        : (uint16_t)((term.attr & ~0x03e0u)
                                     | (color << TERMINAL_ATTR_BG_SHIFT)
                                     | TERMINAL_ATTR_BG_SET);
                }
                i += 2;
            } else if (term.parameters[i + 1] == 2) {
                i += 4;
            }
        }
    }
}

static void term_private_mode(bool set) {
    for (size_t i = 0; i < term.parameter_count; i++) {
        switch (term.parameters[i]) {
        case 1:
            term.application_keys = set;
            break;
        case 25:
            term.cursor_hidden = !set;
            break;
        case 47:
        case 1047:
        case 1049:
            term_alternate(set);
            break;
        default:
            break;
        }
    }
}

static void term_report(const char *prefix, size_t first, size_t second,
                        const char *suffix) {
    char text[32];
    size_t length = append_text(text, sizeof(text), 0, prefix);
    length = append_decimal(text, sizeof(text), length, first);
    length = append_text(text, sizeof(text), length, ";");
    length = append_decimal(text, sizeof(text), length, second);
    append_text(text, sizeof(text), length, suffix);
    app_input_push_text(text);
}

static void term_control_sequence(char final) {
    /* Cursor operations work on real lines: make the cursor's. */
    (void)term_line(term.cursor_line);
    size_t row = term_row();
    size_t count = term_parameter(0, 1);
    uint64_t top = term_top();
    if (term.private_mark == '?') {
        if (final == 'h' || final == 'l') {
            term_private_mode(final == 'h');
        }
        return;
    }
    if (term.private_mark != 0) {
        return;
    }
    switch (final) {
    case 'A':
        term_set_row(row > count ? row - count : 0);
        break;
    case 'B':
    case 'e':
        term_set_row(row + count);
        break;
    case 'C':
    case 'a':
        term.column = term.column + count < term.columns
            ? term.column + count : term.columns - 1;
        term.wrap_pending = false;
        break;
    case 'D':
        term.column = term.column > count ? term.column - count : 0;
        term.wrap_pending = false;
        break;
    case 'E':
        term_set_row(row + count);
        term.column = 0;
        break;
    case 'F':
        term_set_row(row > count ? row - count : 0);
        term.column = 0;
        break;
    case 'G':
    case '`':
        term.column = count - 1 < term.columns ? count - 1 : term.columns - 1;
        term.wrap_pending = false;
        break;
    case 'H':
    case 'f':
        term_set_row(term_parameter(0, 1) - 1);
        term.column = term_parameter(1, 1) - 1 < term.columns
            ? term_parameter(1, 1) - 1 : term.columns - 1;
        break;
    case 'd':
        term_set_row(count - 1);
        break;
    case 'J': {
        uint32_t mode = term_parameter(0, 0);
        size_t from = mode == 0 ? row + 1 : 0;
        size_t to = mode == 1 ? row : term.rows;
        if (mode == 0) {
            term_erase_colored(term.cursor_line, term.column,
                               TERMINAL_COLUMNS, term.attr);
        } else if (mode == 1) {
            term_erase_colored(term.cursor_line, 0, term.column + 1,
                               term.attr);
        }
        for (size_t r = from; r < to; r++) {
            term_erase_colored(top + r, 0, TERMINAL_COLUMNS, term.attr);
        }
        break;
    }
    case 'K': {
        uint32_t mode = term_parameter(0, 0);
        term_erase_colored(term.cursor_line, mode == 0 ? term.column : 0,
                           mode == 1 ? term.column + 1 : TERMINAL_COLUMNS,
                           term.attr);
        break;
    }
    case 'L':
        if (row >= term.region_top && row <= term.region_bottom) {
            term_scroll_region(row, term.region_bottom, -(int64_t)count);
        }
        break;
    case 'M':
        if (row >= term.region_top && row <= term.region_bottom) {
            term_scroll_region(row, term.region_bottom, (int64_t)count);
        }
        break;
    case 'P':
    case '@': {
        size_t index = term_line(term.cursor_line);
        char *text = terminal_line_at(index);
        uint16_t *attrs = terminal_attrs_at(index);
        size_t length = text_length(text);
        if (term.column >= length) {
            break;
        }
        if (final == 'P') {
            size_t shift = count < length - term.column
                ? count : length - term.column;
            for (size_t i = term.column; i + shift < length; i++) {
                text[i] = text[i + shift];
                attrs[i] = attrs[i + shift];
            }
            text[length - shift] = '\0';
        } else {
            size_t grown = length + count < term.columns
                ? length + count : term.columns;
            for (size_t i = grown; i-- > term.column + count;) {
                text[i] = text[i - count];
                attrs[i] = attrs[i - count];
            }
            for (size_t i = term.column; i < term.column + count && i < grown;
                 i++) {
                text[i] = ' ';
                attrs[i] = 0;
            }
            text[grown] = '\0';
        }
        break;
    }
    case 'X':
        term_erase_colored(term.cursor_line, term.column,
                           term.column + count, term.attr);
        break;
    case 'S':
        term_scroll_region(term.region_top, term.region_bottom,
                           (int64_t)count);
        break;
    case 'T':
        term_scroll_region(term.region_top, term.region_bottom,
                           -(int64_t)count);
        break;
    case 'm':
        term_select_graphic();
        break;
    case 'r': {
        size_t first = term_parameter(0, 1) - 1;
        size_t last = term_parameter(1, (uint32_t)term.rows) - 1;
        if (last >= term.rows) {
            last = term.rows - 1;
        }
        if (first < last) {
            term.region_top = first;
            term.region_bottom = last;
        }
        term_set_row(0);
        term.column = 0;
        break;
    }
    case 's':
        term.saved_row = row;
        term.saved_column = term.column;
        term.saved_attr = term.attr;
        break;
    case 'u':
        term_set_row(term.saved_row);
        term.column = term.saved_column;
        term.attr = term.saved_attr;
        break;
    case 'n':
        if (term_parameter(0, 0) == 6) {
            term_report("\x1b[", row + 1, term.column + 1, "R");
        } else if (term_parameter(0, 0) == 5) {
            app_input_push_text("\x1b[0n");
        }
        break;
    case 'c':
        app_input_push_text("\x1b[?1;2c");
        break;
    default:
        break;
    }
}

/* One byte of a program's output. */
static void terminal_output_put(char c) {
    uint8_t byte = (uint8_t)c;
    switch (term.parse) {
    case TERMINAL_PARSE_ESCAPE:
        term.parse = TERMINAL_PARSE_TEXT;
        switch (byte) {
        case '[':
            term.parse = TERMINAL_PARSE_CSI;
            term.private_mark = 0;
            term.parameter_count = 0;
            for (size_t i = 0; i < TERMINAL_PARAMETERS; i++) {
                term.parameters[i] = 0;
            }
            break;
        case ']':
            term.parse = TERMINAL_PARSE_OSC;
            break;
        case '(': case ')': case '*': case '+': case '#':
            term.parse = TERMINAL_PARSE_SKIP_ONE;
            break;
        case '7':
            term.saved_row = term_row();
            term.saved_column = term.column;
            term.saved_attr = term.attr;
            break;
        case '8':
            term_set_row(term.saved_row);
            term.column = term.saved_column;
            term.attr = term.saved_attr;
            break;
        case 'D':
            (void)term_line(term.cursor_line);
            term_line_feed();
            break;
        case 'E':
            (void)term_line(term.cursor_line);
            term.column = 0;
            term_line_feed();
            break;
        case 'M':
            (void)term_line(term.cursor_line);
            term_reverse_feed();
            break;
        case 'c':
            term_alternate(false);
            terminal_state_reset();
            break;
        default:
            break;
        }
        return;
    case TERMINAL_PARSE_CSI:
        if (byte >= '0' && byte <= '9') {
            if (term.parameter_count == 0) {
                term.parameter_count = 1;
            }
            uint32_t *value = &term.parameters[term.parameter_count - 1];
            if (*value < 10000) {
                *value = *value * 10 + (byte - '0');
            }
        } else if (byte == ';' || byte == ':') {
            if (term.parameter_count == 0) {
                term.parameter_count = 1;
            }
            if (term.parameter_count < TERMINAL_PARAMETERS) {
                term.parameter_count++;
            }
        } else if ((byte == '?' || byte == '>' || byte == '=' || byte == '<')
                   && term.parameter_count == 0) {
            term.private_mark = (char)byte;
        } else if (byte >= 0x40 && byte <= 0x7e) {
            term.parse = TERMINAL_PARSE_TEXT;
            term_control_sequence((char)byte);
        } else if (byte == 0x1b) {
            term.parse = TERMINAL_PARSE_ESCAPE;
        } else if (byte < 0x20 || byte > 0x7e) {
            term.parse = TERMINAL_PARSE_TEXT;
        }
        return;
    case TERMINAL_PARSE_OSC:
        if (byte == 0x07) {
            term.parse = TERMINAL_PARSE_TEXT;
        } else if (byte == 0x1b) {
            term.parse = TERMINAL_PARSE_OSC_ESCAPE;
        }
        return;
    case TERMINAL_PARSE_OSC_ESCAPE:
    case TERMINAL_PARSE_SKIP_ONE:
        term.parse = TERMINAL_PARSE_TEXT;
        return;
    case TERMINAL_PARSE_TEXT:
        break;
    }
    if (term.utf8_skip != 0 && byte >= 0x80 && byte < 0xc0) {
        term.utf8_skip--;
        return;
    }
    term.utf8_skip = 0;
    switch (byte) {
    case 0x1b:
        term.parse = TERMINAL_PARSE_ESCAPE;
        return;
    case '\n':
    case 0x0b:
    case 0x0c:
        /* As with ONLCR: a new line starts at the left. */
        term.column = 0;
        term_line_feed();
        return;
    case '\r':
        term.column = 0;
        term.wrap_pending = false;
        return;
    case '\b':
        if (term.column != 0) {
            term.column--;
        }
        term.wrap_pending = false;
        return;
    case '\t': {
        size_t next = (term.column / 8 + 1) * 8;
        term.column = next < term.columns ? next : term.columns - 1;
        return;
    }
    default:
        break;
    }
    if (byte < 0x20 || byte == 0x7f) {
        return;
    }
    if (byte >= 0x80) {
        /* UTF-8: one '?' per character the font cannot draw. */
        term.utf8_skip = byte >= 0xf0 ? 3 : byte >= 0xe0 ? 2
                       : byte >= 0xc0 ? 1 : 0;
        term_put('?');
        return;
    }
    term_put((char)byte);
}

static void terminal_output_text(const char *text) {
    for (size_t i = 0; text[i] != '\0'; i++) {
        terminal_output_put(text[i]);
    }
}

/* A program from the Terminal ended: leave its screen and settings. */
static void terminal_output_flush(void) {
    term_alternate(false);
    terminal_state_reset();
    if (term.cursor_line < term_count_end()) {
        size_t index = (size_t)(term.cursor_line - terminal_dropped);
        if (term.cursor_line + 1 < term_count_end()
            || term.column != 0 || text_length(terminal_line_at(index)) != 0) {
            terminal_finish_line();
        }
    }
}

static void terminal_report_exit(bool started, uint64_t exit_status) {
    terminal_print(!started ? "APPLICATION COULD NOT START"
                   : exit_status == 0 ? "APPLICATION EXITED WITH STATUS 0"
                   : exit_status == 128 + 9 ? "APPLICATION WAS ENDED"
                                            : "APPLICATION EXITED WITH ERROR");
}

enum run_result {
    RUN_STARTED,
    RUN_NOT_FOUND,
    RUN_DENIED,
    RUN_TOO_LARGE,
    RUN_NOT_PROGRAM,
    RUN_FAILED,
    RUN_BUSY,
};

/* Who started a program decides what happens when it ends. */
enum app_origin {
    APP_FROM_TERMINAL,
    APP_FROM_FILES,
    APP_FROM_NOTEPAD,
    /* /bin/update for Settings > UPDATES: its output goes to that page. */
    APP_FROM_UPDATES,
    /* /bin/pkg for the OPOS Store window: its output goes there. */
    APP_FROM_STORE,
};

static enum run_result app_launch(enum app_origin origin, const char *typed,
                                  size_t typed_length, const char *arguments,
                                  size_t arguments_length,
                                  const char *document,
                                  size_t document_length);
static int app_job_output(uint64_t process_id, const char *data,
                          size_t length);
static void app_job_waits_for_input(uint64_t process_id);
static void app_job_window_created(uint64_t process_id);
static enum run_result app_launch_builtin(enum user_program program,
                                          const char *name);
static bool app_kill_terminal_job(void);
static void app_input_push(char character);
static void apps_list(void);
static void apps_stop_all(void);

static const char *run_result_text(enum run_result result) {
    switch (result) {
    case RUN_NOT_FOUND: return "FILE NOT FOUND";
    case RUN_DENIED: return "ACCESS DENIED";
    case RUN_TOO_LARGE: return "PROGRAM TOO LARGE (16 MIB LIMIT)";
    case RUN_NOT_PROGRAM: return "NOT A PROGRAM (NO ELF HEADER)";
    case RUN_FAILED: return "PROGRAM COULD NOT START";
    case RUN_BUSY: return "TOO MANY PROGRAMS RUNNING";
    default: return "";
    }
}

static void terminal_list_files(void) {
    size_t count;
    if (!vfs_directory_count("/", 1, &count)) {
        terminal_print("ROOT LIST UNAVAILABLE");
        return;
    }
    if (count == 0) {
        terminal_print("ROOT IS EMPTY");
        return;
    }
    for (size_t i = 0; i < count; i++) {
        struct vfs_directory_entry entry;
        if (!vfs_directory_entry_at("/", 1, i, &entry)) {
            terminal_print("ROOT LIST UNAVAILABLE");
            return;
        }
        char line[TERMINAL_COLUMNS] = "";
        size_t length = append_text(line, sizeof(line), 0, entry.name);
        if (entry.type == VFS_NODE_DIRECTORY) {
            append_text(line, sizeof(line), length, "/");
        } else {
            length = append_text(line, sizeof(line), length, "  ");
            length = append_decimal(line, sizeof(line), length, entry.size);
            append_text(line, sizeof(line), length, " BYTES");
        }
        terminal_print(line);
    }
}

struct terminal_help_entry {
    const char *name;
    const char *usage;
    const char *description;
};

static const struct terminal_help_entry terminal_help_entries[] = {
    {"help", "help [COMMAND]", "Lists commands or explains one command."},
    {"ls", "ls", "Lists folders and files at the system root."},
    {"clear", "clear", "Clears Terminal scrollback."},
    {"uptime", "uptime", "Shows time since OPOS started."},
    {"elf", "elf", "Runs the built-in ELF loader test."},
    {"demo", "demo", "Runs the built-in user-program demo."},
    {"fault", "fault", "Runs a program that crashes (page fault self-test)."},
    {"run", "run PATH [ARGUMENTS]", "Runs an ELF program by path."},
    {"ps", "ps", "Lists running user programs."},
    {"kill", "kill PID", "Ends the program with the given process ID."},
    {"notify", "notify TITLE [BODY]", "Shows a notification using /bin/notify."},
    {"shell", "shell", "Leaves the desktop for the administrator shell."},
    {"reboot", "reboot", "Restarts the computer."},
    {"shutdown", "shutdown", "Turns off the computer through ACPI."},
    {"exit", "exit", "Closes the Terminal window."},
    {"net", "net", "Shows network-interface and address status."},
    {"dhcp", "dhcp", "Restarts DHCP address configuration."},
    {"ping", "ping HOST", "Sends ICMP echo requests to a host."},
    {"lookup", "lookup NAME", "Resolves a DNS name."},
    {"http", "http HOST[/PATH]", "Fetches an HTTP resource for diagnostics."},
    {"update", "update [check|install] [OPTIONS]",
     "Checks for or installs OPOS updates using /bin/update."},
    {"fetch", "fetch URL", "Downloads a URL using /bin/fetch."},
};

static bool terminal_bin_program(const char *name, size_t length) {
    char path[48] = "/bin/";
    if (length == 0 || length + 6 > sizeof(path)) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
        path[5 + i] = c;
    }
    path[5 + length] = '\0';
    struct vfs_metadata metadata;
    return vfs_stat(path, 5 + length, &metadata)
        && metadata.type == VFS_NODE_FILE;
}

static void terminal_command_help(const char *name, size_t length) {
    for (size_t i = 0;
         i < sizeof(terminal_help_entries) / sizeof(terminal_help_entries[0]);
         i++) {
        const struct terminal_help_entry *entry = &terminal_help_entries[i];
        if (!text_equals(name, length, entry->name)) {
            continue;
        }
        char line[TERMINAL_COLUMNS] = "USAGE: ";
        append_text(line, sizeof(line), 7, entry->usage);
        terminal_print(line);
        terminal_print(entry->description);
        return;
    }
    char command[48];
    if (length < sizeof(command)) {
        for (size_t i = 0; i < length; i++) {
            command[i] = name[i];
        }
        command[length] = '\0';
    } else {
        command[0] = '\0';
    }
    if (command[0] != '\0' && terminal_bin_program(command, length)) {
        char line[TERMINAL_COLUMNS] = "USAGE: ";
        size_t used = append_text(line, sizeof(line), 7, command);
        append_text(line, sizeof(line), used, " [ARGUMENTS]");
        terminal_print(line);
        terminal_print("Runs the matching program in /bin; no detailed help is registered.");
    } else {
        terminal_print("NO HELP AVAILABLE FOR THAT COMMAND - TYPE HELP");
    }
}

/* Executes the typed line. Returns false when the terminal should close. */
static bool terminal_net_session;
/* Lines from a ping or lookup typed in the Terminal. */
static bool terminal_net_output(void) {
    char line[TERMINAL_COLUMNS];
    bool any = false;
    while (net_take_line(line, sizeof(line))) {
        terminal_print(line);
        any = true;
    }
    if (!net_session_active()) {
        terminal_net_session = false;
    }
    return any;
}

static bool terminal_execute(void) {
    size_t echoed = 0;
    do {
        char echo[TERMINAL_COLUMNS] = "OPOS> ";
        if (echoed != 0) {
            text_copy(echo, sizeof(echo), "      ");
        }
        size_t used = 6;
        while (echoed < terminal_length && used + 1 < sizeof(echo)) {
            echo[used++] = terminal_line[echoed++];
        }
        echo[used] = '\0';
        terminal_print(echo);
    } while (echoed < terminal_length);

    if (text_equals(terminal_line, terminal_length, "help")) {
        terminal_print("HELP LS CLEAR UPTIME ELF DEMO RUN PATH [ARGS]");
        terminal_print("PS KILL PID  SHELL REBOOT SHUTDOWN EXIT");
        terminal_print("CTRL+C INTERRUPTS THE PROGRAM; TWICE ENDS IT");
        terminal_print("NET  DHCP  PING HOST  LOOKUP NAME  HTTP HOST[/PATH]");
        terminal_print("UPDATE [INSTALL]  FETCH URL  (ANY PROGRAM IN /BIN)");
        terminal_print("TYPE HELP COMMAND FOR USAGE AND AN EXPLANATION");
    } else if (terminal_length > 5
               && text_equals(terminal_line, 5, "help ")) {
        size_t start = 5;
        while (start < terminal_length && terminal_line[start] == ' ') {
            start++;
        }
        terminal_command_help(terminal_line + start, terminal_length - start);
    } else if (text_equals(terminal_line, terminal_length, "ls")) {
        terminal_list_files();
    } else if (text_equals(terminal_line, terminal_length, "clear")) {
        terminal_history_count = 0;
    } else if (text_equals(terminal_line, terminal_length, "uptime")) {
        char line[48] = "UPTIME: ";
        size_t length = append_decimal(line, sizeof(line), 8,
                                       timer_ticks() / 100);
        append_text(line, sizeof(line), length, " SECONDS");
        terminal_print(line);
    } else if (text_equals(terminal_line, terminal_length, "elf")) {
        enum run_result result =
            app_launch_builtin(USER_PROGRAM_MODULE_ELF, "ELF");
        if (result != RUN_STARTED) {
            terminal_print(run_result_text(result));
        }
    } else if (text_equals(terminal_line, terminal_length, "fault")) {
        /* Self-test: the program writes to its read-only code, ends with a
           page fault (status 142), and OPOS posts a crash notification. */
        enum run_result result = app_launch_builtin(USER_PROGRAM_FAULT_TEST,
                                                    "FAULT-TEST");
        if (result != RUN_STARTED) {
            terminal_print(run_result_text(result));
        }
    } else if (text_equals(terminal_line, terminal_length, "demo")) {
        enum run_result result = app_launch_builtin(USER_PROGRAM_DEMO,
                                                    "DEMO");
        if (result != RUN_STARTED) {
            terminal_print(run_result_text(result));
        }
    } else if (terminal_length > 4 && text_equals(terminal_line, 4, "run ")) {
        /* run PATH [ARGUMENTS]. A path with spaces goes in double
           quotes. A name without a leading '/' is looked up from the
           root, so "run bin/elf-test" still works. */
        char path[sizeof(terminal_line) + 1];
        size_t length = 0;
        size_t i = 4;
        while (i < terminal_length && terminal_line[i] == ' ') {
            i++;
        }
        bool quoted = i < terminal_length && terminal_line[i] == '"';
        if (quoted) {
            i++;
        }
        if (i < terminal_length && terminal_line[i] != '/') {
            path[length++] = '/';
        }
        for (; i < terminal_length; i++) {
            char c = terminal_line[i];
            if (quoted ? c == '"' : c == ' ') {
                i++;
                break;
            }
            path[length++] = c;
        }
        /* The program runs next to the Terminal, which stays usable;
           its output and exit status show up here. */
        enum run_result result = app_launch(
            APP_FROM_TERMINAL, path, length, terminal_line + i,
            terminal_length - i, NULL, 0);
        if (result != RUN_STARTED) {
            terminal_print(run_result_text(result));
        }
    } else if (text_equals(terminal_line, terminal_length, "net")) {
        net_describe(terminal_print);
    } else if (text_equals(terminal_line, terminal_length, "dhcp")) {
        net_dhcp_restart();
        terminal_print("Asking the DHCP server for an address...");
    } else if (terminal_length > 5 && text_equals(terminal_line, 5, "ping ")) {
        terminal_net_session = net_ping_start(terminal_line + 5,
                                              terminal_length - 5);
    } else if (terminal_length > 5 && text_equals(terminal_line, 5, "http ")) {
        terminal_net_session = net_http_start(terminal_line + 5,
                                              terminal_length - 5);
    } else if (terminal_length > 7
               && text_equals(terminal_line, 7, "lookup ")) {
        terminal_net_session = net_lookup_start(terminal_line + 7,
                                                terminal_length - 7);
    } else if (text_equals(terminal_line, terminal_length, "ps")) {
        apps_list();
    } else if (terminal_length > 5 && text_equals(terminal_line, 5, "kill ")) {
        uint64_t process_id = 0;
        size_t i = 5;
        while (i < terminal_length && terminal_line[i] >= '0'
               && terminal_line[i] <= '9' && process_id < 100000000) {
            process_id = process_id * 10 + (uint64_t)(terminal_line[i] - '0');
            i++;
        }
        terminal_print(i == terminal_length && user_process_kill(process_id)
                       ? "ENDING PROGRAM" : "NO SUCH PROGRAM");
    } else if (text_equals(terminal_line, terminal_length, "reboot")) {
        recovery_start_finished();
        power_reboot();
    } else if (text_equals(terminal_line, terminal_length, "shutdown")) {
        recovery_start_finished();
        if (!power_shutdown()) {
            terminal_print("ACPI SHUTDOWN UNAVAILABLE");
        }
    } else if (text_equals(terminal_line, terminal_length, "exit")) {
        return false;
    } else if (text_equals(terminal_line, terminal_length, "shell")) {
        /* The kernel shell asks for an administrator unless one is
           logged in (see shell_lock_update in shell.c). */
        exit_to_shell = true;
    } else if (terminal_length != 0) {
        /* "update install" runs /bin/update with "install". */
        char path[48] = "/bin/";
        size_t length = 5;
        size_t i = 0;
        while (i < terminal_length && terminal_line[i] != ' '
               && length + 1 < sizeof(path)) {
            char c = terminal_line[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                  || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
                break;
            }
            path[length++] = c;
            i++;
        }
        path[length] = '\0';
        struct vfs_metadata metadata;
        bool program = length > 5
            && (i == terminal_length || terminal_line[i] == ' ')
            && vfs_stat(path, length, &metadata)
            && metadata.type == VFS_NODE_FILE;
        if (!program) {
            terminal_print("UNKNOWN COMMAND - TYPE HELP");
        } else {
            while (i < terminal_length && terminal_line[i] == ' ') {
                i++;
            }
            enum run_result result = app_launch(
                APP_FROM_TERMINAL, path, length, terminal_line + i,
                terminal_length - i, NULL, 0);
            if (result != RUN_STARTED) {
                terminal_print(run_result_text(result));
            }
        }
    }
    return true;
}

/* --------------------------------------------------------------- layout */

/*
 * The taskbar runs along one edge of the screen (a personal setting).
 * Along the top or bottom it is TASKBAR_HEIGHT tall; on the left or right
 * it is TASKBAR_SIDE_WIDTH wide, with the buttons stacked.
 */
static bool taskbar_vertical(void) {
    enum taskbar_position position = appearance_taskbar();
    return position == TASKBAR_LEFT || position == TASKBAR_RIGHT;
}

static struct rect taskbar_rect(void) {
    switch (appearance_taskbar()) {
    case TASKBAR_TOP:
        return (struct rect){0, 0, screen_width(), TASKBAR_HEIGHT};
    case TASKBAR_LEFT:
        return (struct rect){0, 0, TASKBAR_SIDE_WIDTH, screen_height()};
    case TASKBAR_RIGHT:
        return (struct rect){screen_width() - TASKBAR_SIDE_WIDTH, 0,
                             TASKBAR_SIDE_WIDTH, screen_height()};
    default:
        return (struct rect){0, screen_height() - TASKBAR_HEIGHT,
                             screen_width(), TASKBAR_HEIGHT};
    }
}

/* The screen without the taskbar; all of it when the taskbar auto-hides,
   since it then only shows over the windows for a moment. */
static struct rect desktop_area(void) {
    struct rect area = {0, 0, screen_width(), screen_height()};
    if (appearance_taskbar_autohide()) {
        return area;
    }
    struct rect bar = taskbar_rect();
    switch (appearance_taskbar()) {
    case TASKBAR_TOP:
        area.y = bar.height;
        area.height -= bar.height;
        break;
    case TASKBAR_LEFT:
        area.x = bar.width;
        area.width -= bar.width;
        break;
    case TASKBAR_RIGHT:
        area.width -= bar.width;
        break;
    default:
        area.height -= bar.height;
        break;
    }
    return area;
}

static struct rect workspace_area(void) {
    struct rect area = desktop_area();
    return (struct rect){area.x + GAP, area.y + GAP, area.width - 2 * GAP,
                         area.height - 2 * GAP};
}

/*
 * Dwindle layout: each window takes half of the remaining area, split along
 * the longer side, and the last window takes whatever is left.
 */
/* Minimized windows give their tile to the others. */
static bool tile_hidden(size_t index) {
    return windows[tile_order[index]].minimized;
}

/* True when no shown tile follows tile_order[index]. */
static bool tile_last(size_t index) {
    for (size_t i = index + 1; i < tile_count; i++) {
        if (!tile_hidden(i)) {
            return false;
        }
    }
    return true;
}

static struct rect tiled_rect(enum window_kind kind) {
    struct rect area = workspace_area();
    for (size_t i = 0; i < tile_count; i++) {
        if (tile_hidden(i)) {
            continue;
        }
        if (tile_last(i)) {
            return area;
        }
        struct rect first = area;
        int64_t ratio = split_ratio[i];
        if (area.width >= area.height) {
            first.width = (area.width - GAP) * ratio / 1000;
            area.x += first.width + GAP;
            area.width -= first.width + GAP;
        } else {
            first.height = (area.height - GAP) * ratio / 1000;
            area.y += first.height + GAP;
            area.height -= first.height + GAP;
        }
        if (tile_order[i] == kind) {
            return first;
        }
    }
    return area;
}

/* After the screen shrinks, pulls floating windows back inside it. */
static void windows_fit_screen(void) {
    struct rect area = workspace_area();
    for (size_t i = 0; i < WINDOW_COUNT; i++) {
        struct rect *frame = &windows[i].floating;
        if (frame->width == 0) {
            continue;
        }
        if (frame->width > area.width) {
            frame->width = area.width;
        }
        if (frame->height > area.height) {
            frame->height = area.height;
        }
        if (frame->x + frame->width > area.x + area.width) {
            frame->x = area.x + area.width - frame->width;
        }
        if (frame->y + frame->height > area.y + area.height) {
            frame->y = area.y + area.height - frame->height;
        }
        if (frame->x < area.x) {
            frame->x = area.x;
        }
        if (frame->y < area.y) {
            frame->y = area.y;
        }
    }
}

static struct rect window_rect(enum window_kind kind) {
    if (windows[kind].fullscreen) {
        /* The content area is the screen; border and title are off it. */
        return (struct rect){-BORDER, -BORDER - TITLE_HEIGHT,
                             screen_width() + 2 * BORDER,
                             screen_height() + 2 * BORDER + TITLE_HEIGHT};
    }
    if (windows[kind].maximized) {
        return desktop_area();
    }
    return tiled_layout ? tiled_rect(kind) : windows[kind].floating;
}

static struct rect title_rect(struct rect frame) {
    return (struct rect){frame.x + BORDER, frame.y + BORDER,
                         frame.width - 2 * BORDER, TITLE_HEIGHT};
}

/* Title bar buttons, right to left: close, maximize, minimize. */
static struct rect title_button_rect(struct rect frame, int64_t index) {
    return (struct rect){
        frame.x + frame.width - BORDER - (index + 1) * TITLE_HEIGHT,
        frame.y + BORDER, TITLE_HEIGHT, TITLE_HEIGHT};
}

static struct rect close_rect(struct rect frame) {
    return title_button_rect(frame, 0);
}

static struct rect maximize_rect(struct rect frame) {
    return title_button_rect(frame, 1);
}

static struct rect minimize_rect(struct rect frame) {
    return title_button_rect(frame, 2);
}

static struct rect content_rect(struct rect frame) {
    return (struct rect){frame.x + BORDER, frame.y + BORDER + TITLE_HEIGHT,
                         frame.width - 2 * BORDER,
                         frame.height - 2 * BORDER - TITLE_HEIGHT};
}

static bool window_focused(enum window_kind kind) {
    return z_count != 0 && z_order[z_count - 1] == kind;
}

static void window_raise(enum window_kind kind) {
    /* Raising a minimized window restores it on top. */
    if (windows[kind].open && windows[kind].minimized) {
        windows[kind].minimized = false;
        z_order[z_count++] = kind;
        return;
    }
    size_t index = 0;
    while (index < z_count && z_order[index] != kind) {
        index++;
    }
    if (index == z_count) {
        return;
    }
    for (size_t i = index; i + 1 < z_count; i++) {
        z_order[i] = z_order[i + 1];
    }
    z_order[z_count - 1] = kind;
}

static void remove_from(enum window_kind *list, size_t *count,
                        enum window_kind kind) {
    size_t out = 0;
    for (size_t i = 0; i < *count; i++) {
        if (list[i] != kind) {
            list[out++] = list[i];
        }
    }
    *count = out;
}

static void files_refresh(void);
static bool editor_may_discard(void);
static void editor_reset(void);

static void window_open(enum window_kind kind) {
    if (windows[kind].open) {
        window_raise(kind);
        return;
    }
    windows[kind].open = true;
    z_order[z_count++] = kind;
    /* The window that was last now gets a split of its own. */
    if (tile_count != 0) {
        split_ratio[tile_count - 1] = SPLIT_DEFAULT;
    }
    tile_order[tile_count++] = kind;
    bar_order[bar_count++] = kind;
    if (kind == WINDOW_TERMINAL) {
        terminal_reset();
    }
    if (kind == WINDOW_FILES) {
        files_refresh();
    }
    if (windows[kind].floating.width == 0) {
        struct rect area = workspace_area();
        int64_t width = area.width * 3 / 5;
        int64_t height = area.height * 3 / 5;
        int64_t offset = 40 * (int64_t)kind;
        windows[kind].floating = (struct rect){
            area.x + 40 + offset, area.y + 30 + offset, width, height
        };
    }
}

static void window_close(enum window_kind kind) {
    if (kind == WINDOW_FILES) {
        files_picker_cancel();
    }
    if (window_is_app(kind)) {
        app_window_closed(kind - WINDOW_APP);
    }
    if (kind == WINDOW_EDITOR) {
        if (!editor_may_discard()) {
            return;
        }
        editor_reset();
    }
    windows[kind].open = false;
    windows[kind].minimized = false;
    windows[kind].maximized = false;
    windows[kind].fullscreen = false;
    /* Its split goes with it; the other windows keep their sizes. */
    for (size_t i = 0; i < tile_count; i++) {
        if (tile_order[i] == kind) {
            for (size_t j = i; j + 1 < WINDOW_COUNT; j++) {
                split_ratio[j] = split_ratio[j + 1];
            }
            break;
        }
    }
    remove_from(z_order, &z_count, kind);
    remove_from(tile_order, &tile_count, kind);
    remove_from(bar_order, &bar_count, kind);
}

/* Hides a window until its taskbar button (or anything that raises it)
   brings it back; the next window down gets the focus. */
static void window_minimize(enum window_kind kind) {
    if (!windows[kind].open || windows[kind].minimized) {
        return;
    }
    windows[kind].minimized = true;
    remove_from(z_order, &z_count, kind);
}

static void window_toggle_maximize(enum window_kind kind) {
    if (!windows[kind].open) {
        return;
    }
    windows[kind].maximized = !windows[kind].maximized;
    window_raise(kind);
}

/* Returns the topmost window under the pointer, or WINDOW_COUNT. */
static enum window_kind window_at(int32_t x, int32_t y) {
    for (size_t i = z_count; i != 0; i--) {
        enum window_kind kind = z_order[i - 1];
        if (rect_contains(window_rect(kind), x, y)) {
            return kind;
        }
    }
    return WINDOW_COUNT;
}

/* -------------------------------------------------------------- content */

/* The 16 terminal colors, readable on the Terminal's dark background. */
static const uint8_t terminal_palette[16][3] = {
    {0, 0, 0}, {205, 49, 49}, {13, 188, 121}, {229, 229, 16},
    {36, 114, 200}, {188, 63, 188}, {17, 168, 205}, {229, 229, 229},
    {102, 102, 102}, {241, 76, 76}, {35, 209, 139}, {245, 245, 67},
    {59, 142, 234}, {214, 112, 214}, {41, 184, 219}, {255, 255, 255},
};

/* Draws a line whose cells have colors, run by run. */
static void draw_terminal_cells(int64_t x, int64_t y, int64_t width,
                                const char *line, const uint16_t *attrs) {
    size_t length = text_length(line);
    size_t start = 0;
    while (start < length) {
        size_t end = start + 1;
        while (end < length && attrs[end] == attrs[start]) {
            end++;
        }
        uint16_t attr = attrs[start];
        uint8_t fg[3] = {220, 228, 240};
        uint8_t bg[3] = {12, 16, 26};
        bool background = false;
        if ((attr & TERMINAL_ATTR_FG_SET) != 0) {
            size_t color = attr & 15u;
            if ((attr & TERMINAL_ATTR_BOLD) != 0 && color < 8) {
                color += 8;
            }
            for (size_t i = 0; i < 3; i++) {
                fg[i] = terminal_palette[color][i];
            }
        } else if ((attr & TERMINAL_ATTR_BOLD) != 0) {
            fg[0] = fg[1] = fg[2] = 255;
        }
        if ((attr & TERMINAL_ATTR_BG_SET) != 0) {
            size_t color = (attr >> TERMINAL_ATTR_BG_SHIFT) & 15u;
            for (size_t i = 0; i < 3; i++) {
                bg[i] = terminal_palette[color][i];
            }
            background = true;
        }
        if ((attr & TERMINAL_ATTR_REVERSE) != 0) {
            for (size_t i = 0; i < 3; i++) {
                uint8_t swap = fg[i];
                fg[i] = bg[i];
                bg[i] = swap;
            }
            background = true;
        }
        int64_t left = x + (int64_t)start * CHAR_WIDTH;
        int64_t room = x + width - left;
        if (room < CHAR_WIDTH) {
            break;
        }
        if (background) {
            int64_t span = (int64_t)(end - start) * CHAR_WIDTH;
            fill((struct rect){left, y, span < room ? span : room,
                               LINE_HEIGHT}, bg[0], bg[1], bg[2]);
        }
        char segment[TERMINAL_COLUMNS + 1];
        size_t count = 0;
        for (size_t i = start; i < end; i++) {
            segment[count++] = line[i];
        }
        segment[count] = '\0';
        draw_text_clipped(left, y, room, segment, fg[0], fg[1], fg[2]);
        start = end;
    }
}

static void draw_terminal(struct rect area, bool focused) {
    fill(area, 12, 16, 26);
    int64_t text_x = area.x + 10;
    int64_t text_width = area.width - 20;
    int64_t prompt_y = area.y + area.height - LINE_HEIGHT - 4;
    bool program = terminal_program_running();
    size_t visible = terminal_view_rows(area);
    terminal_page_rows = visible > 1 ? visible - 1 : 1;
    /* The screen programs see: every row, and columns up to 96. */
    size_t screen_rows = terminal_visible_rows(area) + 1;
    size_t screen_columns = text_width > CHAR_WIDTH
        ? (size_t)(text_width / CHAR_WIDTH) : 1;
    if (screen_rows > TERMINAL_SCREEN_MAX) {
        screen_rows = TERMINAL_SCREEN_MAX;
    }
    if (screen_columns > TERMINAL_COLUMNS) {
        screen_columns = TERMINAL_COLUMNS;
    }
    if (screen_rows != term.rows || screen_columns != term.columns) {
        /* A full-screen scroll region stays full at the new size. */
        bool full = term_region_full();
        term.rows = screen_rows;
        term.columns = screen_columns;
        if (full || term.region_bottom >= term.rows) {
            term.region_top = 0;
            term.region_bottom = term.rows - 1;
        }
        if (term.column >= term.columns) {
            term.column = term.columns - 1;
        }
        user_set_console_size((uint16_t)screen_rows,
                              (uint16_t)screen_columns);
    }
    size_t first = terminal_first_row(area);
    int64_t y = area.y + 8;
    bool colors = settings_get(SETTING_TERMINAL_COLORS);
    uint64_t sel_first_line = 0, sel_last_line = 0;
    size_t sel_first_col = 0, sel_last_col = 0;
    bool has_selection = terminal_selection_range(
        &sel_first_line, &sel_first_col, &sel_last_line, &sel_last_col);
    for (size_t i = first; i < terminal_history_count && i < first + visible;
         i++) {
        const char *line = terminal_line_at(i);
        const uint16_t *attrs = terminal_attrs_at(i);
        uint64_t number = terminal_dropped + i;
        if (has_selection && number >= sel_first_line
            && number <= sel_last_line) {
            size_t length = text_length(line);
            size_t from = number == sel_first_line ? sel_first_col : 0;
            size_t to = number == sel_last_line ? sel_last_col : length + 1;
            if (from > length) {
                from = length;
            }
            if (to > length + 1) {
                to = length + 1;
            }
            if (to > from) {
                int64_t left = text_x + (int64_t)from * CHAR_WIDTH;
                int64_t right = text_x + (int64_t)to * CHAR_WIDTH;
                if (right > text_x + text_width) {
                    right = text_x + text_width;
                }
                if (right > left) {
                    fill((struct rect){left, y, right - left, LINE_HEIGHT},
                         50, 90, 150);
                }
            }
        }
        bool colored = false;
        for (size_t c = 0; line[c] != '\0'; c++) {
            colored = colored || attrs[c] != 0;
        }
        if (colored) {
            draw_terminal_cells(text_x, y, text_width, line, attrs);
            y += LINE_HEIGHT;
            continue;
        }
        bool echo = line[0] == 'O' && line[4] == '>';
        uint8_t red = echo ? 120 : 220;
        uint8_t green = echo ? 210 : 228;
        uint8_t blue = echo ? 170 : 240;
        if (!echo && colors) {
            if (text_contains(line, "ERROR") || text_contains(line, "UNKNOWN")
                || text_contains(line, "NOT ")) {
                red = 255; green = 110; blue = 110;
            } else if (text_contains(line, "UNAVAILABLE")
                       || text_contains(line, "WARNING")) {
                red = 240; green = 205; blue = 100;
            }
        }
        draw_text_clipped(text_x, y, text_width, line, red, green, blue);
        y += LINE_HEIGHT;
    }
    if (program) {
        /* A program's screen: its cursor, unless it hid it. */
        if (focused && !term.cursor_hidden
            && term.cursor_line >= terminal_dropped + first
            && term.cursor_line < terminal_dropped + first + visible
            && (timer_ticks() / 50) % 2 == 0) {
            int64_t caret_y = area.y + 8 + (int64_t)(term.cursor_line
                - terminal_dropped - first) * LINE_HEIGHT;
            size_t column = term.column < term.columns ? term.column
                                                       : term.columns - 1;
            int64_t caret_x = text_x + (int64_t)column * CHAR_WIDTH;
            if (caret_x + CHAR_WIDTH < area.x + area.width) {
                fill((struct rect){caret_x, caret_y, CHAR_WIDTH - 2,
                                   CHAR_HEIGHT}, 120, 210, 170);
            }
        }
        return;
    }
    draw_text_clipped(text_x, prompt_y, text_width, "OPOS>", 120, 210, 170);
    int64_t line_x = text_x + 6 * CHAR_WIDTH;
    size_t visible_columns = text_width > 7 * CHAR_WIDTH
        ? (size_t)(text_width / CHAR_WIDTH) - 7 : 1;
    size_t input_start = terminal_length > visible_columns
        ? terminal_length - visible_columns : 0;
    draw_text_clipped(line_x, prompt_y, text_width - 6 * CHAR_WIDTH,
                      terminal_line + input_start, 240, 245, 255);
    if (focused) {
        int64_t caret_x = line_x
            + (int64_t)(terminal_length - input_start) * CHAR_WIDTH;
        if (caret_x + CHAR_WIDTH < area.x + area.width
            && (timer_ticks() / 50) % 2 == 0) {
            fill((struct rect){caret_x, prompt_y, CHAR_WIDTH - 2, CHAR_HEIGHT},
                 120, 210, 170);
        }
    }
}

/* ----------------------------------------------------------- text editor */

/*
 * Plain-text editor window. The whole file lives in one buffer (64 KiB,
 * like the program load limit). CRLF files are edited as LF and written back
 * as CRLF. Files that cannot be written or that look binary open
 * read-only; Ctrl+S then asks for a writable destination.
 */
#define EDITOR_CAPACITY (64 * 1024)
#define EDITOR_PATH_CAPACITY 256
#define EDITOR_TAB_WIDTH 4
#define EDITOR_HEADER_HEIGHT 32
#define EDITOR_GUTTER_COLUMNS 5

static char editor_text[EDITOR_CAPACITY];
/* Output buffer for saving CRLF files (every LF may grow to CRLF). */
static uint8_t editor_save_buffer[EDITOR_CAPACITY * 2];
static size_t editor_length;
static size_t editor_cursor;
static size_t editor_goal_column;
static size_t editor_top_line;
static size_t editor_left_column;
static size_t editor_page_lines = 1;
/* Set by the scroll wheel: the view stays where it was scrolled to
   instead of following the cursor, until the next key or click. */
static bool editor_view_free;
static char editor_path[EDITOR_PATH_CAPACITY];
static size_t editor_path_length; /* 0: untitled */
static bool editor_modified;
static bool editor_read_only;
static bool editor_crlf;
static bool editor_close_armed;
static bool editor_prompt_active;
static char editor_prompt[EDITOR_PATH_CAPACITY];
static size_t editor_prompt_length;
/* Selection: from editor_anchor to editor_cursor while editor_selecting. */
static size_t editor_anchor;
static bool editor_selecting;

static void editor_reset(void) {
    editor_length = 0;
    editor_cursor = 0;
    editor_selecting = false;
    editor_goal_column = 0;
    editor_top_line = 0;
    editor_view_free = false;
    editor_left_column = 0;
    editor_path_length = 0;
    editor_path[0] = '\0';
    editor_modified = false;
    editor_read_only = false;
    editor_crlf = false;
    editor_close_armed = false;
    editor_prompt_active = false;
}

static size_t editor_line_start(size_t position) {
    while (position > 0 && editor_text[position - 1] != '\n') {
        position--;
    }
    return position;
}

static size_t editor_line_end(size_t position) {
    while (position < editor_length && editor_text[position] != '\n') {
        position++;
    }
    return position;
}

static size_t editor_column(size_t position) {
    return position - editor_line_start(position);
}

static size_t editor_line_of(size_t position) {
    size_t line = 0;
    for (size_t i = 0; i < position; i++) {
        if (editor_text[i] == '\n') {
            line++;
        }
    }
    return line;
}

/* Offset where line starts, or the start of the last line. */
static size_t editor_line_offset(size_t line) {
    size_t position = 0;
    while (line > 0) {
        size_t end = editor_line_end(position);
        if (end == editor_length) {
            break;
        }
        position = end + 1;
        line--;
    }
    return position;
}

static bool editor_is_writable_path(const char *path, size_t length) {
    return length != 0 && !vfs_path_read_only(path, length)
        && permission_ui_allows(path, length, PERMISSION_WRITE);
}

/* Shows unsaved-changes warnings; true when the caller may go ahead. */
static bool editor_may_discard(void) {
    if (!editor_modified || editor_close_armed) {
        return true;
    }
    editor_close_armed = true;
    set_status("UNSAVED CHANGES - REPEAT TO DISCARD");
    return false;
}

static void editor_set_path(const char *path, size_t length) {
    if (length >= EDITOR_PATH_CAPACITY) {
        length = EDITOR_PATH_CAPACITY - 1;
    }
    for (size_t i = 0; i < length; i++) {
        editor_path[i] = path[i];
    }
    editor_path[length] = '\0';
    editor_path_length = length;
}

/* Opens path in the editor window; false (with a status) on failure. */
static bool editor_open(const char *path, size_t length) {
    if (windows[WINDOW_EDITOR].open && !editor_may_discard()) {
        window_open(WINDOW_EDITOR);
        return false;
    }
    if (!permission_ui_allows(path, length, PERMISSION_READ)) {
        set_status("ACCESS DENIED");
        return false;
    }
    size_t size = 0;
    if (!vfs_read_file(path, length, (uint8_t *)editor_text,
                       sizeof(editor_text), &size)) {
        set_status(size > sizeof(editor_text)
                   ? "FILE TOO LARGE TO EDIT (64 KIB LIMIT)"
                   : "FILE COULD NOT BE READ");
        return false;
    }
    editor_reset();
    /* Drop the CR of CRLF pairs; remember to write them back. */
    size_t out = 0;
    bool binary = false;
    for (size_t i = 0; i < size; i++) {
        char c = editor_text[i];
        if (c == '\r' && i + 1 < size && editor_text[i + 1] == '\n') {
            editor_crlf = true;
            continue;
        }
        if ((unsigned char)c < ' ' && c != '\n' && c != '\t') {
            binary = true;
        }
        editor_text[out++] = c;
    }
    editor_length = out;
    editor_set_path(path, length);
    editor_read_only = binary || !editor_is_writable_path(path, length);
    window_open(WINDOW_EDITOR);
    if (binary) {
        set_status("BINARY FILE - OPENED READ-ONLY");
    } else if (editor_read_only) {
        set_status("READ-ONLY - CTRL+S SAVES A COPY");
    }
    return true;
}

static void editor_new(void) {
    if (windows[WINDOW_EDITOR].open && !editor_may_discard()) {
        window_open(WINDOW_EDITOR);
        return;
    }
    editor_reset();
    window_open(WINDOW_EDITOR);
}

static void editor_save_to(const char *typed, size_t typed_length) {
    char path[EDITOR_PATH_CAPACITY];
    size_t length = typed_length >= 2 && typed[0] == '/'
        ? permission_canonicalize(typed, typed_length, path, sizeof(path))
        : 0;
    if (length < 2) {
        set_status("ENTER A FULL PATH, E.G. /DISK/NOTES.TXT");
        return;
    }
    if (!permission_ui_allows(path, length, PERMISSION_WRITE)) {
        set_status("ACCESS DENIED - SAVE IN YOUR HOME FOLDER");
        return;
    }
    if (!editor_is_writable_path(path, length)) {
        set_status("THAT LOCATION IS READ-ONLY - USE /DISK/...");
        return;
    }
    if (permission_ui_requires_confirmation(path, length, PERMISSION_WRITE)
        && !protected_take(PROTECTED_ACTION_EDITOR_SAVE)) {
        protected_request(PROTECTED_ACTION_EDITOR_SAVE, path, length,
                          "SAVE CHANGES TO A PROTECTED SYSTEM FILE?");
        return;
    }
    const uint8_t *data = (const uint8_t *)editor_text;
    size_t size = editor_length;
    if (editor_crlf) {
        size = 0;
        for (size_t i = 0; i < editor_length; i++) {
            if (editor_text[i] == '\n') {
                editor_save_buffer[size++] = '\r';
            }
            editor_save_buffer[size++] = (uint8_t)editor_text[i];
        }
        data = editor_save_buffer;
    }
    if (!vfs_write_file(path, length, data, size)) {
        set_status(fat16_system_mounted()
                   ? "COULD NOT SAVE - CHECK THE NAME AND DISK SPACE"
                   : "COULD NOT SAVE - NO DISK MOUNTED");
        return;
    }
    editor_set_path(path, length);
    editor_modified = false;
    editor_read_only = false;
    editor_close_armed = false;
    editor_prompt_active = false;
    set_status("SAVED");
    if (windows[WINDOW_FILES].open) {
        files_refresh();
    }
}

static void editor_start_prompt(void) {
    /* Suggest <folder>/<name>, keeping the current file name if any. */
    const char *name = "NEW.TXT";
    size_t name_length = 7;
    if (editor_path_length != 0) {
        size_t start = editor_path_length;
        while (start > 0 && editor_path[start - 1] != '/') {
            start--;
        }
        name = editor_path + start;
        name_length = editor_path_length - start;
    }
    /* Logged-in users save to their Documents folder by default. */
    char folder[96];
    if (accounts_home_path("Documents", folder, sizeof(folder)) == 0) {
        text_copy(folder, sizeof(folder), "/disk");
    }
    size_t length = append_text(editor_prompt, sizeof(editor_prompt), 0,
                                folder);
    length = append_text(editor_prompt, sizeof(editor_prompt), length, "/");
    for (size_t i = 0; i < name_length && length + 1 < sizeof(editor_prompt);
         i++) {
        editor_prompt[length++] = name[i];
    }
    editor_prompt[length] = '\0';
    editor_prompt_length = length;
    editor_prompt_active = true;
}

static void editor_save(void) {
    if (editor_path_length == 0 || editor_read_only) {
        editor_start_prompt();
        return;
    }
    editor_save_to(editor_path, editor_path_length);
}

static void editor_changed(void) {
    editor_modified = true;
    editor_close_armed = false;
}

static bool editor_insert(const char *text, size_t count) {
    if (editor_read_only) {
        set_status("READ-ONLY - CTRL+S SAVES A COPY ON THE DISK");
        return false;
    }
    if (count > sizeof(editor_text) - editor_length) {
        set_status("FILE IS FULL (64 KIB LIMIT)");
        return false;
    }
    for (size_t i = editor_length; i > editor_cursor; i--) {
        editor_text[i - 1 + count] = editor_text[i - 1];
    }
    for (size_t i = 0; i < count; i++) {
        editor_text[editor_cursor + i] = text[i];
    }
    editor_length += count;
    editor_cursor += count;
    editor_goal_column = editor_column(editor_cursor);
    editor_changed();
    return true;
}

/* Removes the character at position. */
static void editor_delete_at(size_t position) {
    if (editor_read_only) {
        set_status("READ-ONLY - CTRL+S SAVES A COPY ON THE DISK");
        return;
    }
    if (position >= editor_length) {
        return;
    }
    for (size_t i = position; i + 1 < editor_length; i++) {
        editor_text[i] = editor_text[i + 1];
    }
    editor_length--;
    if (editor_cursor > position) {
        editor_cursor--;
    }
    editor_goal_column = editor_column(editor_cursor);
    editor_changed();
}

static void editor_move_vertical(bool down, size_t lines) {
    for (size_t i = 0; i < lines; i++) {
        size_t start = editor_line_start(editor_cursor);
        size_t target;
        if (down) {
            size_t end = editor_line_end(editor_cursor);
            if (end == editor_length) {
                break;
            }
            target = end + 1;
        } else {
            if (start == 0) {
                break;
            }
            target = editor_line_start(start - 1);
        }
        size_t target_end = editor_line_end(target);
        size_t column = editor_goal_column;
        editor_cursor = target + (column < target_end - target
                                  ? column : target_end - target);
    }
}

static void editor_prompt_key(char character) {
    if (line_ctrl_key(editor_prompt, &editor_prompt_length,
                      sizeof(editor_prompt) - 1, false, character)) {
        return;
    }
    if (character == KEY_ESCAPE) {
        editor_prompt_active = false;
    } else if (character == '\n') {
        editor_save_to(editor_prompt, editor_prompt_length);
    } else if (character == '\b') {
        if (editor_prompt_length > 0) {
            editor_prompt[--editor_prompt_length] = '\0';
        }
    } else if (character >= ' ' && character <= '~'
               && editor_prompt_length + 1 < sizeof(editor_prompt)) {
        editor_prompt[editor_prompt_length++] = character;
        editor_prompt[editor_prompt_length] = '\0';
    }
}


static bool editor_selection(size_t *start, size_t *end) {
    if (!editor_selecting || editor_anchor == editor_cursor) {
        return false;
    }
    *start = editor_anchor < editor_cursor ? editor_anchor : editor_cursor;
    *end = editor_anchor < editor_cursor ? editor_cursor : editor_anchor;
    return true;
}

/* Removes start..end; the cursor goes to start. */
static void editor_delete_range(size_t start, size_t end) {
    if (editor_read_only) {
        set_status("READ-ONLY - CTRL+S SAVES A COPY ON THE DISK");
        return;
    }
    if (end > editor_length) {
        end = editor_length;
    }
    if (start >= end) {
        return;
    }
    size_t count = end - start;
    for (size_t i = start; i + count < editor_length; i++) {
        editor_text[i] = editor_text[i + count];
    }
    editor_length -= count;
    editor_cursor = start;
    editor_selecting = false;
    editor_goal_column = editor_column(editor_cursor);
    editor_changed();
}

/* Deletes the selection, if any; true when something was selected. */
static bool editor_delete_selection(void) {
    size_t start;
    size_t end;
    if (!editor_selection(&start, &end)) {
        editor_selecting = false;
        return false;
    }
    if (!editor_read_only) {
        editor_delete_range(start, end);
    } else {
        set_status("READ-ONLY - CTRL+S SAVES A COPY ON THE DISK");
    }
    return true;
}

/* 0: space, tab or line break; 1: letter, digit or '_'; 2: other. */
static int editor_char_class(char c) {
    if (c == ' ' || c == '\t' || c == '\n') {
        return 0;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_') {
        return 1;
    }
    return 2;
}

/* Start of the next word (Ctrl+Right). */
static size_t editor_word_right(size_t position) {
    if (position < editor_length) {
        int kind = editor_char_class(editor_text[position]);
        while (kind != 0 && position < editor_length
               && editor_char_class(editor_text[position]) == kind) {
            position++;
        }
    }
    while (position < editor_length
           && editor_char_class(editor_text[position]) == 0) {
        position++;
    }
    return position;
}

/* Start of this or the previous word (Ctrl+Left). */
static size_t editor_word_left(size_t position) {
    while (position > 0 && editor_char_class(editor_text[position - 1]) == 0) {
        position--;
    }
    if (position > 0) {
        int kind = editor_char_class(editor_text[position - 1]);
        while (position > 0
               && editor_char_class(editor_text[position - 1]) == kind) {
            position--;
        }
    }
    return position;
}

static void editor_copy(void) {
    size_t start;
    size_t end;
    if (editor_selection(&start, &end)) {
        clipboard_set(editor_text + start, end - start);
    }
}

static void editor_paste(void) {
    if (editor_read_only) {
        set_status("READ-ONLY - CTRL+S SAVES A COPY ON THE DISK");
        return;
    }
    size_t count = 0;
    for (size_t i = 0; i < clipboard_length; i++) {
        char c = clipboard[i];
        if (c == '\n' || c == '\t' || (c >= ' ' && c <= '~')) {
            count++;
        }
    }
    if (count > sizeof(editor_text) - editor_length) {
        set_status("FILE IS FULL (64 KIB LIMIT)");
        return;
    }
    (void)editor_delete_selection();
    /* Insert in pieces of printable text (control characters dropped). */
    size_t piece = 0;
    for (size_t i = 0; i <= clipboard_length; i++) {
        char c = i < clipboard_length ? clipboard[i] : '\0';
        bool keep = i < clipboard_length
            && (c == '\n' || c == '\t' || (c >= ' ' && c <= '~'));
        if (!keep) {
            if (i > piece) {
                (void)editor_insert(clipboard + piece, i - piece);
            }
            piece = i + 1;
        }
    }
}

/* Ctrl combinations in the editor. */
static void editor_ctrl_key(char character, bool shift) {
    switch (character) {
    case 's':
    case 'S':
        editor_save();
        return;
    case 'a':
    case 'A':
        editor_anchor = 0;
        editor_cursor = editor_length;
        editor_selecting = true;
        editor_goal_column = editor_column(editor_cursor);
        return;
    case 'c':
    case 'C':
        editor_copy();
        return;
    case 'x':
    case 'X':
        editor_copy();
        (void)editor_delete_selection();
        return;
    case 'v':
    case 'V':
        editor_paste();
        return;
    case '\b':
        if (!editor_delete_selection()) {
            editor_delete_range(editor_word_left(editor_cursor),
                                editor_cursor);
        }
        return;
    case KEY_DELETE:
        if (!editor_delete_selection()) {
            editor_delete_range(editor_cursor,
                                editor_word_right(editor_cursor));
        }
        return;
    default:
        break;
    }
    /* Ctrl+movement; Shift extends the selection. */
    size_t target;
    switch (character) {
    case KEY_LEFT: target = editor_word_left(editor_cursor); break;
    case KEY_RIGHT: target = editor_word_right(editor_cursor); break;
    case KEY_HOME: target = 0; break;
    case KEY_END: target = editor_length; break;
    default: return;
    }
    if (shift && !editor_selecting) {
        editor_anchor = editor_cursor;
        editor_selecting = true;
    } else if (!shift) {
        editor_selecting = false;
    }
    editor_cursor = target;
    editor_goal_column = editor_column(editor_cursor);
}

static void editor_key(char character) {
    editor_view_free = false;
    if (editor_prompt_active) {
        editor_prompt_key(character);
        return;
    }
    bool shift = keyboard_last_shift();
    if (keyboard_last_ctrl()) {
        editor_ctrl_key(character, shift);
        return;
    }
    bool movement = character == KEY_LEFT || character == KEY_RIGHT
        || character == KEY_UP || character == KEY_DOWN
        || character == KEY_HOME || character == KEY_END
        || character == KEY_PAGE_UP || character == KEY_PAGE_DOWN;
    if (movement) {
        size_t start;
        size_t end;
        if (shift) {
            if (!editor_selecting) {
                editor_anchor = editor_cursor;
                editor_selecting = true;
            }
        } else if (editor_selection(&start, &end)
                   && (character == KEY_LEFT || character == KEY_RIGHT)) {
            /* Left/Right on a selection go to its edge. */
            editor_cursor = character == KEY_LEFT ? start : end;
            editor_selecting = false;
            editor_goal_column = editor_column(editor_cursor);
            return;
        } else {
            editor_selecting = false;
        }
    } else if (character == '\b' || character == KEY_DELETE) {
        if (editor_delete_selection()) {
            return;
        }
    } else if (character == '\t' || character == '\n'
               || (character >= ' ' && character <= '~')) {
        /* Typing replaces the selection. */
        (void)editor_delete_selection();
    }
    switch (character) {
    case KEY_LEFT:
        if (editor_cursor > 0) {
            editor_cursor--;
        }
        editor_goal_column = editor_column(editor_cursor);
        break;
    case KEY_RIGHT:
        if (editor_cursor < editor_length) {
            editor_cursor++;
        }
        editor_goal_column = editor_column(editor_cursor);
        break;
    case KEY_UP:
        editor_move_vertical(false, 1);
        break;
    case KEY_DOWN:
        editor_move_vertical(true, 1);
        break;
    case KEY_PAGE_UP:
        editor_move_vertical(false, editor_page_lines);
        break;
    case KEY_PAGE_DOWN:
        editor_move_vertical(true, editor_page_lines);
        break;
    case KEY_HOME:
        editor_cursor = editor_line_start(editor_cursor);
        editor_goal_column = 0;
        break;
    case KEY_END:
        editor_cursor = editor_line_end(editor_cursor);
        editor_goal_column = editor_column(editor_cursor);
        break;
    case '\b':
        if (editor_cursor > 0) {
            editor_delete_at(editor_cursor - 1);
        }
        break;
    case KEY_DELETE:
        editor_delete_at(editor_cursor);
        break;
    case '\t': {
        char spaces[EDITOR_TAB_WIDTH];
        size_t count = EDITOR_TAB_WIDTH
            - editor_column(editor_cursor) % EDITOR_TAB_WIDTH;
        for (size_t i = 0; i < count; i++) {
            spaces[i] = ' ';
        }
        (void)editor_insert(spaces, count);
        break;
    }
    case '\n': {
        /* New line keeps the indentation of the current one. */
        char text[1 + 64];
        size_t count = 0;
        text[count++] = '\n';
        size_t start = editor_line_start(editor_cursor);
        for (size_t i = start; i < editor_cursor && count < sizeof(text)
             && (editor_text[i] == ' ' || editor_text[i] == '\t'); i++) {
            text[count++] = editor_text[i];
        }
        (void)editor_insert(text, count);
        break;
    }
    default:
        if (character >= ' ' && character <= '~') {
            (void)editor_insert(&character, 1);
        }
        break;
    }
}

static struct rect editor_text_rect(struct rect area) {
    int64_t gutter = (EDITOR_GUTTER_COLUMNS + 1) * CHAR_WIDTH;
    return (struct rect){area.x + 8 + gutter, area.y + EDITOR_HEADER_HEIGHT + 4,
                         area.width - 16 - gutter,
                         area.height - EDITOR_HEADER_HEIGHT - 8 - LINE_HEIGHT};
}

/* Keeps the cursor on screen by moving the scroll position. */
static void editor_scroll_to_cursor(struct rect text) {
    size_t rows = text.height > 0 ? (size_t)(text.height / LINE_HEIGHT) : 1;
    size_t columns = text.width > 0 ? (size_t)(text.width / CHAR_WIDTH) : 1;
    if (rows == 0) {
        rows = 1;
    }
    if (columns < 2) {
        columns = 2;
    }
    editor_page_lines = rows > 1 ? rows - 1 : 1;
    size_t line = editor_line_of(editor_cursor);
    size_t column = editor_column(editor_cursor);
    if (line < editor_top_line) {
        editor_top_line = line;
    } else if (line >= editor_top_line + rows) {
        editor_top_line = line - rows + 1;
    }
    if (column < editor_left_column) {
        editor_left_column = column;
    } else if (column >= editor_left_column + columns - 1) {
        editor_left_column = column - columns + 2;
    }
}

static void draw_editor(struct rect area, bool focused) {
    fill(area, 20, 25, 38);

    /* Header: file name, state, cursor position. */
    struct rect bar = {area.x + 6, area.y + 6, area.width - 12, 26};
    fill(bar, 32, 40, 62);
    char position[40] = "LN ";
    size_t used = append_decimal(position, sizeof(position), 3,
                                 editor_line_of(editor_cursor) + 1);
    used = append_text(position, sizeof(position), used, "  COL ");
    append_decimal(position, sizeof(position), used,
                   editor_column(editor_cursor) + 1);
    int64_t position_width = (int64_t)text_length(position) * CHAR_WIDTH;
    char title[EDITOR_PATH_CAPACITY + 24];
    used = append_text(title, sizeof(title), 0,
                       editor_path_length != 0 ? editor_path : "UNTITLED");
    if (editor_modified) {
        used = append_text(title, sizeof(title), used, " *");
    }
    if (editor_read_only) {
        append_text(title, sizeof(title), used, "  [READ-ONLY]");
    }
    draw_text_clipped(bar.x + 6, bar.y + 4, bar.width - position_width - 24,
                      title, 230, 238, 255);
    draw_text_clipped(bar.x + bar.width - position_width - 6, bar.y + 4,
                      position_width, position, 151, 190, 235);

    struct rect text = editor_text_rect(area);
    if (editor_view_free) {
        size_t last = editor_line_of(editor_length);
        if (editor_top_line > last) {
            editor_top_line = last;
        }
    } else {
        editor_scroll_to_cursor(text);
    }
    size_t rows = text.height > 0 ? (size_t)(text.height / LINE_HEIGHT) : 0;
    size_t columns = text.width > 0 ? (size_t)(text.width / CHAR_WIDTH) : 0;
    size_t cursor_line = editor_line_of(editor_cursor);
    size_t position_in_text = editor_line_offset(editor_top_line);
    bool last_line_drawn = false;
    for (size_t row = 0; row < rows && !last_line_drawn; row++) {
        size_t line = editor_top_line + row;
        int64_t y = text.y + (int64_t)row * LINE_HEIGHT;
        if (row != 0) {
            size_t end = editor_line_end(position_in_text);
            if (end == editor_length) {
                break;
            }
            position_in_text = end + 1;
        }
        size_t end = editor_line_end(position_in_text);
        last_line_drawn = end == editor_length;

        char number[16];
        number[0] = '\0';
        append_decimal(number, sizeof(number), 0, line + 1);
        int64_t number_width = (int64_t)text_length(number) * CHAR_WIDTH;
        draw_text_clipped(text.x - CHAR_WIDTH - number_width, y + 3,
                          number_width, number,
                          line == cursor_line ? 151 : 90,
                          line == cursor_line ? 190 : 104,
                          line == cursor_line ? 235 : 135);

        /* Selection highlight (a selected line break shows as one cell). */
        size_t selection_start;
        size_t selection_end;
        if (editor_selection(&selection_start, &selection_end)) {
            size_t first = position_in_text + editor_left_column;
            size_t last = end + (end < editor_length ? 1 : 0);
            size_t from = selection_start > first ? selection_start : first;
            size_t to = selection_end < last ? selection_end : last;
            if (from < to) {
                int64_t x = text.x
                    + (int64_t)(from - first) * CHAR_WIDTH;
                int64_t width = (int64_t)(to - from) * CHAR_WIDTH;
                if (x + width > text.x + text.width) {
                    width = text.x + text.width - x;
                }
                if (width > 0) {
                    fill((struct rect){x, y + 1, width, LINE_HEIGHT - 2},
                         52, 84, 140);
                }
            }
        }

        char visible[160];
        size_t count = 0;
        for (size_t i = position_in_text + editor_left_column;
             i < end && count < columns && count + 1 < sizeof(visible); i++) {
            char c = editor_text[i];
            visible[count++] = c == '\t' ? ' '
                : (c >= ' ' && c <= '~') ? c : '.';
        }
        visible[count] = '\0';
        if (count != 0) {
            draw_text_clipped(text.x, y + 3, text.width, visible,
                              230, 238, 255);
        }
    }

    /* Cursor bar. */
    if (focused && !editor_prompt_active
        && cursor_line >= editor_top_line
        && cursor_line < editor_top_line + rows) {
        size_t column = editor_column(editor_cursor);
        if (column >= editor_left_column) {
            int64_t x = text.x
                + (int64_t)(column - editor_left_column) * CHAR_WIDTH;
            int64_t y = text.y
                + (int64_t)(cursor_line - editor_top_line) * LINE_HEIGHT;
            if (x + 2 <= text.x + text.width) {
                fill((struct rect){x, y + 2, 2, LINE_HEIGHT - 4},
                     120, 210, 170);
            }
        }
    }

    /* Footer: save prompt or key hints. */
    int64_t footer_y = area.y + area.height - LINE_HEIGHT + 2;
    if (editor_prompt_active) {
        struct rect line = {area.x + 6, footer_y - 3, area.width - 12,
                            LINE_HEIGHT};
        fill(line, 46, 62, 96);
        char prompt[EDITOR_PATH_CAPACITY + 16];
        size_t length = append_text(prompt, sizeof(prompt), 0, "SAVE AS: ");
        length = append_text(prompt, sizeof(prompt), length, editor_prompt);
        append_text(prompt, sizeof(prompt), length, "_");
        draw_text_clipped(line.x + 6, footer_y, line.width - 12, prompt,
                          230, 238, 255);
    } else {
        draw_text_clipped(area.x + 12, footer_y, area.width - 24,
                          "CTRL+S: SAVE  CTRL+A/C/X/V  SHIFT+ARROWS: SELECT",
                          120, 140, 175);
    }
}

static void editor_click(struct rect area, int32_t x, int32_t y) {
    editor_view_free = false;
    if (editor_prompt_active) {
        return;
    }
    struct rect text = editor_text_rect(area);
    if (y < text.y || y >= text.y + text.height) {
        return;
    }
    size_t line = editor_top_line + (size_t)((y - text.y) / LINE_HEIGHT);
    int64_t offset = x - text.x + CHAR_WIDTH / 2;
    size_t column = editor_left_column
        + (offset > 0 ? (size_t)(offset / CHAR_WIDTH) : 0);
    size_t start = editor_line_offset(line);
    editor_selecting = false;
    if (editor_line_of(start) != line) {
        /* Clicked below the last line: go to the end of the text. */
        editor_cursor = editor_length;
    } else {
        size_t end = editor_line_end(start);
        editor_cursor = start + (column < end - start ? column : end - start);
    }
    editor_goal_column = editor_column(editor_cursor);
}

/*
 * Files window: browses the whole VFS (system root at /, disk at /disk).
 * The listing of the current folder is cached and only reloaded when the
 * folder changes or the window opens, so redraws do not touch the disk.
 */
#define FILES_ENTRY_CAPACITY 256
#define FILES_NAME_CAPACITY 128
#define FILES_PATH_CAPACITY 256
#define FILES_SIDEBAR_WIDTH 150
#define FILES_LIST_TOP 40
#define FILES_DOUBLE_CLICK_TICKS 50

struct files_entry {
    char name[FILES_NAME_CAPACITY];
    bool directory;
    size_t size;
};

static struct files_entry files_entries[FILES_ENTRY_CAPACITY];
static size_t files_count;
static size_t files_skipped;
static char files_path[FILES_PATH_CAPACITY] = "/";
static size_t files_path_length = 1;
/* Selected row and first visible row; row 0 is ".." outside the root. */
static size_t files_selection;
static size_t files_scroll;
static size_t files_last_click_row = (size_t)-1;
static uint64_t files_last_click_tick;

/* One outstanding file request. Only Files can complete it; the process
   waiting in the syscall receives the selected path afterward. A save
   request (opos_save_file) has a file name the person types; the folder
   is the one Files shows. */
#define FILES_SAVE_NAME_MAX 63
static struct {
    uint64_t owner;
    volatile int result; /* 0: waiting, 1: selected, 2: cancelled */
    bool open_pending;
    bool save;
    /* The name exists: the next Enter replaces it. */
    bool replace_asked;
    char name[32];
    char path[FILES_PATH_CAPACITY];
    char save_name[FILES_SAVE_NAME_MAX + 1];
    size_t save_length;
    struct permission_identity identity;
    /* Files was opened for this request: close it afterwards and bring
       the program's window back to the front. */
    bool opened_files;
    /* Save mode: the folder to start in (from a suggested path). */
    char start_folder[FILES_PATH_CAPACITY];
    volatile bool finished;
    uint64_t finished_owner;
} files_picker;

static bool files_picking(void) {
    return files_picker.owner != 0 && files_picker.result == 0;
}

static bool files_saving(void) {
    return files_picking() && files_picker.save;
}

static void files_save_name_set(const char *name) {
    size_t length = 0;
    while (name[length] != '\0' && length < FILES_SAVE_NAME_MAX) {
        files_picker.save_name[length] = name[length];
        length++;
    }
    files_picker.save_name[length] = '\0';
    files_picker.save_length = length;
    files_picker.replace_asked = false;
}

static void files_picker_cancel(void) {
    if (files_picker.owner != 0 && files_picker.result == 0) {
        files_picker.result = 2;
        scheduler_wake_event(&files_picker);
    }
}

/*
 * Multi-selection: entries marked with Ctrl+click, Shift+click,
 * Shift+arrows or Ctrl+A. With nothing marked, the cursor row
 * (files_selection) alone is selected. files_anchor is the row that
 * Shift extends from. Reloading the folder clears the marks.
 */
static bool files_marked[FILES_ENTRY_CAPACITY];
static size_t files_marked_count;
static size_t files_anchor;

/* Dragging the selection: files_dragging once the pointer moved far
   enough; the drop target under the pointer is highlighted. */
#define FILES_DRAG_THRESHOLD 6
static bool files_drag_armed;
static bool files_dragging;
static int32_t files_drag_start_x;
static int32_t files_drag_start_y;
static int32_t files_drag_x;
static int32_t files_drag_y;
static size_t files_drop_place = (size_t)-1;
static size_t files_drop_row = (size_t)-1;

static void files_marks_clear(void) {
    for (size_t i = 0; i < FILES_ENTRY_CAPACITY; i++) {
        files_marked[i] = false;
    }
    files_marked_count = 0;
}

struct files_place {
    char label[24];
    char path[96];
    bool heading; /* a group title; it opens its path too */
};

/* Sidebar places in two groups: the logged-in account (its name opens the
   home folder) with its personal folders, then THIS PC with the root and
   every volume. Rebuilt on login, logout, account rename and whenever the
   Files folder reloads (volume labels change after a format or install). */
static struct files_place files_places[32];
static size_t files_place_count;

/* The THIS PC view: every disk and partition, readable or not. It is a
   pseudo-folder with this path (no leading '/', so it never names a VFS
   path); files_load lists storage_list() there. */
#define FILES_DRIVES_PATH "THIS PC"
static struct storage_volume files_drives[STORAGE_MAX_VOLUMES];

static bool files_is_drives_path(const char *path, size_t length) {
    static const char drives[] = FILES_DRIVES_PATH;
    if (length != sizeof(drives) - 1) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char character = path[i];
        if (character >= 'a' && character <= 'z') {
            character = (char)(character - 32);
        }
        if (character != drives[i]) {
            return false;
        }
    }
    return true;
}

static void files_place_add_kind(const char *label, const char *path,
                                 bool heading) {
    if (files_place_count >= sizeof(files_places) / sizeof(files_places[0])) {
        return;
    }
    struct files_place *place = &files_places[files_place_count++];
    text_copy(place->label, sizeof(place->label), label);
    text_copy(place->path, sizeof(place->path), path);
    place->heading = heading;
}

static void files_place_add(const char *label, const char *path) {
    files_place_add_kind(label, path, false);
}

static void files_places_rebuild(void) {
    static const char *const home_labels[] = {
        "DOWNLOADS", "DOCUMENTS", "PICTURES", "MUSIC", "VIDEOS",
    };
    static const char *const home_folders[] = {
        "Downloads", "Documents", "Pictures", "Music", "Videos",
    };
    files_place_count = 0;
    char path[96];
    size_t me = accounts_current();
    if (me != ACCOUNT_NONE && accounts_home_path(NULL, path, sizeof(path)) != 0) {
        files_place_add_kind(accounts_name(me), path, true);
        for (size_t i = 0; i < sizeof(home_labels) / sizeof(home_labels[0]);
             i++) {
            if (accounts_home_path(home_folders[i], path, sizeof(path)) != 0) {
                files_place_add(home_labels[i], path);
            }
        }
    }
    files_place_add_kind("THIS PC", FILES_DRIVES_PATH, true);
    files_place_add("ROOT", "/");
    files_place_add("DISK", "/disk");
    /* Other FAT volumes by label, else "DISK n" (files_place_visible
       hides unmounted ones). */
    for (size_t i = 1; i < FAT16_MAX_VOLUMES; i++) {
        char label[16];
        struct fat16_volume_info info;
        if (fat16_volume_info(i, &info) && info.label[0] != '\0') {
            text_copy(label, sizeof(label), info.label);
        } else {
            append_decimal(label, sizeof(label),
                           append_text(label, sizeof(label), 0, "DISK "),
                           i + 1);
        }
        char mount[16];
        if (storage_mount_path(i, mount, sizeof(mount)) != 0) {
            files_place_add(label, mount);
        }
    }
    /* Discs by label, else "CD/DVD" (hidden while the drive is empty). */
    for (size_t i = 0; i < ISO_MAX_VOLUMES; i++) {
        char label[16];
        const char *disc = iso_label(i);
        text_copy(label, sizeof(label), disc[0] != '\0' ? disc : "CD/DVD");
        char mount[16];
        size_t used = append_text(mount, sizeof(mount), 0, "/cdrom");
        if (i != 0) {
            append_decimal(mount, sizeof(mount), used, i + 1);
        }
        files_place_add(label, mount);
    }
}

/* Footer prompt for rename / new / delete (see files_key). */
enum files_prompt_kind {
    FILES_PROMPT_NONE,
    FILES_PROMPT_RENAME,
    FILES_PROMPT_NEW_FOLDER,
    FILES_PROMPT_NEW_FILE,
    FILES_PROMPT_DELETE,
};

static enum files_prompt_kind files_prompt_kind;
static char files_prompt[FILES_NAME_CAPACITY];
static size_t files_prompt_length;
/* Entry index the rename/delete prompt acts on. */
static size_t files_prompt_target;
/* Right-click menu. */
static bool files_menu_open;
static bool files_menu_on_item;
static int64_t files_menu_x;
static int64_t files_menu_y;
/* Item chosen with Up/Down, or -1 when none is (menu opened by mouse). */
static int files_menu_index;

static void files_draw_prompt(struct rect list);
static void draw_files_menu(void);
static void draw_files_drag(void);

static bool files_in_drives(void) {
    return files_is_drives_path(files_path, files_path_length);
}

/* The root and THIS PC have no ".." row. */
static bool files_at_root(void) {
    return files_path_length == 1 || files_in_drives();
}

static size_t files_row_count(void) {
    return files_count + (files_at_root() ? 0 : 1);
}

/* The entry a row shows; false for ".." and in THIS PC. */
static bool files_row_entry(size_t row, size_t *index) {
    if (files_in_drives()) {
        return false;
    }
    if (!files_at_root()) {
        if (row == 0) {
            return false;
        }
        row--;
    }
    if (row >= files_count) {
        return false;
    }
    *index = row;
    return true;
}

static bool files_row_selected(size_t row) {
    size_t index;
    if (files_marked_count == 0 || !files_row_entry(row, &index)) {
        return files_marked_count == 0 && row == files_selection;
    }
    return files_marked[index];
}

/* Entries in the selection: the marked ones, else the cursor's entry.
   Fills indices (FILES_ENTRY_CAPACITY room) and returns the count. */
static size_t files_selected_entries(size_t *indices) {
    size_t count = 0;
    if (files_marked_count == 0) {
        size_t index;
        if (files_row_entry(files_selection, &index)) {
            indices[count++] = index;
        }
        return count;
    }
    for (size_t i = 0; i < files_count; i++) {
        if (files_marked[i]) {
            indices[count++] = i;
        }
    }
    return count;
}

/* Marks the rows between the anchor and row (Shift+click/arrows). */
static void files_mark_range(size_t row) {
    files_marks_clear();
    size_t first = files_anchor < row ? files_anchor : row;
    size_t last = files_anchor < row ? row : files_anchor;
    for (size_t r = first; r <= last; r++) {
        size_t index;
        if (files_row_entry(r, &index)) {
            files_marked[index] = true;
            files_marked_count++;
        }
    }
    files_selection = row;
}

/* Ctrl+click: adds or removes one row, keeping the rest. */
static void files_mark_toggle(size_t row) {
    size_t index;
    if (files_marked_count == 0 && files_row_entry(files_selection, &index)) {
        files_marked[index] = true; /* the old cursor row stays selected */
        files_marked_count = 1;
    }
    if (files_row_entry(row, &index)) {
        files_marked[index] = !files_marked[index];
        if (files_marked[index]) {
            files_marked_count++;
        } else {
            files_marked_count--;
        }
    }
    files_selection = row;
    files_anchor = row;
}

static bool files_place_visible(size_t index) {
    const char *path = files_places[index].path;
    if (files_is_drives_path(path, text_length(path))) {
        return true;
    }
    struct vfs_metadata metadata;
    return vfs_stat(path, text_length(path), &metadata)
        && metadata.type == VFS_NODE_DIRECTORY;
}

static bool files_name_less(const struct files_entry *a,
                            const struct files_entry *b) {
    if (a->directory != b->directory) {
        return a->directory;
    }
    for (size_t i = 0;; i++) {
        char x = a->name[i];
        char y = b->name[i];
        if (x >= 'a' && x <= 'z') {
            x = (char)(x - 32);
        }
        if (y >= 'a' && y <= 'z') {
            y = (char)(y - 32);
        }
        if (x != y || x == '\0') {
            return x < y;
        }
    }
}

/* Row name of a drive: its label, else what it is and where. */
static void files_drive_name(const struct storage_volume *drive, char *name,
                             size_t capacity) {
    if (drive->label[0] != '\0') {
        text_copy(name, capacity, drive->label);
        return;
    }
    if (drive->optical) {
        text_copy(name, capacity, "CD/DVD DRIVE");
        return;
    }
    if (drive->mount == 0) {
        text_copy(name, capacity, "SYSTEM DISK");
        return;
    }
    if (drive->partition_type == 0xef) {
        text_copy(name, capacity, "EFI SYSTEM");
        return;
    }
    size_t used;
    if (drive->removable) {
        used = append_text(name, capacity, 0,
                           drive->sd_card ? "SD CARD" : "USB DRIVE");
    } else {
        used = append_text(name, capacity, 0, "DISK ");
        used = append_decimal(name, capacity, used, drive->disk + 1);
    }
    if (drive->partition != 0) {
        used = append_text(name, capacity, used, " PART ");
        append_decimal(name, capacity, used, drive->partition);
    }
}

/* THIS PC: one row per volume, in disk order. Rows that OPOS can open
   (mounted FAT volumes) are folders. */
static bool files_load_drives(void) {
    files_places_rebuild();
    size_t count = storage_list(files_drives, STORAGE_MAX_VOLUMES);
    for (size_t i = 0; i < count && i < FILES_ENTRY_CAPACITY; i++) {
        struct files_entry *entry = &files_entries[files_count++];
        files_drive_name(&files_drives[i], entry->name, sizeof(entry->name));
        entry->directory = files_drives[i].path[0] != 0;
        entry->size = 0;
    }
    return true;
}

/* Reads the current folder into files_entries (folders first, by name). */
static bool files_load(void) {
    files_count = 0;
    files_skipped = 0;
    files_marks_clear();
    if (files_in_drives()) {
        return files_load_drives();
    }
    /* The root lists the discs, so look for a new or changed one there
       and on the disc itself. */
    static const char cdrom[] = "/cdrom";
    bool on_disc = files_path_length >= sizeof(cdrom) - 1;
    for (size_t i = 0; on_disc && i < sizeof(cdrom) - 1; i++) {
        on_disc = files_path[i] == cdrom[i];
    }
    if (files_path_length == 1 || on_disc) {
        iso_refresh();
        files_places_rebuild();
    }
    size_t count;
    if (!vfs_directory_count(files_path, files_path_length, &count)) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        struct vfs_directory_entry entry;
        if (!vfs_directory_entry_at(files_path, files_path_length, i,
                                    &entry)) {
            break;
        }
        if (files_count == FILES_ENTRY_CAPACITY
            || entry.name_length >= FILES_NAME_CAPACITY
            || files_path_length + 1 + entry.name_length
                   >= FILES_PATH_CAPACITY) {
            files_skipped++;
            continue;
        }
        struct files_entry item = {
            .directory = entry.type == VFS_NODE_DIRECTORY,
            .size = entry.size,
        };
        for (size_t j = 0; j <= entry.name_length; j++) {
            item.name[j] = entry.name[j];
        }
        size_t at = files_count++;
        while (at > 0 && files_name_less(&item, &files_entries[at - 1])) {
            files_entries[at] = files_entries[at - 1];
            at--;
        }
        files_entries[at] = item;
    }
    return true;
}

static void files_set_path(const char *path, size_t length) {
    for (size_t i = 0; i < length; i++) {
        files_path[i] = path[i];
    }
    files_path[length] = '\0';
    files_path_length = length;
}

/* Address bar: typed path, edited after a click or Ctrl+L. */
static bool files_address_editing;
static char files_address[FILES_PATH_CAPACITY];
static size_t files_address_length;

/* Back/forward history; the oldest entry drops off when full. */
#define FILES_HISTORY 16
struct files_history {
    char paths[FILES_HISTORY][FILES_PATH_CAPACITY];
    size_t count;
};
static struct files_history files_back;
static struct files_history files_forward;

static void files_history_push(struct files_history *history,
                               const char *path, size_t length) {
    if (history->count == FILES_HISTORY) {
        for (size_t i = 0; i + 1 < FILES_HISTORY; i++) {
            text_copy(history->paths[i], FILES_PATH_CAPACITY,
                      history->paths[i + 1]);
        }
        history->count--;
    }
    char *slot = history->paths[history->count++];
    for (size_t i = 0; i < length; i++) {
        slot[i] = path[i];
    }
    slot[length] = '\0';
}

/*
 * Switches to path (absolute, no trailing '/'); stays put on failure and
 * returns false. Does not touch the back/forward history.
 */
static bool files_navigate(const char *path, size_t length) {
    bool drives = files_is_drives_path(path, length);
    if (drives) {
        path = FILES_DRIVES_PATH;
    } else if (length == 0 || length >= FILES_PATH_CAPACITY
               || path[0] != '/') {
        return false;
    }
    char previous[FILES_PATH_CAPACITY];
    size_t previous_length = files_path_length;
    for (size_t i = 0; i <= previous_length; i++) {
        previous[i] = files_path[i];
    }
    files_set_path(path, length);
    files_selection = 0;
    files_anchor = 0;
    files_scroll = 0;
    files_last_click_row = (size_t)-1;
    files_prompt_kind = FILES_PROMPT_NONE;
    files_menu_open = false;
    files_address_editing = false;
    bool allowed = drives
        || permission_ui_allows(path, length, PERMISSION_READ);
    if (allowed && files_load()) {
        return true;
    }
    set_status(allowed ? "FOLDER COULD NOT BE OPENED" : "ACCESS DENIED");
    files_set_path(previous, previous_length);
    if (!files_load()) {
        files_set_path("/", 1);
        (void)files_load();
    }
    return false;
}

static bool files_path_is(const char *path, size_t length) {
    if (length != files_path_length) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        if (path[i] != files_path[i]) {
            return false;
        }
    }
    return true;
}

/* User navigation: like files_navigate, but recorded for BACK. */
static bool files_visit(const char *path, size_t length) {
    if (files_path_is(path, length)) {
        return files_navigate(path, length);
    }
    char previous[FILES_PATH_CAPACITY];
    size_t previous_length = files_path_length;
    for (size_t i = 0; i <= previous_length; i++) {
        previous[i] = files_path[i];
    }
    if (!files_navigate(path, length)) {
        return false;
    }
    files_history_push(&files_back, previous, previous_length);
    files_forward.count = 0;
    return true;
}

/* BACK (forward false) or FORWARD (forward true). */
static void files_history_step(bool forward) {
    struct files_history *from = forward ? &files_forward : &files_back;
    struct files_history *to = forward ? &files_back : &files_forward;
    while (from->count != 0) {
        const char *path = from->paths[--from->count];
        char previous[FILES_PATH_CAPACITY];
        size_t previous_length = files_path_length;
        for (size_t i = 0; i <= previous_length; i++) {
            previous[i] = files_path[i];
        }
        /* A folder that is gone (deleted, disk removed) is skipped. */
        if (files_navigate(path, text_length(path))) {
            status_text[0] = '\0';
            files_history_push(to, previous, previous_length);
            return;
        }
    }
}

/*
 * Turns typed text into an absolute path without a trailing '/'. Relative
 * text starts at the current folder; "." and ".." are resolved.
 */
static size_t files_resolve_typed(const char *text, size_t text_length_in,
                                  char *path, size_t capacity) {
    char joined[FILES_PATH_CAPACITY * 2];
    size_t joined_length = 0;
    /* Relative text in THIS PC starts at the root. */
    if ((text_length_in == 0 || text[0] != '/') && !files_in_drives()) {
        for (size_t i = 0; i < files_path_length; i++) {
            joined[joined_length++] = files_path[i];
        }
        joined[joined_length++] = '/';
    }
    for (size_t i = 0; i < text_length_in
         && joined_length + 1 < sizeof(joined); i++) {
        joined[joined_length++] = text[i] == '\\' ? '/' : text[i];
    }
    size_t length = 0;
    size_t i = 0;
    while (i < joined_length) {
        while (i < joined_length && joined[i] == '/') {
            i++;
        }
        size_t start = i;
        while (i < joined_length && joined[i] != '/') {
            i++;
        }
        size_t part = i - start;
        if (part == 0 || (part == 1 && joined[start] == '.')) {
            continue;
        }
        if (part == 2 && joined[start] == '.' && joined[start + 1] == '.') {
            while (length > 0 && path[length - 1] != '/') {
                length--;
            }
            if (length > 0) {
                length--;
            }
            continue;
        }
        if (length + 1 + part >= capacity) {
            return 0;
        }
        path[length++] = '/';
        for (size_t j = 0; j < part; j++) {
            path[length++] = joined[start + j];
        }
    }
    if (length == 0) {
        path[length++] = '/';
    }
    path[length] = '\0';
    return length;
}

static void files_address_start(void) {
    files_address_editing = true;
    files_menu_open = false;
    files_prompt_kind = FILES_PROMPT_NONE;
    files_address_length = files_path_length;
    for (size_t i = 0; i <= files_path_length; i++) {
        files_address[i] = files_path[i];
    }
}

static void files_run_program(const char *path, size_t length);

/* Enter in the address bar: folders open in Files, files are opened. */
static void files_address_commit(void) {
    char path[FILES_PATH_CAPACITY];
    size_t length = files_resolve_typed(files_address, files_address_length,
                                        path, sizeof(path));
    struct vfs_metadata metadata;
    if (length == 0 || !vfs_stat(path, length, &metadata)) {
        /* "THIS PC", also typed after the "/" the bar starts with. */
        size_t skip = 0;
        while (skip < files_address_length && files_address[skip] == '/') {
            skip++;
        }
        if (files_is_drives_path(files_address + skip,
                                 files_address_length - skip)) {
            files_address_editing = false;
            (void)files_visit(FILES_DRIVES_PATH,
                              sizeof(FILES_DRIVES_PATH) - 1);
            return;
        }
        set_status("PATH NOT FOUND");
        return;
    }
    files_address_editing = false;
    if (metadata.type == VFS_NODE_DIRECTORY) {
        (void)files_visit(path, length);
        return;
    }
    /* Show the file's folder, select it, then open it. */
    size_t parent = length;
    while (parent > 1 && path[parent - 1] != '/') {
        parent--;
    }
    size_t name_start = parent;
    if (parent > 1) {
        parent--;
    }
    if (files_visit(path, parent)) {
        for (size_t i = 0; i < files_count; i++) {
            const char *name = files_entries[i].name;
            size_t name_length = text_length(name);
            if (name_length != length - name_start) {
                continue;
            }
            bool same = true;
            for (size_t j = 0; j < name_length; j++) {
                char a = name[j];
                char b = path[name_start + j];
                a = (a >= 'a' && a <= 'z') ? (char)(a - 32) : a;
                b = (b >= 'a' && b <= 'z') ? (char)(b - 32) : b;
                same = same && a == b;
            }
            if (same) {
                files_selection = i + (files_at_root() ? 0 : 1);
                break;
            }
        }
    }
    files_run_program(path, length);
}

static void files_address_key(char character) {
    if (character == KEY_ESCAPE) {
        files_address_editing = false;
    } else if (character == '\n') {
        files_address_commit();
    } else if (line_ctrl_key(files_address, &files_address_length,
                             sizeof(files_address) - 1, false, character)) {
        return;
    } else if (character == '\b') {
        if (files_address_length > 0) {
            files_address[--files_address_length] = '\0';
        }
    } else if (character >= ' ' && character <= '~'
               && files_address_length + 1 < sizeof(files_address)) {
        files_address[files_address_length++] = character;
        files_address[files_address_length] = '\0';
    }
}

/* Reloads the current folder, e.g. when the window opens. */
static void files_refresh(void) {
    files_places_rebuild();
    size_t selection = files_selection;
    char path[FILES_PATH_CAPACITY];
    size_t length = files_path_length;
    for (size_t i = 0; i <= length; i++) {
        path[i] = files_path[i];
    }
    (void)files_navigate(path, length);
    files_selection = selection;
}

static void files_go_up(void) {
    if (files_at_root()) {
        return;
    }
    size_t length = files_path_length;
    while (length > 1 && files_path[length - 1] != '/') {
        length--;
    }
    size_t child_start = length;
    if (length > 1) {
        length--; /* drop the '/' too, except for the root */
    }
    /* Remember the folder we came from, to select it afterwards. */
    char child[FILES_NAME_CAPACITY];
    size_t child_length = 0;
    for (size_t i = child_start; i < files_path_length
         && child_length + 1 < sizeof(child); i++) {
        child[child_length++] = files_path[i];
    }
    child[child_length] = '\0';
    char path[FILES_PATH_CAPACITY];
    for (size_t i = 0; i < length; i++) {
        path[i] = files_path[i];
    }
    (void)files_visit(path, length);
    for (size_t i = 0; i < files_count; i++) {
        const char *name = files_entries[i].name;
        if (text_length(name) != child_length) {
            continue;
        }
        bool same = true;
        for (size_t j = 0; j < child_length; j++) {
            same = same && name[j] == child[j];
        }
        if (same) {
            files_selection = i + (files_at_root() ? 0 : 1);
            break;
        }
    }
}

/* Builds the full path of entry index into path; returns its length. */
static size_t files_entry_path(size_t index, char *path, size_t capacity) {
    size_t length = 0;
    for (size_t i = 0; i < files_path_length && length + 1 < capacity; i++) {
        path[length++] = files_path[i];
    }
    if (!files_at_root() && length + 1 < capacity) {
        path[length++] = '/';
    }
    const char *name = files_entries[index].name;
    for (size_t i = 0; name[i] != '\0' && length + 1 < capacity; i++) {
        path[length++] = name[i];
    }
    path[length] = '\0';
    return length;
}

/*
 * Opens Notepad (/bin/notepad, an ordinary SDK program from sdk/) on a
 * file, or empty without one. Returns false when it cannot start: too many
 * programs run, or the active system root has no Notepad. If it starts but cannot
 * run, the built-in editor opens instead (see apps_poll).
 */
static bool notepad_launch(const char *path, size_t length) {
    static const char notepad[] = "/bin/notepad";
    struct vfs_metadata metadata;
    if (!vfs_stat(notepad, sizeof(notepad) - 1, &metadata)
        || metadata.type != VFS_NODE_FILE) {
        return false;
    }
    char arguments[FILES_PATH_CAPACITY + 3];
    size_t used = 0;
    if (length != 0) {
        if (length + 3 > sizeof(arguments)) {
            return false;
        }
        arguments[used++] = '"';
        for (size_t i = 0; i < length; i++) {
            arguments[used++] = path[i];
        }
        arguments[used++] = '"';
    }
    return app_launch(APP_FROM_NOTEPAD, notepad, sizeof(notepad) - 1,
                      arguments, used, path, length) == RUN_STARTED;
}

/* Text files open in Notepad. Programs cannot change system files, so an
   administrator editing one gets the built-in editor, which can. */
static void files_open_text(const char *path, size_t length) {
    struct permission_identity identity = permission_session_identity();
    bool system_file = permission_ui_allows(path, length, PERMISSION_WRITE)
        && !permission_program_allows(&identity, path, length,
                                      PERMISSION_WRITE);
    if (system_file || !notepad_launch(path, length)) {
        (void)editor_open(path, length);
    }
}

/* Starts a program; a file that is not one opens as text when the
   attempt ends (apps_poll). */
static void files_run_program(const char *path, size_t length) {
    enum run_result result = app_launch(APP_FROM_FILES, path, length, NULL,
                                        0, path, length);
    if (result != RUN_STARTED) {
        set_status(run_result_text(result));
    }
}

/* THIS PC: opens a mounted drive, or says why the drive cannot open. */
static void files_open_drive(size_t row) {
    if (row >= files_count) {
        return;
    }
    const struct storage_volume *drive = &files_drives[row];
    size_t length = text_length(drive->path);
    if (length != 0) {
        (void)files_visit(drive->path, length);
        return;
    }
    char message[64];
    switch (drive->filesystem) {
    case STORAGE_FS_EMPTY:
        text_copy(message, sizeof(message), "THIS DRIVE IS EMPTY");
        break;
    case STORAGE_FS_NO_DISC:
        text_copy(message, sizeof(message), "NO DISC IN THE DRIVE");
        break;
    case STORAGE_FS_NO_PARTITIONS:
        text_copy(message, sizeof(message), "THIS DISK HAS NO PARTITIONS");
        break;
    case STORAGE_FS_READ_ERROR:
        text_copy(message, sizeof(message), "THIS DRIVE CANNOT BE READ");
        break;
    case STORAGE_FS_UNKNOWN:
        text_copy(message, sizeof(message), "UNKNOWN FILESYSTEM");
        break;
    case STORAGE_FS_FAT12:
    case STORAGE_FS_FAT16:
    case STORAGE_FS_FAT32:
        /* FAT that did not mount: FAT12, an odd partition type, or no
           free volume slot. */
        text_copy(message, sizeof(message), "OPOS CANNOT OPEN THIS FAT DRIVE");
        break;
    default: {
        size_t used = append_text(message, sizeof(message), 0,
                                  "OPOS CANNOT READ ");
        used = append_text(message, sizeof(message), used,
                           storage_filesystem_name(drive->filesystem));
        append_text(message, sizeof(message), used, " DRIVES YET");
        break;
    }
    }
    set_status(message);
}

static void viewer_open(const char *path, size_t length);

/* Saving: Enter with a name. A folder's name opens it; an existing file
   is replaced after a second Enter; otherwise the request completes when
   the account may write there. */
static void files_save_confirm(void) {
    const char *name = files_picker.save_name;
    size_t name_length = files_picker.save_length;
    bool dots = (name_length == 1 && name[0] == '.')
        || (name_length == 2 && name[0] == '.' && name[1] == '.');
    if (name_length == 0 || dots) {
        set_status("TYPE A FILE NAME");
        return;
    }
    for (size_t i = 0; i < name_length; i++) {
        if (name[i] == '/' || name[i] == '\\' || name[i] == ':') {
            set_status("A FILE NAME CANNOT HAVE / \\ OR :");
            return;
        }
    }
    if (files_in_drives() || files_at_root()) {
        set_status("CHOOSE A FOLDER FIRST");
        return;
    }
    char path[FILES_PATH_CAPACITY];
    size_t length = 0;
    for (size_t i = 0; i < files_path_length; i++) {
        path[length++] = files_path[i];
    }
    if (length + 1 + name_length >= sizeof(path)) {
        set_status("THE NAME IS TOO LONG");
        return;
    }
    path[length++] = '/';
    for (size_t i = 0; i < name_length; i++) {
        path[length++] = name[i];
    }
    path[length] = '\0';
    struct vfs_metadata metadata;
    bool exists = vfs_stat(path, length, &metadata);
    if (exists && metadata.type != VFS_NODE_FILE) {
        files_save_name_set("");
        (void)files_visit(path, length);
        return;
    }
    struct permission_identity baseline = files_picker.identity;
    baseline.confined = false;
    if (!permission_program_allows(&baseline, path, length,
                                   PERMISSION_WRITE)) {
        set_status("YOU CANNOT SAVE IN THIS FOLDER");
        return;
    }
    if (exists && !files_picker.replace_asked) {
        files_picker.replace_asked = true;
        return;
    }
    for (size_t i = 0; i <= length; i++) {
        files_picker.path[i] = path[i];
    }
    files_picker.result = 1;
    scheduler_wake_event(&files_picker);
}

/* Opens a row: ".." goes up, folders are entered, pictures are shown,
   programs run. */
static void files_open_row(size_t row) {
    if (files_in_drives()) {
        files_open_drive(row);
        return;
    }
    if (!files_at_root()) {
        if (row == 0) {
            files_go_up();
            return;
        }
        row--;
    }
    if (row >= files_count) {
        return;
    }
    char path[FILES_PATH_CAPACITY];
    size_t length = files_entry_path(row, path, sizeof(path));
    if (files_entries[row].directory) {
        (void)files_visit(path, length);
    } else if (files_saving()) {
        files_save_name_set(files_entries[row].name);
        files_save_confirm();
    } else if (files_picker.owner != 0 && files_picker.result == 0) {
        struct permission_identity baseline = files_picker.identity;
        baseline.confined = false;
        if (!permission_program_allows(&baseline, path, length,
                                       PERMISSION_READ)) {
            set_status("PROGRAM CANNOT READ THIS FILE");
            return;
        }
        for (size_t i = 0; i <= length; i++) {
            files_picker.path[i] = path[i];
        }
        files_picker.result = 1;
        scheduler_wake_event(&files_picker);
    } else if (appearance_is_image_name(files_entries[row].name,
                                        text_length(files_entries[row].name))) {
        viewer_open(path, length);
    } else {
        files_run_program(path, length);
    }
}

/* Settings and Accounts: show the Pictures folder (bundled backgrounds
   without an account), where a right-click sets the picture. */
static void files_browse_pictures(void) {
    char path[FILES_PATH_CAPACITY];
    size_t length = accounts_home_path("Pictures", path, sizeof(path));
    if (length == 0) {
        length = append_text(path, sizeof(path), 0, WALLPAPER_DIRECTORY);
    }
    window_open(WINDOW_FILES);
    window_raise(WINDOW_FILES);
    if (files_visit(path, length)) {
        set_status("RIGHT-CLICK A PICTURE TO USE IT");
    }
}

/* -------------------------------------------------------- image viewer */

/*
 * Shows one PNG, JPEG or BMP file, scaled down to fit the window (never
 * up). Left/Right step through the pictures of the folder Files shows;
 * B makes the picture the background.
 */
static char viewer_path[FILES_PATH_CAPACITY];
static size_t viewer_path_length;
static struct image viewer_image;
static enum image_format viewer_format;
static enum image_result viewer_result = IMAGE_UNKNOWN_FORMAT;
/* Scaled copy for the current window size and background colour. */
static uint32_t *viewer_scaled;
static uint32_t viewer_scaled_width;
static uint32_t viewer_scaled_height;
static uint32_t viewer_scaled_background;
#define VIEWER_TOOLBAR 44

static void viewer_open(const char *path, size_t length) {
    if (length >= sizeof(viewer_path)) {
        return;
    }
    for (size_t i = 0; i < length; i++) {
        viewer_path[i] = path[i];
    }
    viewer_path[length] = '\0';
    viewer_path_length = length;
    viewer_scaled = NULL;
    viewer_result = appearance_image_load(IMAGE_SLOT_VIEWER, path, length,
                                          &viewer_image, &viewer_format);
    window_open(WINDOW_IMAGE);
    window_raise(WINDOW_IMAGE);
}

static const char *viewer_name(void) {
    size_t start = viewer_path_length;
    while (start > 0 && viewer_path[start - 1] != '/') {
        start--;
    }
    return viewer_path + start;
}

/* Next (delta 1) or previous picture in the folder Files shows. */
static void viewer_step(int delta) {
    size_t folder = viewer_path_length - text_length(viewer_name());
    if (folder > 1) {
        folder--; /* without the '/' */
    }
    if (!files_path_is(viewer_path, folder) || files_count == 0) {
        return;
    }
    const char *name = viewer_name();
    size_t current = files_count;
    for (size_t i = 0; i < files_count; i++) {
        if (text_equals(name, text_length(name), files_entries[i].name)) {
            current = i;
        }
    }
    for (size_t step = 1; step <= files_count; step++) {
        size_t i = current == files_count
            ? (delta > 0 ? step - 1 : files_count - step)
            : (current + files_count + (delta > 0 ? step : files_count - step))
                  % files_count;
        const struct files_entry *entry = &files_entries[i];
        if (!entry->directory
            && appearance_is_image_name(entry->name,
                                        text_length(entry->name))) {
            char path[FILES_PATH_CAPACITY];
            size_t length = files_entry_path(i, path, sizeof(path));
            files_selection = i + (files_at_root() ? 0 : 1);
            viewer_open(path, length);
            return;
        }
    }
}

static void viewer_set_background(void) {
    enum image_result result = appearance_set_wallpaper(viewer_path,
                                                        viewer_path_length);
    set_status(result == IMAGE_OK ? "BACKGROUND CHANGED"
                                  : image_result_text(result));
}

static struct rect viewer_button_rect(struct rect area) {
    int64_t width = 20 * CHAR_WIDTH;
    return (struct rect){area.x + area.width - width - 8,
                         area.y + area.height - VIEWER_TOOLBAR + 6, width,
                         VIEWER_TOOLBAR - 12};
}

static void draw_button(struct rect area, const char *label, bool active);

static void draw_viewer(struct rect area) {
    fill(area, 12, 16, 26);
    struct rect bar = {area.x, area.y + area.height - VIEWER_TOOLBAR,
                       area.width, VIEWER_TOOLBAR};
    fill(bar, 24, 30, 46);
    char info[96];
    size_t used = append_text(info, sizeof(info), 0, viewer_name());
    if (viewer_result == IMAGE_OK) {
        used = append_text(info, sizeof(info), used, "  ");
        used = append_decimal(info, sizeof(info), used, viewer_image.width);
        used = append_text(info, sizeof(info), used, "x");
        used = append_decimal(info, sizeof(info), used, viewer_image.height);
        used = append_text(info, sizeof(info), used, " ");
        append_text(info, sizeof(info), used, image_format_name(viewer_format));
    }
    struct rect button = viewer_button_rect(area);
    draw_text_clipped(bar.x + 10, bar.y + (VIEWER_TOOLBAR - CHAR_HEIGHT) / 2,
                      button.x - bar.x - 20, info, 200, 214, 255);
    if (viewer_result == IMAGE_OK) {
        draw_button(button, "SET AS BACKGROUND", false);
    }

    struct rect view = {area.x + 8, area.y + 8, area.width - 16,
                        area.height - VIEWER_TOOLBAR - 16};
    if (view.width <= 0 || view.height <= 0) {
        return;
    }
    if (viewer_result != IMAGE_OK) {
        draw_text_clipped(view.x + 8, view.y + 8, view.width - 16,
                          image_result_text(viewer_result), 255, 120, 120);
        return;
    }
    uint32_t width = viewer_image.width;
    uint32_t height = viewer_image.height;
    if (width > view.width || height > view.height) {
        if ((uint64_t)width * (uint64_t)view.height
            > (uint64_t)height * (uint64_t)view.width) {
            height = (uint32_t)((uint64_t)height * (uint64_t)view.width / width);
            width = (uint32_t)view.width;
        } else {
            width = (uint32_t)((uint64_t)width * (uint64_t)view.height / height);
            height = (uint32_t)view.height;
        }
        width = width == 0 ? 1 : width;
        height = height == 0 ? 1 : height;
    }
    uint8_t red = 12, green = 16, blue = 26;
    appearance_map_color(&red, &green, &blue);
    uint32_t background = (uint32_t)red << 16 | (uint32_t)green << 8 | blue;
    if (viewer_scaled == NULL || viewer_scaled_width != width
        || viewer_scaled_height != height
        || viewer_scaled_background != background) {
        viewer_scaled = appearance_scale_buffer(IMAGE_SLOT_VIEWER,
                                                (size_t)width * height);
        if (viewer_scaled == NULL) {
            draw_text_clipped(view.x + 8, view.y + 8, view.width - 16,
                              image_result_text(IMAGE_NO_MEMORY),
                              255, 120, 120);
            return;
        }
        image_resample(viewer_image.pixels, viewer_image.width, 0, 0,
                       viewer_image.width, viewer_image.height,
                       viewer_scaled, width, width, height);
        /* Transparent parts show the window background. */
        for (size_t i = 0; i < (size_t)width * height; i++) {
            uint32_t pixel = viewer_scaled[i];
            uint32_t alpha = pixel >> 24;
            uint32_t mixed = 0;
            for (unsigned shift = 0; shift < 24; shift += 8) {
                uint32_t a = (pixel >> shift) & 0xff;
                uint32_t b = (background >> shift) & 0xff;
                mixed |= ((a * alpha + b * (255 - alpha) + 127) / 255) << shift;
            }
            viewer_scaled[i] = mixed;
        }
        viewer_scaled_width = width;
        viewer_scaled_height = height;
        viewer_scaled_background = background;
    }
    console_draw_pixels((uint64_t)(view.x + (view.width - width) / 2),
                        (uint64_t)(view.y + (view.height - height) / 2),
                        width, height, viewer_scaled, width);
}

static void viewer_key(char character) {
    if (character == KEY_RIGHT || character == ' ') {
        viewer_step(1);
    } else if (character == KEY_LEFT) {
        viewer_step(-1);
    } else if ((character == 'b' || character == 'B')
               && viewer_result == IMAGE_OK) {
        viewer_set_background();
    }
}

static void viewer_click(struct rect area, int32_t x, int32_t y) {
    if (viewer_result == IMAGE_OK
        && rect_contains(viewer_button_rect(area), x, y)) {
        viewer_set_background();
    }
}

/* ------------------------------------------------------------- avatars */

/*
 * An account's picture in a circle, or its initial on a coloured disc.
 * (r, g, b) is the colour behind it, in the Ocean palette.
 */
static void draw_avatar(int64_t x, int64_t y, int64_t size, size_t account,
                        uint8_t red, uint8_t green, uint8_t blue) {
    static uint32_t buffer[ACCOUNT_PICTURE_SIZE * ACCOUNT_PICTURE_SIZE];
    if (size <= 0 || size > ACCOUNT_PICTURE_SIZE || x < 0 || y < 0
        || account >= accounts_count()) {
        return;
    }
    appearance_map_color(&red, &green, &blue);
    uint32_t background = (uint32_t)red << 16 | (uint32_t)green << 8 | blue;
    const uint32_t *picture = appearance_account_picture(account);
    const char *name = accounts_name(account);
    uint32_t disc = 0;
    if (picture != NULL) {
        if (size == ACCOUNT_PICTURE_SIZE) {
            for (size_t i = 0; i < ACCOUNT_PICTURE_SIZE * ACCOUNT_PICTURE_SIZE;
                 i++) {
                buffer[i] = picture[i];
            }
        } else {
            image_resample(picture, ACCOUNT_PICTURE_SIZE, 0, 0,
                           ACCOUNT_PICTURE_SIZE, ACCOUNT_PICTURE_SIZE, buffer,
                           (uint32_t)size, (uint32_t)size, (uint32_t)size);
        }
    } else {
        static const uint32_t colors[] = {
            0x3f7fd8, 0x2fa37a, 0x9a5fd0, 0xd0566e, 0xd88a32, 0x3aa0b8,
        };
        uint32_t hash = 2166136261u; /* FNV-1a, case-insensitive */
        for (size_t i = 0; name[i] != '\0'; i++) {
            char c = name[i];
            hash ^= (uint32_t)(uint8_t)(c >= 'a' && c <= 'z' ? c - 32 : c);
            hash *= 16777619u;
        }
        disc = colors[hash % (sizeof(colors) / sizeof(colors[0]))];
    }
    int64_t outer = (size + 1) * (size + 1);
    int64_t inner = (size - 1) * (size - 1);
    for (int64_t row = 0; row < size; row++) {
        for (int64_t column = 0; column < size; column++) {
            int64_t dx = 2 * column + 1 - size;
            int64_t dy = 2 * row + 1 - size;
            int64_t distance = dx * dx + dy * dy;
            uint32_t alpha = distance <= inner ? 255
                           : distance >= outer ? 0
                           : (uint32_t)((outer - distance) * 255
                                        / (outer - inner));
            uint32_t *pixel = &buffer[row * size + column];
            uint32_t color = picture != NULL ? *pixel : 0xff000000u | disc;
            alpha = alpha * (color >> 24) / 255;
            uint32_t mixed = 0;
            for (unsigned shift = 0; shift < 24; shift += 8) {
                uint32_t a = (color >> shift) & 0xff;
                uint32_t b = (background >> shift) & 0xff;
                mixed |= ((a * alpha + b * (255 - alpha) + 127) / 255) << shift;
            }
            *pixel = mixed;
        }
    }
    console_draw_pixels((uint64_t)x, (uint64_t)y, (uint64_t)size,
                        (uint64_t)size, buffer, (uint64_t)size);
    if (picture == NULL && name[0] != '\0') {
        char initial[2] = {name[0], '\0'};
        if (initial[0] >= 'a' && initial[0] <= 'z') {
            initial[0] = (char)(initial[0] - 32);
        }
        /* The glyph is drawn at double size; centre it. */
        console_draw_text((uint64_t)(x + (size - CHAR_WIDTH) / 2 + 1),
                          (uint64_t)(y + (size - CHAR_HEIGHT) / 2),
                          initial, 255, 255, 255);
    }
}

static struct rect files_list_area(struct rect area) {
    int64_t sidebar = area.width >= 480 ? FILES_SIDEBAR_WIDTH : 0;
    return (struct rect){area.x + sidebar, area.y,
                         area.width - sidebar, area.height};
}

static struct rect files_place_rect(struct rect area, size_t slot) {
    return (struct rect){area.x + 6, area.y + 8 + (int64_t)slot * LINE_HEIGHT,
                         FILES_SIDEBAR_WIDTH - 12, LINE_HEIGHT};
}

/* Toolbar: BACK, FORWARD and UP buttons, then the address bar. */
#define FILES_NAV_BUTTONS 3
#define FILES_NAV_WIDTH 30

static struct rect files_nav_rect(struct rect list, size_t index) {
    return (struct rect){list.x + 6 + (int64_t)index * (FILES_NAV_WIDTH + 4),
                         list.y + 6, FILES_NAV_WIDTH, 26};
}

static struct rect files_address_rect(struct rect list) {
    int64_t x = list.x + 6 + FILES_NAV_BUTTONS * (FILES_NAV_WIDTH + 4);
    return (struct rect){x, list.y + 6, list.x + list.width - 6 - x, 26};
}

static bool files_nav_enabled(size_t index) {
    return index == 0 ? files_back.count != 0
         : index == 1 ? files_forward.count != 0
         : !files_at_root();
}

static struct rect files_line_rect(struct rect list, size_t index) {
    return (struct rect){list.x + 6,
                         list.y + FILES_LIST_TOP + (int64_t)index * LINE_HEIGHT,
                         list.width - 12, LINE_HEIGHT};
}

static size_t files_visible_rows(struct rect list) {
    int64_t rows = (list.height - FILES_LIST_TOP - LINE_HEIGHT) / LINE_HEIGHT;
    return rows > 0 ? (size_t)rows : 0;
}

/* Keeps the selection inside the list and scrolled into view. */
static void files_clamp(struct rect list) {
    size_t count = files_row_count();
    if (count == 0) {
        files_selection = 0;
        files_scroll = 0;
        return;
    }
    if (files_selection >= count) {
        files_selection = count - 1;
    }
    size_t visible = files_visible_rows(list);
    if (visible == 0) {
        files_scroll = files_selection;
        return;
    }
    if (files_selection < files_scroll) {
        files_scroll = files_selection;
    } else if (files_selection >= files_scroll + visible) {
        files_scroll = files_selection - visible + 1;
    }
    if (files_scroll + visible > count) {
        files_scroll = count > visible ? count - visible : 0;
    }
}

/* Longest sidebar place that contains the current folder. */
static size_t files_active_place(void) {
    size_t best = 0;
    size_t best_length = 0;
    for (size_t i = 0; i < files_place_count; i++) {
        const char *place = files_places[i].path;
        size_t length = text_length(place);
        if (length > files_path_length || length <= best_length) {
            continue;
        }
        bool prefix = true;
        for (size_t j = 0; j < length; j++) {
            prefix = prefix && files_path[j] == place[j];
        }
        if (prefix && (length == 1 || length == files_path_length
                       || files_path[length] == '/')) {
            best = i;
            best_length = length;
        }
    }
    return best;
}

static void draw_files(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    struct rect list = files_list_area(area);
    if (list.x != area.x) {
        struct rect sidebar = {area.x, area.y, FILES_SIDEBAR_WIDTH,
                               area.height};
        fill(sidebar, 18, 23, 36);
        size_t active = files_active_place();
        size_t slot = 0;
        for (size_t i = 0; i < files_place_count; i++) {
            if (!files_place_visible(i)) {
                continue;
            }
            struct rect line = files_place_rect(area, slot++);
            if (i == active) {
                fill(line, 46, 62, 96);
            }
            if (files_drop_place == i) {
                fill(line, 70, 100, 160); /* drop target while dragging */
            }
            /* Group titles in the accent colour, their places indented. */
            bool heading = files_places[i].heading;
            int64_t indent = heading ? 6 : 18;
            draw_text_clipped(line.x + indent, line.y + 3,
                              line.width - indent - 6, files_places[i].label,
                              heading ? 151 : 230, heading ? 190 : 238,
                              heading ? 235 : 255);
        }
    }

    /* Toolbar: navigation buttons, then the address bar. */
    static const char *const nav_labels[FILES_NAV_BUTTONS] = {"<", ">", "^"};
    for (size_t i = 0; i < FILES_NAV_BUTTONS; i++) {
        struct rect button = files_nav_rect(list, i);
        bool enabled = files_nav_enabled(i);
        fill(button, enabled ? 46 : 32, enabled ? 62 : 38, enabled ? 96 : 52);
        draw_text_clipped(button.x + (FILES_NAV_WIDTH - CHAR_WIDTH) / 2 + 1,
                          button.y + 4, CHAR_WIDTH, nav_labels[i],
                          enabled ? 230 : 90, enabled ? 238 : 100,
                          enabled ? 255 : 120);
    }
    struct rect bar = files_address_rect(list);
    if (files_address_editing) {
        fill(bar, 110, 160, 255);
        struct rect inner = {bar.x + 2, bar.y + 2, bar.width - 4,
                             bar.height - 4};
        fill(inner, 32, 40, 62);
        /* Show the end of long text, where the caret is. */
        int64_t columns = (inner.width - 12) / CHAR_WIDTH;
        size_t shown_columns = columns > 1 ? (size_t)columns - 1 : 0;
        size_t start = files_address_length > shown_columns
                     ? files_address_length - shown_columns : 0;
        char shown[FILES_PATH_CAPACITY + 2];
        size_t length = 0;
        for (size_t i = start; i < files_address_length; i++) {
            shown[length++] = files_address[i];
        }
        if (focused && (timer_ticks() / 50) % 2 == 0) {
            shown[length++] = '_';
        }
        shown[length] = '\0';
        draw_text_clipped(inner.x + 4, bar.y + 4, inner.width - 8, shown,
                          240, 245, 255);
    } else {
        char count_text[32];
        size_t count_length = 0;
        if (files_marked_count > 1) {
            count_length = append_decimal(count_text, sizeof(count_text), 0,
                                          files_marked_count);
            count_length = append_text(count_text, sizeof(count_text),
                                       count_length, " OF ");
        }
        count_length = append_decimal(count_text, sizeof(count_text),
                                      count_length, files_count);
        append_text(count_text, sizeof(count_text), count_length,
                    files_marked_count > 1 ? " SELECTED"
                    : files_count == 1 ? " ITEM" : " ITEMS");
        int64_t count_width = (int64_t)text_length(count_text) * CHAR_WIDTH;
        fill(bar, 32, 40, 62);
        /* A long path shows its end; that is the folder you are in. */
        int64_t columns = (bar.width - count_width - 24) / CHAR_WIDTH;
        size_t start = columns > 0 && files_path_length > (size_t)columns
                     ? files_path_length - (size_t)columns : 0;
        draw_text_clipped(bar.x + 6, bar.y + 4, bar.width - count_width - 24,
                          files_path + start, 230, 238, 255);
        draw_text_clipped(bar.x + bar.width - count_width - 6, bar.y + 4,
                          count_width, count_text, 151, 190, 235);
    }

    files_clamp(list);
    size_t rows = files_row_count();
    size_t visible = files_visible_rows(list);
    bool drives = files_in_drives();
    /* THIS PC shows filesystem, size and path; folders show size only. */
    int64_t detail_width = (drives ? 30 : 10) * CHAR_WIDTH;
    if (drives && detail_width > list.width / 2) {
        detail_width = list.width / 2;
    }
    for (size_t row = files_scroll; row < rows
         && row < files_scroll + visible; row++) {
        struct rect line = files_line_rect(list, row - files_scroll);
        char text[TERMINAL_COLUMNS];
        char detail[48];
        detail[0] = '\0';
        bool directory = true;
        if (drives) {
            const struct storage_volume *drive = &files_drives[row];
            append_text(text, sizeof(text), 0, files_entries[row].name);
            directory = drive->path[0] != 0;
            size_t used = append_text(detail, sizeof(detail), 0,
                                      storage_filesystem_name(
                                          drive->filesystem));
            while (used < 14) {
                detail[used++] = ' ';
            }
            detail[used] = '\0';
            char size[16];
            storage_format_size(drive->sectors, size, sizeof(size));
            used = append_text(detail, sizeof(detail), used, size);
            while (used < 23) {
                detail[used++] = ' ';
            }
            detail[used] = '\0';
            if (directory) {
                append_text(detail, sizeof(detail), used, drive->path);
            }
        } else if (!files_at_root() && row == 0) {
            append_text(text, sizeof(text), 0, "..");
        } else {
            const struct files_entry *entry =
                &files_entries[row - (files_at_root() ? 0 : 1)];
            size_t length = append_text(text, sizeof(text), 0, entry->name);
            directory = entry->directory;
            if (directory) {
                append_text(text, sizeof(text), length, "/");
                append_text(detail, sizeof(detail), 0, "FOLDER");
            } else {
                size_t size = entry->size;
                const char *unit = " B";
                if (size >= 10 * 1024 * 1024) {
                    size /= 1024 * 1024;
                    unit = " MB";
                } else if (size >= 10 * 1024) {
                    size /= 1024;
                    unit = " KB";
                }
                size_t used = append_decimal(detail, sizeof(detail), 0, size);
                append_text(detail, sizeof(detail), used, unit);
            }
        }
        if (row == files_drop_row) {
            fill(line, 90, 130, 200); /* drop target while dragging */
        } else if (files_row_selected(row)) {
            fill(line, focused ? 70 : 52, focused ? 100 : 66,
                 focused ? 160 : 100);
        } else if (row % 2 == 0) {
            fill(line, 30, 38, 58);
        }
        if (files_marked_count != 0 && row == files_selection && focused) {
            /* The cursor inside a multi-selection: a thin frame. */
            fill((struct rect){line.x, line.y, line.width, 1}, 151, 190, 235);
            fill((struct rect){line.x, line.y + line.height - 1, line.width,
                               1}, 151, 190, 235);
        }
        if (directory) {
            draw_text_clipped(line.x + 6, line.y + 3,
                              line.width - detail_width - 18, text,
                              250, 220, 140);
        } else if (drives) {
            /* A drive OPOS cannot open. */
            draw_text_clipped(line.x + 6, line.y + 3,
                              line.width - detail_width - 18, text,
                              140, 150, 175);
        } else {
            draw_text_clipped(line.x + 6, line.y + 3,
                              line.width - detail_width - 18, text,
                              230, 238, 255);
        }
        draw_text_clipped(line.x + line.width - detail_width - 6, line.y + 3,
                          detail_width, detail, 151, 190, 235);
    }
    if (rows == 0) {
        draw_text_clipped(list.x + 12, list.y + FILES_LIST_TOP + 4,
                          list.width - 24,
                          drives ? "NO DISKS FOUND" : "THIS FOLDER IS EMPTY",
                          151, 190, 235);
    }
    if (files_prompt_kind != FILES_PROMPT_NONE) {
        files_draw_prompt(list);
        return;
    }
    if (files_picker.owner != 0 && files_picker.result == 0) {
        struct rect line = {list.x + 6,
                            list.y + list.height - LINE_HEIGHT - 1,
                            list.width - 12, LINE_HEIGHT};
        fill(line, 54, 73, 108);
        char message[192];
        size_t used = append_text(message, sizeof(message), 0,
                                  files_picker.name);
        if (files_picker.save && files_picker.replace_asked) {
            used = append_text(message, sizeof(message), used, ": ");
            used = append_text(message, sizeof(message), used,
                               files_picker.save_name);
            append_text(message, sizeof(message), used,
                        " EXISTS. ENTER REPLACES IT; ESC CANCELS");
        } else if (files_picker.save) {
            used = append_text(message, sizeof(message), used,
                               ": SAVE AS ");
            used = append_text(message, sizeof(message), used,
                               files_picker.save_name);
            if ((timer_ticks() / 50) % 2 == 0) {
                used = append_text(message, sizeof(message), used, "_");
            }
            append_text(message, sizeof(message), used,
                        "  (ENTER SAVES; ESC CANCELS)");
        } else {
            append_text(message, sizeof(message), used,
                        ": CHOOSE FILE TO READ (ENTER); ESC CANCELS");
        }
        draw_text_clipped(line.x + 6, line.y + 3, line.width - 12,
                          message, 240, 245, 255);
        return;
    }
    /* THIS PC: the selected drive's disk, e.g. "DISK 2 PARTITION 1:
       VMWARE VIRTUAL S (SCSI TARGET 1)". */
    char drive_hint[TERMINAL_COLUMNS];
    drive_hint[0] = '\0';
    const char *hint_model = NULL;
    char hint_location[32];
    hint_location[0] = 0;
    bool hint_known = false;
    const struct storage_volume *hint_drive = NULL;
    if (drives && !files_address_editing && files_selection < files_count) {
        hint_drive = &files_drives[files_selection];
        struct block_disk_info disk_info;
        struct optical_drive_info optical_info;
        if (hint_drive->optical
            && optical_drive_info(hint_drive->disk, &optical_info)) {
            hint_model = optical_info.model;
            text_copy(hint_location, sizeof(hint_location),
                      optical_info.location);
            hint_known = true;
        } else if (!hint_drive->optical
                   && block_disk_info(hint_drive->disk, &disk_info)) {
            hint_model = disk_info.model;
            text_copy(hint_location, sizeof(hint_location),
                      disk_info.location);
            hint_known = true;
        }
    }
    if (hint_known) {
        const struct storage_volume *drive = hint_drive;
        size_t used = append_text(drive_hint, sizeof(drive_hint), 0,
                                  drive->optical ? "CD/DVD " : "DISK ");
        used = append_decimal(drive_hint, sizeof(drive_hint), used,
                              drive->disk + 1);
        if (drive->partition != 0) {
            used = append_text(drive_hint, sizeof(drive_hint), used,
                               " PARTITION ");
            used = append_decimal(drive_hint, sizeof(drive_hint), used,
                                  drive->partition);
        }
        used = append_text(drive_hint, sizeof(drive_hint), used, ": ");
        if (hint_model != NULL && hint_model[0] != 0) {
            used = append_text(drive_hint, sizeof(drive_hint), used,
                               hint_model);
            used = append_text(drive_hint, sizeof(drive_hint), used, " (");
            used = append_text(drive_hint, sizeof(drive_hint), used,
                               hint_location);
            append_text(drive_hint, sizeof(drive_hint), used, ")");
        } else {
            append_text(drive_hint, sizeof(drive_hint), used,
                        hint_location);
        }
    }
    const char *hint = drive_hint[0] != '\0' ? drive_hint
        : files_address_editing
        ? "ENTER: GO  ESC: CANCEL  RELATIVE PATHS AND .. WORK"
        : files_skipped != 0
        ? "SOME ITEMS ARE NOT SHOWN (NAME OR COUNT LIMIT)"
        : "ENTER: OPEN  BACKSPACE: UP  CTRL+L: PATH  SHIFT+F10: MENU";
    draw_text_clipped(list.x + 12, list.y + list.height - LINE_HEIGHT + 2,
                      list.width - 24, hint, 120, 140, 175);
}

/* Settings > ABOUT (it used to be the System Info window). */
static void draw_about(struct rect area) {
    char memory[48] = "USABLE MEMORY: ";
    size_t length = append_decimal(memory, sizeof(memory), 15,
                                   memory_total_pages() * 4096 / (1024 * 1024));
    append_text(memory, sizeof(memory), length, " MB");
    char uptime[48] = "UPTIME: ";
    length = append_decimal(uptime, sizeof(uptime), 8, timer_ticks() / 100);
    append_text(uptime, sizeof(uptime), length, " SECONDS");
    char screen[48] = "SCREEN: ";
    length = append_decimal(screen, sizeof(screen), 8, console_screen_width());
    length = append_text(screen, sizeof(screen), length, " X ");
    append_decimal(screen, sizeof(screen), length, console_screen_height());
    char disks[48] = "DISKS: ";
    append_decimal(disks, sizeof(disks), 7, block_disk_count());
    char user[48] = "SIGNED IN AS: ";
    size_t me = accounts_current();
    append_text(user, sizeof(user), 14,
                installer_available() ? "LIVE SESSION"
                : me != ACCOUNT_NONE ? accounts_name(me) : "NO ACCOUNT");

    char version[48] = "OPOS ";
    length = append_text(version, sizeof(version), 5,
                         update_current_version());
    append_text(version, sizeof(version), length, " X86-64");
    const char *lines[] = {
        version, user, memory, uptime, screen,
        svga_available() ? "DISPLAY: VMWARE SVGA II"
                         : "DISPLAY: FIRMWARE FRAMEBUFFER",
        disks, "PIT TIMER: 100 HZ",
        tiled_layout ? "LAYOUT: DWINDLE TILING" : "LAYOUT: FLOATING",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        draw_text_clipped(area.x + 16, area.y + 16 + (int64_t)i * 30,
                          area.width - 32, lines[i],
                          i == 0 ? 151 : 230, i == 0 ? 190 : 238, 255);
    }
}

static void draw_welcome(struct rect area) {
    fill(area, 24, 30, 46);
    const char *lines[] = {
        "WELCOME TO OPOS",
        "",
        "SUPER: START MENU (ARROWS, ENTER, ESC)",
        "TERMINAL COMMAND SHELL: OPOS SHELL",
        "CTRL+REBOOT: BOOT INTO SHELL ONCE",
        "SUPER+ARROWS: FOCUS WINDOW",
        "SUPER+ENTER: TERMINAL  SUPER+E: FILES",
        "SUPER+Q: CLOSE  SUPER+T: TILE/FLOAT",
        "SUPER+I: SETTINGS",
        "RIGHT-CLICK THE TASKBAR FOR ITS OPTIONS",
        "SUPER+TAB: CYCLE FOCUS",
        "CTRL+SHIFT+ESC: TASK MANAGER",
        "DRAG TITLE BARS IN FLOATING MODE",
        "LINUX ELF PROGRAMS RUN FROM FILES",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        draw_text_clipped(area.x + 16, area.y + 16 + (int64_t)i * 26,
                          area.width - 32, lines[i],
                          i == 0 ? 245 : 200, i == 0 ? 248 : 214, 255);
    }
}

enum setting_row_kind {
    ROW_TOGGLE,
    ROW_DATE_FORMAT,
    ROW_YEAR,
    ROW_MONTH,
    ROW_DAY,
    ROW_HOUR,
    ROW_MINUTE,
    ROW_RESOLUTION,
    ROW_THEME,
    ROW_WALLPAPER,
    ROW_WALLPAPER_STYLE,
    ROW_WALLPAPER_BROWSE,
    ROW_TAP_TO_CLICK,
    ROW_SCROLL_DIRECTION,
    ROW_POINTER_SPEED,
    ROW_LAYOUT,
    ROW_TASKBAR_POSITION,
    ROW_TASKBAR_AUTOHIDE,
    ROW_VOLUME,
    ROW_MUTE,
    ROW_SYSTEM_SOUNDS,
    ROW_DO_NOT_DISTURB,
};

static void volume_step(int delta);
static bool desktop_power_off(bool restart);
static void toasts_reset(void);
static void notifications_session_end(void);
static bool center_open;
static void center_show(bool open);
static void updates_notify_available(void);
static void updates_auto_schedule(void);
static void updates_auto_poll(void);
/* Opens Settings at a page (a click on the "OPOS UPDATES" toast). */
static void settings_open_updates(void);

/* Settings pages, listed in the window's sidebar. */
enum settings_category {
    CATEGORY_SYSTEM,
    CATEGORY_ACCOUNTS,
    CATEGORY_DISPLAY,
    CATEGORY_SOUND,
    CATEGORY_APPEARANCE,
    CATEGORY_DESKTOP,
    CATEGORY_DATE_TIME,
    CATEGORY_TOUCHPAD,
    CATEGORY_UPDATES,
    CATEGORY_ABOUT,
    CATEGORY_COUNT
};

static const char *const category_names[CATEGORY_COUNT] = {
    "SYSTEM", "ACCOUNTS", "DISPLAY", "SOUND", "APPEARANCE", "DESKTOP", "DATE & TIME", "TOUCHPAD",
    "UPDATES", "ABOUT",
};

struct setting_row {
    const char *label;
    enum setting_row_kind kind;
    uint8_t setting; /* ROW_TOGGLE only */
    enum settings_category category;
};

static const struct setting_row setting_rows[] = {
    {"OPEN DESKTOP ON BOOT", ROW_TOGGLE, SETTING_AUTOSTART_DESKTOP,
     CATEGORY_SYSTEM},
    {"COLORED TERMINAL MESSAGES", ROW_TOGGLE, SETTING_TERMINAL_COLORS,
     CATEGORY_SYSTEM},    {"RESOLUTION", ROW_RESOLUTION, 0, CATEGORY_DISPLAY},
    {"VOLUME (VOLUME KEYS)", ROW_VOLUME, 0, CATEGORY_SOUND},
    {"MUTE", ROW_MUTE, 0, CATEGORY_SOUND},
    {"SYSTEM SOUNDS", ROW_SYSTEM_SOUNDS, 0, CATEGORY_SOUND},
    {"DO NOT DISTURB (NO NOTIFICATION POPUPS)", ROW_DO_NOT_DISTURB, 0,
     CATEGORY_SOUND},
    {"COLOR THEME", ROW_THEME, 0, CATEGORY_APPEARANCE},
    {"BACKGROUND", ROW_WALLPAPER, 0, CATEGORY_APPEARANCE},
    {"BACKGROUND STYLE", ROW_WALLPAPER_STYLE, 0, CATEGORY_APPEARANCE},
    {"USE YOUR OWN PICTURE (RIGHT-CLICK IT IN FILES)",
     ROW_WALLPAPER_BROWSE, 0, CATEGORY_APPEARANCE},
    {"WINDOW LAYOUT (SUPER+T)", ROW_LAYOUT, 0, CATEGORY_DESKTOP},
    {"TASKBAR POSITION", ROW_TASKBAR_POSITION, 0, CATEGORY_DESKTOP},
    {"AUTO-HIDE TASKBAR (SHOWN WHILE SUPER IS HELD)", ROW_TASKBAR_AUTOHIDE,
     0, CATEGORY_DESKTOP},
    {"12-HOUR CLOCK", ROW_TOGGLE, SETTING_CLOCK_12H, CATEGORY_DATE_TIME},
    {"DATE FORMAT", ROW_DATE_FORMAT, 0, CATEGORY_DATE_TIME},
    {"YEAR", ROW_YEAR, 0, CATEGORY_DATE_TIME},
    {"MONTH", ROW_MONTH, 0, CATEGORY_DATE_TIME},
    {"DAY", ROW_DAY, 0, CATEGORY_DATE_TIME},
    {"HOUR", ROW_HOUR, 0, CATEGORY_DATE_TIME},
    {"MINUTE", ROW_MINUTE, 0, CATEGORY_DATE_TIME},
    {"TAP TO CLICK", ROW_TAP_TO_CLICK, 0, CATEGORY_TOUCHPAD},
    {"TWO-FINGER SCROLLING", ROW_SCROLL_DIRECTION, 0, CATEGORY_TOUCHPAD},
    {"POINTER SPEED", ROW_POINTER_SPEED, 0, CATEGORY_TOUCHPAD},
};
#define SETTING_ROW_TOTAL (sizeof(setting_rows) / sizeof(setting_rows[0]))
#define SETTING_VALUE_WIDTH (18 * CHAR_WIDTH + 12)
#define SETTINGS_SIDEBAR_WIDTH (12 * CHAR_WIDTH + 32)
#define SETTINGS_CATEGORY_HEIGHT 32

static const char *const date_format_names[DATE_FORMAT_COUNT] = {
    "YYYY-MM-DD", "DD.MM.YYYY", "MM/DD/YYYY", "DD/MM/YYYY",
};

/*
 * The page shown, and whether the keyboard is in the sidebar (Up/Down pick
 * a page) or in the page's rows. settings_selection and settings_scroll
 * count rows of the current page only.
 */
static enum settings_category settings_category;
/* The ACCOUNTS page is the accounts manager (see "accounts page"). */
static void draw_accounts(struct rect area, bool focused);
static void accounts_key(char character);
static void accounts_click(struct rect area, int32_t x, int32_t y);
static bool accounts_prompt_active(void);
/* The UPDATES page (see "updates page"). */
static void draw_updates(struct rect area, bool focused);
static void updates_key(char character);
static void updates_click(struct rect area, int32_t x, int32_t y);
static void updates_start(bool install);
static bool updates_checked;
static bool updates_running;
/* The running check was started in the background (updates_auto_poll). */
static bool updates_auto;
/* When the next background check runs; 0 when logged out. */
static uint64_t updates_auto_tick;
/* The OPOS Store window (see "OPOS Store"), shown on the UPDATES page. */
static bool store_running;
static bool store_loaded;
static size_t store_update_count;
static bool settings_in_sidebar = true;
/* The home page (see "settings home"): tiles for the pages and a search. */
static bool settings_home;
static void draw_settings_home(struct rect area, bool focused);
static void settings_home_key(struct rect area, char character);
static void settings_home_click(struct rect area, int32_t x, int32_t y);
static void settings_home_wheel(struct rect area, int32_t notches);
/* First row shown; rows scroll so the selected one stays visible. */
static size_t settings_scroll;

static size_t settings_row_count(void) {
    size_t count = 0;
    for (size_t i = 0; i < SETTING_ROW_TOTAL; i++) {
        count += setting_rows[i].category == settings_category ? 1 : 0;
    }
    return count;
}

/* The page's row number index, as an index into setting_rows. */
static size_t settings_row_index(size_t index) {
    for (size_t i = 0; i < SETTING_ROW_TOTAL; i++) {
        if (setting_rows[i].category == settings_category && index-- == 0) {
            return i;
        }
    }
    return 0;
}

/* Pages the keyboard can enter: those with rows, ACCOUNTS and UPDATES. */
static bool settings_page_has_focus(void) {
    return settings_row_count() != 0 || settings_category == CATEGORY_ACCOUNTS
        || settings_category == CATEGORY_UPDATES;
}

static void settings_show_category(enum settings_category category) {
    settings_category = category;
    settings_selection = 0;
    settings_scroll = 0;
    /* The first visit to UPDATES checks for a new version. */
    if (category == CATEGORY_UPDATES && !updates_checked && !updates_running) {
        updates_start(false);
    }
}

static struct rect settings_sidebar_rect(struct rect area) {
    int64_t width = SETTINGS_SIDEBAR_WIDTH < area.width / 2
                  ? SETTINGS_SIDEBAR_WIDTH : area.width / 2;
    return (struct rect){area.x, area.y, width, area.height};
}

/* Sidebar slot 0 is "< HOME", the pages follow. */
static struct rect settings_sidebar_slot(struct rect area, size_t slot) {
    struct rect sidebar = settings_sidebar_rect(area);
    return (struct rect){sidebar.x + 6,
                         sidebar.y + 10
                             + (int64_t)slot * SETTINGS_CATEGORY_HEIGHT,
                         sidebar.width - 12, SETTINGS_CATEGORY_HEIGHT - 4};
}

static struct rect settings_category_rect(struct rect area, size_t index) {
    return settings_sidebar_slot(area, index + 1);
}

/* The page: the window without the sidebar. */
static struct rect settings_page_rect(struct rect area) {
    struct rect sidebar = settings_sidebar_rect(area);
    return (struct rect){area.x + sidebar.width, area.y,
                         area.width - sidebar.width, area.height};
}

static size_t settings_visible_rows(struct rect page) {
    return page.height >= 76 ? (size_t)(page.height - 76) / 36 + 1 : 1;
}

static struct rect setting_row_rect(struct rect page, size_t index) {
    return (struct rect){page.x + 8,
                         page.y + 44
                             + ((int64_t)index - (int64_t)settings_scroll) * 36,
                         page.width - 16, 32};
}

static void settings_fit(struct rect page) {
    size_t visible = settings_visible_rows(page);
    size_t count = settings_row_count();
    if (settings_selection >= count) {
        settings_selection = count == 0 ? 0 : count - 1;
    }
    if (settings_selection < settings_scroll) {
        settings_scroll = settings_selection;
    } else if (settings_selection >= settings_scroll + visible) {
        settings_scroll = settings_selection + 1 - visible;
    }
    if (settings_scroll + visible > count) {
        settings_scroll = visible >= count ? 0 : count - visible;
    }
}

static struct rect setting_value_rect(struct rect row) {
    return (struct rect){row.x + 8, row.y + 6, SETTING_VALUE_WIDTH, 20};
}

/* Shown when the RTC holds garbage, so the user can still set it. */
static const struct rtc_time rtc_fallback = {2000, 1, 1, 0, 0, 0};

static size_t append_date(char *buffer, size_t capacity, size_t length,
                          const struct rtc_time *time) {
    switch (settings_date_format()) {
    case DATE_FORMAT_DMY_DOT:
        length = append_two_digits(buffer, capacity, length, time->day);
        length = append_text(buffer, capacity, length, ".");
        length = append_two_digits(buffer, capacity, length, time->month);
        length = append_text(buffer, capacity, length, ".");
        return append_decimal(buffer, capacity, length, time->year);
    case DATE_FORMAT_MDY_SLASH:
        length = append_two_digits(buffer, capacity, length, time->month);
        length = append_text(buffer, capacity, length, "/");
        length = append_two_digits(buffer, capacity, length, time->day);
        length = append_text(buffer, capacity, length, "/");
        return append_decimal(buffer, capacity, length, time->year);
    case DATE_FORMAT_DMY_SLASH:
        length = append_two_digits(buffer, capacity, length, time->day);
        length = append_text(buffer, capacity, length, "/");
        length = append_two_digits(buffer, capacity, length, time->month);
        length = append_text(buffer, capacity, length, "/");
        return append_decimal(buffer, capacity, length, time->year);
    default:
        length = append_decimal(buffer, capacity, length, time->year);
        length = append_text(buffer, capacity, length, "-");
        length = append_two_digits(buffer, capacity, length, time->month);
        length = append_text(buffer, capacity, length, "-");
        return append_two_digits(buffer, capacity, length, time->day);
    }
}

/* Appends an hour as 01-12 or 00-23, following the 12-hour setting. */
static size_t append_hour(char *buffer, size_t capacity, size_t length,
                          uint8_t hour) {
    if (settings_get(SETTING_CLOCK_12H)) {
        hour = (uint8_t)(hour % 12 == 0 ? 12 : hour % 12);
    }
    return append_two_digits(buffer, capacity, length, hour);
}

static size_t append_time(char *buffer, size_t capacity, size_t length,
                          const struct rtc_time *time) {
    length = append_hour(buffer, capacity, length, time->hour);
    length = append_text(buffer, capacity, length, ":");
    length = append_two_digits(buffer, capacity, length, time->minute);
    length = append_text(buffer, capacity, length, ":");
    length = append_two_digits(buffer, capacity, length, time->second);
    if (settings_get(SETTING_CLOCK_12H)) {
        length = append_text(buffer, capacity, length,
                             time->hour >= 12 ? " PM" : " AM");
    }
    return length;
}

static void setting_value_text(const struct setting_row *row,
                               const struct rtc_time *now,
                               char *text, size_t capacity) {
    if (row->kind == ROW_WALLPAPER_BROWSE) {
        append_text(text, capacity, 0, "OPEN FILES");
        return;
    }
    size_t length = append_text(text, capacity, 0, "< ");
    struct tp_options touchpad;
    appearance_touchpad(&touchpad);
    switch (row->kind) {
    case ROW_LAYOUT:
        length = append_text(text, capacity, length,
                             tiled_layout ? "TILED" : "FLOATING");
        break;
    case ROW_TASKBAR_POSITION:
        length = append_text(text, capacity, length,
                             appearance_taskbar_name(appearance_taskbar()));
        break;
    case ROW_TASKBAR_AUTOHIDE:
        length = append_text(text, capacity, length,
                             appearance_taskbar_autohide() ? "ON" : "OFF");
        break;
    case ROW_TAP_TO_CLICK:
        length = append_text(text, capacity, length,
                             touchpad.tap_to_click ? "ON" : "OFF");
        break;
    case ROW_VOLUME:
        length = append_decimal(text, capacity, length, sound_volume());
        length = append_text(text, capacity, length, "%");
        break;
    case ROW_MUTE:
        length = append_text(text, capacity, length,
                             sound_muted() ? "ON" : "OFF");
        break;
    case ROW_SYSTEM_SOUNDS:
        length = append_text(text, capacity, length,
                             appearance_system_sounds() ? "ON" : "OFF");
        break;
    case ROW_DO_NOT_DISTURB:
        length = append_text(text, capacity, length,
                             appearance_do_not_disturb() ? "ON" : "OFF");
        break;
    case ROW_SCROLL_DIRECTION:
        length = append_text(text, capacity, length,
                             touchpad.natural_scroll ? "NATURAL"
                                                     : "TRADITIONAL");
        break;
    case ROW_POINTER_SPEED:
        length = append_decimal(text, capacity, length, touchpad.speed);
        length = append_text(text, capacity, length, " OF 10");
        break;
    case ROW_THEME:
        length = append_text(text, capacity, length,
                             appearance_theme_name(appearance_theme()));
        break;
    case ROW_WALLPAPER: {
        char name[24];
        appearance_wallpaper_label(name, sizeof(name));
        length = append_text(text, capacity, length, name);
        break;
    }
    case ROW_WALLPAPER_STYLE:
        length = append_text(text, capacity, length,
                             appearance_wallpaper_style_name(
                                 appearance_wallpaper_style()));
        break;
    case ROW_DATE_FORMAT:
        length = append_text(text, capacity, length,
                             date_format_names[settings_date_format()]);
        break;
    case ROW_YEAR:
        length = append_decimal(text, capacity, length, now->year);
        break;
    case ROW_MONTH:
        length = append_two_digits(text, capacity, length, now->month);
        break;
    case ROW_DAY:
        length = append_two_digits(text, capacity, length, now->day);
        break;
    case ROW_HOUR:
        length = append_hour(text, capacity, length, now->hour);
        if (settings_get(SETTING_CLOCK_12H)) {
            length = append_text(text, capacity, length,
                                 now->hour >= 12 ? " PM" : " AM");
        }
        break;
    case ROW_MINUTE:
        length = append_two_digits(text, capacity, length, now->minute);
        break;
    case ROW_RESOLUTION: {
        uint32_t width = 0, height = 0;
        size_t mode = svga_current_mode();
        if (!svga_available()) {
            /* Boot resolution: the installed limine.conf's choice, or the
               running size when OPOS is not installed. */
            if (!boot_display_configured(&width, &height)) {
                boot_display_running(&width, &height);
            }
            if (width == 0) {
                length = append_text(text, capacity, length, "DEFAULT");
            } else {
                length = append_decimal(text, capacity, length, width);
                length = append_text(text, capacity, length, "x");
                length = append_decimal(text, capacity, length, height);
            }
        } else if (vmware_autofit_enabled()) {
            length = append_text(text, capacity, length, "VM AUTOFIT");
        } else if (mode == 0) {
            length = append_text(text, capacity, length, "DEFAULT");
        } else if (svga_mode_size(mode, &width, &height)) {
            length = append_decimal(text, capacity, length, width);
            length = append_text(text, capacity, length, "x");
            length = append_decimal(text, capacity, length, height);
        }
        break;
    }
    default:
        break;
    }
    append_text(text, capacity, length, " >");
}

static void draw_settings(struct rect area, bool focused) {
    if (settings_home) {
        draw_settings_home(area, focused);
        return;
    }
    fill(area, 24, 30, 46);
    struct rect sidebar = settings_sidebar_rect(area);
    fill(sidebar, 30, 38, 58);
    struct rect home = settings_sidebar_slot(area, 0);
    draw_text_clipped(home.x + 10, home.y + (home.height - CHAR_HEIGHT) / 2,
                      home.width - 20, "< HOME", 151, 190, 255);
    for (size_t i = 0; i < CATEGORY_COUNT; i++) {
        struct rect item = settings_category_rect(area, i);
        if (item.y + item.height > sidebar.y + sidebar.height) {
            break;
        }
        if (i == settings_category) {
            bool active = focused && settings_in_sidebar;
            fill(item, active ? 70 : 52, active ? 100 : 66,
                 active ? 160 : 100);
        }
        draw_text_clipped(item.x + 10, item.y + (item.height - CHAR_HEIGHT) / 2,
                          item.width - 20, category_names[i],
                          230, 238, 255);
    }

    struct rect page = settings_page_rect(area);
    size_t count = settings_row_count();
    const char *hint = settings_in_sidebar || !settings_page_has_focus()
        ? "UP/DOWN: PAGE  TAB: OPEN  ESC: HOME"
        : settings_category == CATEGORY_ACCOUNTS
        ? "N R P A I DEL: ACTIONS  TAB: PAGES"
        : settings_category == CATEGORY_UPDATES
        ? "LEFT/RIGHT: BUTTON  ENTER: PRESS  TAB: PAGES"
        : "LEFT/RIGHT: CHANGE  TAB: PAGES";
    draw_text_clipped(page.x + 16, page.y + 14, page.width - 32, hint,
                      151, 190, 235);
    if (settings_category == CATEGORY_ACCOUNTS) {
        draw_accounts((struct rect){page.x, page.y + 32, page.width,
                                    page.height - 32},
                      focused && !settings_in_sidebar);
        return;
    }
    if (settings_category == CATEGORY_UPDATES) {
        draw_updates((struct rect){page.x, page.y + 32, page.width,
                                   page.height - 32},
                     focused && !settings_in_sidebar);
        return;
    }
    if (settings_category == CATEGORY_ABOUT) {
        draw_about((struct rect){page.x, page.y + 32, page.width,
                                 page.height - 32});
        return;
    }
    struct rtc_time now;
    if (!rtc_read(&now)) {
        now = rtc_fallback;
    }
    int64_t bottom = page.y + page.height;
    settings_fit(page);
    for (size_t i = settings_scroll; i < count; i++) {
        struct rect row = setting_row_rect(page, i);
        if (row.y + row.height > bottom) {
            break;
        }
        const struct setting_row *setting = &setting_rows[settings_row_index(i)];
        if (focused && !settings_in_sidebar && i == settings_selection) {
            fill(row, 43, 56, 84);
        }
        struct rect value = setting_value_rect(row);
        if (setting->kind == ROW_TOGGLE) {
            bool on = settings_get(setting->setting);
            fill(value, on ? 70 : 60, on ? 160 : 66, on ? 110 : 88);
            draw_text_clipped(value.x + 6, value.y + 1, value.width - 12,
                              on ? "ON" : "OFF", 255, 255, 255);
        } else {
            char text[32];
            setting_value_text(setting, &now, text, sizeof(text));
            fill(value, 52, 66, 100);
            draw_text_clipped(value.x + 6, value.y + 1, value.width - 12,
                              text, 255, 255, 255);
        }
        int64_t label_x = value.x + value.width + 16;
        draw_text_clipped(label_x, row.y + 7, row.x + row.width - label_x - 8,
                          setting->label, 230, 238, 255);
    }
    /* Only the SYSTEM page holds machine-wide settings (OPOS.CFG/CMOS);
       the other pages are saved per account. */
    struct rect footer = setting_row_rect(page, count);
    if (settings_category == CATEGORY_SYSTEM
        && footer.y + CHAR_HEIGHT + 12 <= bottom) {
        bool disk = fat16_system_mounted();
        draw_text_clipped(page.x + 16, footer.y + 12, page.width - 32,
                          disk ? "SAVED TO OPOS.CFG ON THE DISK"
                               : "NO FAT DISK: SAVED IN CMOS ONLY",
                          disk ? 110 : 240, disk ? 140 : 205,
                          disk ? 180 : 120);
    }
}

static bool leap_year(uint16_t year) {
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static uint8_t days_in_month(uint16_t year, uint8_t month) {
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30,
                                     31, 31, 30, 31, 30, 31};
    return month == 2 && leap_year(year) ? 29 : days[month - 1];
}

/* Steps value by delta, wrapping inside [low, high]. */
static int wrap_step(int value, int delta, int low, int high) {
    int span = high - low + 1;
    return low + ((value - low + delta) % span + span) % span;
}

/*
 * Steps through DEFAULT, the fixed sizes and (in VMware) AUTOFIT, skipping
 * sizes the adapter cannot show. Applies and saves the choice. Choice
 * index svga_mode_count() stands for AUTOFIT.
 */
/*
 * Without the SVGA adapter: steps through DEFAULT and the firmware's modes
 * and writes the choice into the installed limine.conf for the next boot.
 */
static void settings_change_boot_resolution(int delta) {
    uint32_t width;
    uint32_t height;
    if (!boot_display_configured(&width, &height)) {
        set_status("INSTALL OPOS TO CHANGE THE RESOLUTION");
        return;
    }
    int count = (int)boot_display_mode_count();
    int current = 0; /* DEFAULT, or a size the firmware does not list */
    for (int i = 0; i < count && width != 0; i++) {
        uint32_t mode_width;
        uint32_t mode_height;
        if (boot_display_mode_size((size_t)i, &mode_width, &mode_height)
            && mode_width == width && mode_height == height) {
            current = i + 1;
        }
    }
    int choice = wrap_step(current, delta < 0 ? -1 : 1, 0, count);
    width = 0;
    height = 0;
    if (choice != 0) {
        boot_display_mode_size((size_t)choice - 1, &width, &height);
    }
    enum boot_display_result result = boot_display_configure(width, height);
    if (result == BOOT_DISPLAY_NOT_ADMIN) {
        set_status("ONLY AN ADMINISTRATOR CAN CHANGE THE RESOLUTION");
    } else if (result != BOOT_DISPLAY_OK) {
        set_status(result == BOOT_DISPLAY_NOT_INSTALLED
                   ? "INSTALL OPOS TO CHANGE THE RESOLUTION"
                   : "SAVING THE BOOT MENU FAILED");
    } else {
        set_status("THE NEW RESOLUTION APPLIES AFTER A RESTART");
    }
}

static void settings_change_resolution(int delta) {
    if (!svga_available()) {
        settings_change_boot_resolution(delta);
        return;
    }
    int count = (int)svga_mode_count();
    int choices = count + 1;
    int current = vmware_autofit_enabled() ? count
                : (int)svga_current_mode(); /* custom size reads as -1 */
    int choice = current;
    for (int step = 0; step < choices; step++) {
        choice = wrap_step(choice, delta < 0 ? -1 : 1, 0, choices - 1);
        if (choice == count ? vmware_autofit_available()
                            : svga_mode_supported((size_t)choice)) {
            break;
        }
    }
    if (choice == current) {
        return;
    }
    if (choice == count) {
        vmware_set_autofit(true);
        settings_set_display_mode(VMWARE_DISPLAY_AUTOFIT);
    } else {
        vmware_set_autofit(false);
        if (!svga_set_mode((size_t)choice)) {
            set_status("DISPLAY MODE COULD NOT BE SET");
            return;
        }
        settings_set_display_mode((uint8_t)choice);
    }
    windows_fit_screen();
}

/* Changes a setting row by delta (+1/-1). Toggles ignore the direction. */
static void settings_change(size_t index, int delta) {
    const struct setting_row *row = &setting_rows[index];
    if (row->kind == ROW_TOGGLE) {
        settings_set(row->setting, !settings_get(row->setting));
        return;
    }
    if (row->kind == ROW_DATE_FORMAT) {
        settings_set_date_format((enum date_format)wrap_step(
            settings_date_format(), delta, 0, DATE_FORMAT_COUNT - 1));
        return;
    }
    if (row->kind == ROW_RESOLUTION) {
        settings_change_resolution(delta);
        return;
    }
    if (row->kind == ROW_LAYOUT) {
        layout_toggle();
        return;
    }
    if (row->kind == ROW_TASKBAR_POSITION) {
        taskbar_move((enum taskbar_position)wrap_step(
            appearance_taskbar(), delta, 0, TASKBAR_POSITION_COUNT - 1));
        return;
    }
    if (row->kind == ROW_TASKBAR_AUTOHIDE) {
        taskbar_set_autohide(!appearance_taskbar_autohide());
        return;
    }
    if (row->kind == ROW_VOLUME) {
        volume_step(delta);
        return;
    }
    if (row->kind == ROW_MUTE) {
        sound_set_muted(!sound_muted());
        return;
    }
    if (row->kind == ROW_DO_NOT_DISTURB) {
        appearance_set_do_not_disturb(!appearance_do_not_disturb());
        return;
    }
    if (row->kind == ROW_SYSTEM_SOUNDS) {
        appearance_set_system_sounds(!appearance_system_sounds());
        /* Turning them on lets the person hear the level. */
        system_sound_play(SYSTEM_SOUND_NOTIFICATION);
        return;
    }
    if (row->kind == ROW_TAP_TO_CLICK || row->kind == ROW_SCROLL_DIRECTION
        || row->kind == ROW_POINTER_SPEED) {
        struct tp_options touchpad;
        appearance_touchpad(&touchpad);
        if (row->kind == ROW_TAP_TO_CLICK) {
            touchpad.tap_to_click = !touchpad.tap_to_click;
        } else if (row->kind == ROW_SCROLL_DIRECTION) {
            touchpad.natural_scroll = !touchpad.natural_scroll;
        } else {
            int speed = touchpad.speed + (delta < 0 ? -1 : 1);
            touchpad.speed = (uint8_t)(speed < TP_SPEED_MIN ? TP_SPEED_MIN
                                       : speed > TP_SPEED_MAX ? TP_SPEED_MAX
                                                              : speed);
        }
        appearance_set_touchpad(&touchpad);
        if (!i2c_hid_multitouch()) {
            set_status("NO MULTI-TOUCH TOUCHPAD FOUND; SAVED FOR LATER");
        }
        return;
    }
    if (row->kind == ROW_THEME) {
        appearance_set_theme((enum theme)wrap_step(appearance_theme(), delta,
                                                   0, THEME_COUNT - 1));
        return;
    }
    if (row->kind == ROW_WALLPAPER) {
        appearance_cycle_wallpaper(delta);
        return;
    }
    if (row->kind == ROW_WALLPAPER_STYLE) {
        appearance_set_wallpaper_style((enum wallpaper_style)wrap_step(
            appearance_wallpaper_style(), delta, 0,
            WALLPAPER_STYLE_COUNT - 1));
        return;
    }
    if (row->kind == ROW_WALLPAPER_BROWSE) {
        files_browse_pictures();
        return;
    }
    struct rtc_time now;
    if (!rtc_read(&now)) {
        now = rtc_fallback;
    }
    if (now.year < 2000 || now.year > 2099) {
        now.year = 2000;
    }
    switch (row->kind) {
    case ROW_YEAR:
        now.year = (uint16_t)wrap_step(now.year, delta, 2000, 2099);
        break;
    case ROW_MONTH:
        now.month = (uint8_t)wrap_step(now.month, delta, 1, 12);
        break;
    case ROW_DAY:
        now.day = (uint8_t)wrap_step(now.day, delta, 1,
                                     days_in_month(now.year, now.month));
        break;
    case ROW_HOUR:
        now.hour = (uint8_t)wrap_step(now.hour, delta, 0, 23);
        break;
    case ROW_MINUTE:
        now.minute = (uint8_t)wrap_step(now.minute, delta, 0, 59);
        now.second = 0;
        break;
    default:
        return;
    }
    uint8_t last_day = days_in_month(now.year, now.month);
    if (now.day > last_day) {
        now.day = last_day;
    }
    (void)rtc_write(&now);
}

/*
 * Keys: in the sidebar Up/Down pick a page and Tab, Enter or Right open
 * it; in a page Up/Down pick a row, Enter/Space/Right and Left change it,
 * and Tab or Esc go back to the sidebar. Page Up/Down switch pages from
 * anywhere. On the ACCOUNTS page the other keys go to the accounts
 * manager, and all keys do while it asks for a name or password.
 */
static void settings_key(struct rect area, char character) {
    if (settings_home) {
        settings_home_key(area, character);
        return;
    }
    size_t count = settings_row_count();
    bool accounts_page = settings_category == CATEGORY_ACCOUNTS
                       && !settings_in_sidebar;
    if (accounts_page && accounts_prompt_active()) {
        accounts_key(character); /* typing a name or password */
        return;
    }
    if (character == KEY_PAGE_UP || character == KEY_PAGE_DOWN) {
        settings_show_category((enum settings_category)wrap_step(
            settings_category, character == KEY_PAGE_UP ? -1 : 1, 0,
            CATEGORY_COUNT - 1));
        settings_in_sidebar = !settings_page_has_focus();
        return;
    }
    if (settings_in_sidebar || !settings_page_has_focus()) {
        settings_in_sidebar = true;
        if (character == KEY_UP || character == KEY_DOWN) {
            settings_show_category((enum settings_category)wrap_step(
                settings_category, character == KEY_UP ? -1 : 1, 0,
                CATEGORY_COUNT - 1));
        } else if ((character == '\t' || character == '\n'
                    || character == KEY_RIGHT) && settings_page_has_focus()) {
            settings_in_sidebar = false;
        } else if (character == KEY_ESCAPE) {
            settings_home = true;
        }
        return;
    }
    if (character == '\t' || character == KEY_ESCAPE) {
        settings_in_sidebar = true;
    } else if (accounts_page) {
        accounts_key(character);
    } else if (settings_category == CATEGORY_UPDATES) {
        updates_key(character);
    } else if (character == KEY_UP) {
        settings_selection = (settings_selection + count - 1) % count;
    } else if (character == KEY_DOWN) {
        settings_selection = (settings_selection + 1) % count;
    } else if (character == '\n' || character == ' '
               || character == KEY_RIGHT) {
        settings_change(settings_row_index(settings_selection), 1);
    } else if (character == KEY_LEFT) {
        settings_change(settings_row_index(settings_selection), -1);
    }
}

static void settings_click(struct rect area, int32_t x, int32_t y) {
    if (settings_home) {
        settings_home_click(area, x, y);
        return;
    }
    if (rect_contains(settings_sidebar_slot(area, 0), x, y)) {
        settings_home = true;
        return;
    }
    for (size_t i = 0; i < CATEGORY_COUNT; i++) {
        if (rect_contains(settings_category_rect(area, i), x, y)) {
            if (i != settings_category) {
                settings_show_category((enum settings_category)i);
            }
            settings_in_sidebar = true;
            return;
        }
    }
    struct rect page = settings_page_rect(area);
    if (settings_category == CATEGORY_ACCOUNTS) {
        if (x >= page.x) {
            settings_in_sidebar = false;
            accounts_click((struct rect){page.x, page.y + 32, page.width,
                                         page.height - 32}, x, y);
        }
        return;
    }
    if (settings_category == CATEGORY_UPDATES) {
        if (x >= page.x) {
            settings_in_sidebar = false;
            updates_click((struct rect){page.x, page.y + 32, page.width,
                                        page.height - 32}, x, y);
        }
        return;
    }
    size_t count = settings_row_count();
    for (size_t i = settings_scroll; i < count; i++) {
        struct rect row = setting_row_rect(page, i);
        if (row.y + row.height <= page.y + page.height
            && rect_contains(row, x, y)) {
            /* Left half of the value box steps down, the rest up. */
            struct rect value = setting_value_rect(row);
            bool down = rect_contains(value, x, y)
                      && x < value.x + value.width / 2;
            settings_selection = i;
            settings_in_sidebar = false;
            settings_change(settings_row_index(i), down ? -1 : 1);
        }
    }
}

static void draw_scene(void);
static void draw_button(struct rect area, const char *label, bool active);

/* ----------------------------------------------------------- text fields */

/* One-line text input; secret fields draw '*' per character. */
struct text_field {
    char text[ACCOUNT_PASSWORD_MAX + 1];
    size_t length;
    size_t limit;
    bool secret;
};

static void field_reset(struct text_field *field, size_t limit, bool secret) {
    for (size_t i = 0; i < sizeof(field->text); i++) {
        field->text[i] = '\0';
    }
    field->length = 0;
    field->limit = limit < ACCOUNT_PASSWORD_MAX ? limit : ACCOUNT_PASSWORD_MAX;
    field->secret = secret;
}

static void field_set(struct text_field *field, const char *text) {
    field->length = 0;
    while (text[field->length] != '\0' && field->length < field->limit) {
        field->text[field->length] = text[field->length];
        field->length++;
    }
    field->text[field->length] = '\0';
}

/* Returns true when the key edited the field. */
static bool field_key(struct text_field *field, char character) {
    if (line_ctrl_key(field->text, &field->length, field->limit,
                      field->secret, character)) {
        return true;
    }
    if (character == '\b') {
        if (field->length != 0) {
            field->text[--field->length] = '\0';
        }
        return true;
    }
    if (character >= ' ' && character <= '~' && field->length < field->limit) {
        field->text[field->length++] = character;
        field->text[field->length] = '\0';
        return true;
    }
    return false;
}

static void draw_field(struct rect area, const struct text_field *field,
                       bool focused) {
    fill(area, focused ? 110 : 58, focused ? 160 : 66, focused ? 255 : 88);
    fill((struct rect){area.x + 2, area.y + 2, area.width - 4,
                       area.height - 4}, 32, 40, 62);
    char shown[ACCOUNT_PASSWORD_MAX + 2];
    size_t length = 0;
    for (; length < field->length; length++) {
        shown[length] = field->secret ? '*' : field->text[length];
    }
    if (focused && (timer_ticks() / 50) % 2 == 0) {
        shown[length++] = '_';
    }
    shown[length] = '\0';
    draw_text_clipped(area.x + 8, area.y + (area.height - CHAR_HEIGHT) / 2,
                      area.width - 16, shown, 240, 245, 255);
}

static void draw_text_button(struct rect area, const char *label,
                             bool enabled) {
    if (enabled) {
        draw_button(area, label, false);
        return;
    }
    fill(area, 43, 48, 60);
    draw_text_clipped(area.x + 10, area.y + (area.height - CHAR_HEIGHT) / 2,
                      area.width - 20, label, 110, 118, 135);
}

/* ------------------------------------------------------- settings home */

/*
 * The page Settings opens on: a search field and a tile per settings page
 * (icon, name, what it holds). Typing searches the settings' names and
 * the pages' names, summaries and keywords; the results replace the
 * tiles. Arrows pick a tile or result, Enter or a click opens it, Esc
 * clears the search and Tab goes to the pages.
 */

#define SETTINGS_SEARCH_MAX 24
#define SETTINGS_TILE_MIN_WIDTH 210
#define SETTINGS_TILE_HEIGHT 102
#define SETTINGS_TILE_GAP 12
#define SETTINGS_RESULT_HEIGHT 36
#define SETTINGS_RESULTS_MAX (SETTING_ROW_TOTAL + CATEGORY_COUNT)
#define SETTINGS_ICON_SIZE 16

static const char *const category_summaries[CATEGORY_COUNT] = {
    "BOOT, TERMINAL", "USERS, PASSWORDS", "RESOLUTION", "VOLUME, ALERTS",
    "THEME, BACKGROUND", "WINDOWS, TASKBAR", "CLOCK, DATE",
    "TAP, SCROLLING", "OPOS, PROGRAMS", "VERSION, MEMORY",
};

/* Words that find a page without showing on its tile. */
static const char *const category_keywords[CATEGORY_COUNT] = {
    "BOOT STARTUP START-UP TERMINAL COLORS CONFIG",
    "USER USERS ACCOUNT PASSWORD ADMIN ADMINISTRATOR PICTURE AVATAR "
    "SIGN IN LOGIN NAME",
    "SCREEN MONITOR RESOLUTION SIZE AUTOFIT",
    "AUDIO VOLUME SPEAKER MUTE NOTIFICATIONS ALERTS DISTURB",
    "THEME COLOR COLOUR DARK LIGHT WALLPAPER BACKGROUND PICTURE",
    "WINDOWS TILING FLOATING LAYOUT TASKBAR AUTO-HIDE",
    "CLOCK TIME DATE CALENDAR 12-HOUR 24-HOUR FORMAT",
    "MOUSE POINTER CURSOR TAP SCROLL SPEED TRACKPAD",
    "UPDATE UPGRADE VERSION STORE PROGRAMS INSTALL",
    "VERSION SYSTEM INFORMATION MEMORY RAM UPTIME DISKS HARDWARE",
};

/* 16x16 icons: '#' in the accent colour, r/g/b/y in those colours. */
static const char *const category_icons[CATEGORY_COUNT][SETTINGS_ICON_SIZE] = {
    { /* SYSTEM: a chip */
        "................", "...#..#..#..#...", "..############..",
        "..#..........#..", "###.########.###", "..#.#......#.#..",
        "..#.#......#.#..", "###.#......#.###", "..#.#......#.#..",
        "..#.#......#.#..", "###.########.###", "..#..........#..",
        "..############..", "...#..#..#..#...", "................",
        "................",
    },
    { /* ACCOUNTS: a person */
        "................", "......####......", ".....######.....",
        ".....######.....", ".....######.....", ".....######.....",
        "......####......", "................", "....########....",
        "...##########...", "..############..", "..############..",
        "..############..", "..############..", "................",
        "................",
    },
    { /* DISPLAY: a monitor */
        "................", ".##############.", ".#............#.",
        ".#............#.", ".#............#.", ".#............#.",
        ".#............#.", ".#............#.", ".#............#.",
        ".##############.", "......####......", "......####......",
        "....########....", "................", "................",
        "................",
    },
    { /* SOUND: a speaker */
        "................", "......#.........", ".....##.....#...",
        "....###...#..#..", "#######....#..#.", "#######..#..#.#.",
        "#######...#.#.#.", "#######...#.#.#.", "#######..#..#.#.",
        "#######....#..#.", "....###...#..#..", ".....##.....#...",
        "......#.........", "................", "................",
        "................",
    },
    { /* APPEARANCE: colour swatches */
        "................", ".rrrrrr..gggggg.", ".rrrrrr..gggggg.",
        ".rrrrrr..gggggg.", ".rrrrrr..gggggg.", ".rrrrrr..gggggg.",
        ".rrrrrr..gggggg.", "................", "................",
        ".bbbbbb..yyyyyy.", ".bbbbbb..yyyyyy.", ".bbbbbb..yyyyyy.",
        ".bbbbbb..yyyyyy.", ".bbbbbb..yyyyyy.", ".bbbbbb..yyyyyy.",
        "................",
    },
    { /* DESKTOP: two tiled windows over a taskbar */
        "................", "#######.########", "#######.########",
        "#.....#.#......#", "#.....#.#......#", "#.....#.#......#",
        "#.....#.#......#", "#.....#.#......#", "#.....#.#......#",
        "#######.########", "................", "################",
        "################", "................", "................",
        "................",
    },
    { /* DATE & TIME: a calendar */
        "................", "...#........#...", "################",
        "################", "#..............#", "#.##.##..##.##.#",
        "#.##.##..##.##.#", "#..............#", "#.##.##..##.##.#",
        "#.##.##..##.##.#", "#..............#", "#.##.##..##....#",
        "#.##.##..##....#", "#..............#", "################",
        "................",
    },
    { /* TOUCHPAD */
        "................", ".##############.", ".#............#.",
        ".#............#.", ".#............#.", ".#............#.",
        ".#............#.", ".#............#.", ".#............#.",
        ".##############.", ".#.....##.....#.", ".#.....##.....#.",
        ".##############.", "................", "................",
        "................",
    },
    { /* UPDATES: an arrow into a tray */
        "................", "......####......", "......####......",
        "......####......", "......####......", "......####......",
        "......####......", "..############..", "...##########...",
        "....########....", ".....######.....", "#.....####.....#",
        "#......##......#", "#..............#", "################",
        "................",
    },
    { /* ABOUT: an i */
        "................", ".##############.", ".#............#.",
        ".#.....##.....#.", ".#.....##.....#.", ".#............#.",
        ".#....###.....#.", ".#.....##.....#.", ".#.....##.....#.",
        ".#.....##.....#.", ".#.....##.....#.", ".#....####....#.",
        ".#............#.", ".##############.", "................",
        "................",
    },
};

static bool settings_home = true;
static struct text_field settings_search;
static size_t settings_home_focus;
static size_t settings_home_scroll; /* first tile row or result shown */
static bool settings_home_reveal;   /* scroll so the focus shows */

/* A search result: a page, or one of its settings (row in setting_rows). */
struct settings_result {
    enum settings_category category;
    size_t row; /* SETTING_ROW_TOTAL for the page itself */
};

static void settings_search_ready(void) {
    if (settings_search.limit == 0) {
        field_reset(&settings_search, SETTINGS_SEARCH_MAX, false);
    }
}

static char settings_upper(char character) {
    return character >= 'a' && character <= 'z' ? (char)(character - 32)
                                                : character;
}

/* Whether text holds word (length bytes), ignoring case. */
static bool settings_text_has(const char *text, const char *word,
                              size_t length) {
    for (size_t start = 0; text[start] != '\0'; start++) {
        size_t i = 0;
        while (i < length && text[start + i] != '\0'
               && settings_upper(text[start + i]) == settings_upper(word[i])) {
            i++;
        }
        if (i == length) {
            return true;
        }
    }
    return false;
}

/* Whether every word of the search is in one of the texts. */
static bool settings_search_matches(const char *const *texts, size_t count) {
    const char *query = settings_search.text;
    size_t start = 0;
    bool any = false;
    while (query[start] != '\0') {
        while (query[start] == ' ') {
            start++;
        }
        size_t end = start;
        while (query[end] != '\0' && query[end] != ' ') {
            end++;
        }
        if (end == start) {
            break;
        }
        bool found = false;
        for (size_t i = 0; i < count && !found; i++) {
            found = settings_text_has(texts[i], query + start, end - start);
        }
        if (!found) {
            return false;
        }
        any = true;
        start = end;
    }
    return any;
}

/* The results for the search: matching pages first, then settings. */
static size_t settings_search_results(struct settings_result *results) {
    size_t count = 0;
    for (size_t i = 0; i < CATEGORY_COUNT; i++) {
        const char *texts[] = {category_names[i], category_summaries[i],
                               category_keywords[i]};
        if (settings_search_matches(texts, 3)) {
            results[count++] = (struct settings_result){
                (enum settings_category)i, SETTING_ROW_TOTAL};
        }
    }
    for (size_t i = 0; i < SETTING_ROW_TOTAL; i++) {
        const char *texts[] = {setting_rows[i].label,
                               category_names[setting_rows[i].category]};
        if (settings_search_matches(texts, 2)) {
            results[count++] = (struct settings_result){
                setting_rows[i].category, i};
        }
    }
    return count;
}

/* Where things go on the home page; tiles and results in view only. */
struct settings_home_view {
    struct rect field;
    int64_t content_top;
    size_t columns;
    size_t visible;       /* tile rows or results that fit */
    size_t count;         /* tiles or results in all */
    bool searching;
    struct settings_result results[SETTINGS_RESULTS_MAX];
};

static void settings_home_layout(struct rect area,
                                 struct settings_home_view *view) {
    int64_t field_width = area.width - 32 < 480 ? area.width - 32 : 480;
    view->field = (struct rect){area.x + (area.width - field_width) / 2,
                                area.y + 72, field_width, 32};
    view->content_top = view->field.y + view->field.height + 20;
    int64_t room = area.y + area.height - 8 - view->content_top;
    int64_t width = area.width - 32 + SETTINGS_TILE_GAP;
    int64_t columns = width / (SETTINGS_TILE_MIN_WIDTH + SETTINGS_TILE_GAP);
    view->columns = columns < 1 ? 1 : columns > 5 ? 5 : (size_t)columns;
    view->searching = settings_search.length != 0;
    if (view->searching) {
        view->count = settings_search_results(view->results);
        int64_t fit = room / SETTINGS_RESULT_HEIGHT;
        view->visible = fit < 1 ? 1 : (size_t)fit;
    } else {
        view->count = CATEGORY_COUNT;
        int64_t fit = (room + SETTINGS_TILE_GAP)
                    / (SETTINGS_TILE_HEIGHT + SETTINGS_TILE_GAP);
        view->visible = fit < 1 ? 1 : (size_t)fit;
    }
    /* Keep the focus in range and (after a key) in view. */
    if (settings_home_focus >= view->count) {
        settings_home_focus = view->count == 0 ? 0 : view->count - 1;
    }
    size_t lines = view->searching
        ? view->count : (view->count + view->columns - 1) / view->columns;
    size_t focus_line = view->searching
        ? settings_home_focus : settings_home_focus / view->columns;
    if (settings_home_reveal) {
        if (focus_line < settings_home_scroll) {
            settings_home_scroll = focus_line;
        } else if (focus_line >= settings_home_scroll + view->visible) {
            settings_home_scroll = focus_line + 1 - view->visible;
        }
        settings_home_reveal = false;
    }
    if (settings_home_scroll + view->visible > lines) {
        settings_home_scroll = lines > view->visible ? lines - view->visible
                                                     : 0;
    }
}

/* Where tile index (a page) is; width 0 when it is scrolled out of view. */
static struct rect settings_tile_rect(struct rect area,
                                      const struct settings_home_view *view,
                                      size_t index) {
    size_t line = index / view->columns;
    if (line < settings_home_scroll
        || line >= settings_home_scroll + view->visible) {
        return (struct rect){0, 0, 0, 0};
    }
    int64_t width = (area.width - 32
                     - (int64_t)(view->columns - 1) * SETTINGS_TILE_GAP)
                  / (int64_t)view->columns;
    size_t column = index % view->columns;
    return (struct rect){
        area.x + 16 + (int64_t)column * (width + SETTINGS_TILE_GAP),
        view->content_top + (int64_t)(line - settings_home_scroll)
                                * (SETTINGS_TILE_HEIGHT + SETTINGS_TILE_GAP),
        width, SETTINGS_TILE_HEIGHT};
}

static struct rect settings_result_rect(struct rect area,
                                        const struct settings_home_view *view,
                                        size_t index) {
    if (index < settings_home_scroll
        || index >= settings_home_scroll + view->visible) {
        return (struct rect){0, 0, 0, 0};
    }
    return (struct rect){
        area.x + 16,
        view->content_top + (int64_t)(index - settings_home_scroll)
                                * SETTINGS_RESULT_HEIGHT,
        area.width - 32, SETTINGS_RESULT_HEIGHT - 4};
}

/* Draws icon at (x, y), each of its pixels scale x scale. */
static void draw_settings_icon(int64_t x, int64_t y, int64_t scale,
                               enum settings_category category) {
    for (size_t row = 0; row < SETTINGS_ICON_SIZE; row++) {
        const char *line = category_icons[category][row];
        size_t column = 0;
        while (column < SETTINGS_ICON_SIZE) {
            char kind = line[column];
            size_t run = 1;
            while (column + run < SETTINGS_ICON_SIZE
                   && line[column + run] == kind) {
                run++;
            }
            uint8_t red = 151, green = 190, blue = 255;
            if (kind == 'r') {
                red = 235, green = 90, blue = 90;
            } else if (kind == 'g') {
                red = 90, green = 200, blue = 120;
            } else if (kind == 'b') {
                red = 80, green = 140, blue = 240;
            } else if (kind == 'y') {
                red = 240, green = 200, blue = 80;
            }
            if (kind != '.') {
                fill((struct rect){x + (int64_t)column * scale,
                                   y + (int64_t)row * scale,
                                   (int64_t)run * scale, scale},
                     red, green, blue);
            }
            column += run;
        }
    }
}

/* Draws text centred in [x, x + width). */
static void draw_text_centered(int64_t x, int64_t y, int64_t width,
                               const char *text, uint8_t red, uint8_t green,
                               uint8_t blue) {
    int64_t text_width = (int64_t)text_length(text) * CHAR_WIDTH;
    if (text_width > width) {
        text_width = width;
    }
    draw_text_clipped(x + (width - text_width) / 2, y, width, text, red,
                      green, blue);
}

static void draw_settings_home(struct rect area, bool focused) {
    settings_search_ready();
    fill(area, 24, 30, 46);
    struct settings_home_view view;
    settings_home_layout(area, &view);
    draw_text_clipped(area.x + 16, area.y + 14, area.width - 32,
                      "TYPE TO SEARCH  ARROWS: PICK  ENTER: OPEN"
                      "  TAB: PAGES", 151, 190, 235);
    draw_text_centered(area.x, area.y + 44, area.width, "OPOS SETTINGS",
                       240, 245, 255);
    draw_field(view.field, &settings_search, focused);
    if (settings_search.length == 0) {
        draw_text_clipped(view.field.x + 8 + (focused ? CHAR_WIDTH : 0),
                          view.field.y + (view.field.height - CHAR_HEIGHT) / 2,
                          view.field.width - 16 - CHAR_WIDTH,
                          "FIND A SETTING", 110, 120, 150);
    }
    if (view.searching) {
        if (view.count == 0) {
            draw_text_centered(area.x, view.content_top + 8, area.width,
                               "NO SETTINGS MATCH", 151, 160, 190);
        }
        for (size_t i = 0; i < view.count; i++) {
            struct rect row = settings_result_rect(area, &view, i);
            if (row.width == 0) {
                continue;
            }
            const struct settings_result *result = &view.results[i];
            bool chosen = focused && i == settings_home_focus;
            fill(row, chosen ? 52 : 34, chosen ? 82 : 42, chosen ? 140 : 64);
            draw_settings_icon(row.x + 8, row.y + (row.height - 16) / 2, 1,
                               result->category);
            const char *page = category_names[result->category];
            int64_t page_width = (int64_t)text_length(page) * CHAR_WIDTH;
            int64_t text_y = row.y + (row.height - CHAR_HEIGHT) / 2;
            const char *label = result->row < SETTING_ROW_TOTAL
                ? setting_rows[result->row].label : page;
            draw_text_clipped(row.x + 34, text_y,
                              row.width - 34 - page_width - 24, label, 230,
                              238, 255);
            if (result->row < SETTING_ROW_TOTAL) {
                draw_text_clipped(row.x + row.width - 10 - page_width,
                                  text_y, page_width, page, 130, 150, 190);
            }
        }
        return;
    }
    for (size_t i = 0; i < CATEGORY_COUNT; i++) {
        struct rect tile = settings_tile_rect(area, &view, i);
        if (tile.width == 0) {
            continue;
        }
        bool chosen = focused && i == settings_home_focus;
        fill(tile, chosen ? 52 : 34, chosen ? 82 : 42, chosen ? 140 : 64);
        draw_settings_icon(tile.x + (tile.width - 32) / 2, tile.y + 12, 2,
                           (enum settings_category)i);
        draw_text_centered(tile.x + 6, tile.y + 52, tile.width - 12,
                           category_names[i], 240, 245, 255);
        draw_text_centered(tile.x + 6, tile.y + 52 + CHAR_HEIGHT + 4,
                           tile.width - 12, category_summaries[i], 151, 160,
                           190);
    }
}

/* Opens a page from the home page: a tile, or a search result. */
static void settings_home_open(const struct settings_home_view *view,
                               size_t index) {
    if (index >= view->count) {
        return;
    }
    enum settings_category category = (enum settings_category)index;
    size_t row = SETTING_ROW_TOTAL;
    if (view->searching) {
        category = view->results[index].category;
        row = view->results[index].row;
    }
    settings_home = false;
    settings_show_category(category);
    settings_in_sidebar = !settings_page_has_focus();
    if (row < SETTING_ROW_TOTAL) {
        /* Select that setting: its place among the page's rows. */
        size_t place = 0;
        for (size_t i = 0; i < row; i++) {
            place += setting_rows[i].category == category ? 1 : 0;
        }
        settings_selection = place;
    }
}

static void settings_home_key(struct rect area, char character) {
    settings_search_ready();
    struct settings_home_view view;
    settings_home_layout(area, &view);
    size_t step = view.searching ? 1 : view.columns;
    if (character == '\n') {
        settings_home_open(&view, settings_home_focus);
    } else if (character == '\t') {
        settings_home = false;
        settings_in_sidebar = true;
    } else if (character == KEY_ESCAPE) {
        field_set(&settings_search, "");
        settings_home_focus = 0;
        settings_home_scroll = 0;
    } else if (character == KEY_UP || character == KEY_DOWN
               || character == KEY_LEFT || character == KEY_RIGHT
               || character == KEY_HOME || character == KEY_END) {
        size_t focus = settings_home_focus;
        if (view.count == 0) {
            return;
        }
        if (character == KEY_LEFT && !view.searching && focus > 0) {
            focus--;
        } else if (character == KEY_RIGHT && !view.searching
                   && focus + 1 < view.count) {
            focus++;
        } else if (character == KEY_UP && focus >= step) {
            focus -= step;
        } else if (character == KEY_DOWN && focus + step < view.count) {
            focus += step;
        } else if (character == KEY_HOME) {
            focus = 0;
        } else if (character == KEY_END) {
            focus = view.count - 1;
        }
        settings_home_focus = focus;
        settings_home_reveal = true;
    } else if (field_key(&settings_search, character)) {
        settings_home_focus = 0;
        settings_home_scroll = 0;
    }
}

static void settings_home_click(struct rect area, int32_t x, int32_t y) {
    settings_search_ready();
    struct settings_home_view view;
    settings_home_layout(area, &view);
    for (size_t i = 0; i < view.count; i++) {
        struct rect box = view.searching
            ? settings_result_rect(area, &view, i)
            : settings_tile_rect(area, &view, i);
        if (box.width != 0 && rect_contains(box, x, y)) {
            settings_home_focus = i;
            settings_home_open(&view, i);
            return;
        }
    }
}

static void settings_home_wheel(struct rect area, int32_t notches) {
    struct settings_home_view view;
    settings_home_layout(area, &view);
    size_t lines = view.searching
        ? view.count : (view.count + view.columns - 1) / view.columns;
    int64_t next = (int64_t)settings_home_scroll - notches;
    int64_t last = lines > view.visible ? (int64_t)(lines - view.visible)
                                        : 0;
    settings_home_scroll = next < 0 ? 0 : next > last ? (size_t)last
                                                      : (size_t)next;
}

/* --------------------------------------- protected system-file confirmation */

static struct text_field protected_password;
static const char *protected_feedback = "";

static void files_prompt_commit(void);
static void files_move_selection(const char *target, size_t target_length);

static bool protected_needs_password(void) {
    size_t account = accounts_current();
    return account != ACCOUNT_NONE && accounts_has_password(account);
}

static bool protected_take(enum protected_action action) {
    if (protected_grant != action) {
        return false;
    }
    protected_grant = PROTECTED_ACTION_NONE;
    return true;
}

static void protected_request(enum protected_action action,
                              const char *path, size_t length,
                              const char *message) {
    if (length >= sizeof(protected_path)) {
        set_status("PROTECTED PATH IS TOO LONG");
        return;
    }
    for (size_t i = 0; i < length; i++) {
        protected_path[i] = path[i];
    }
    protected_path[length] = '\0';
    protected_path_length = length;
    protected_action = action;
    protected_message = message;
    protected_feedback = "";
    field_reset(&protected_password, ACCOUNT_PASSWORD_MAX, true);
    protected_active = true;
    system_sound_play(SYSTEM_SOUND_WARNING);
    start_menu_open = false;
    programs_open = false;
}

/* Closes the capability panel with result (see app_permission). */
static void app_permission_answer(int result) {
    protected_active = false;
    protected_action = PROTECTED_ACTION_NONE;
    protected_grant = PROTECTED_ACTION_NONE;
    if (app_permission.owner != 0 && app_permission.result == 0) {
        app_permission.result = result;
        scheduler_wake_event(&app_permission);
    }
    if (result == 1) {
        set_status("PERMISSION ALLOWED");
    } else if (result == 2) {
        set_status("PERMISSION DENIED");
    }
}

static void protected_cancel(void) {
    enum protected_action action = protected_action;
    if (action == PROTECTED_ACTION_APP_PERMISSION) {
        app_permission_answer(2);
        return;
    }
    protected_active = false;
    protected_action = PROTECTED_ACTION_NONE;
    protected_grant = PROTECTED_ACTION_NONE;
    field_reset(&protected_password, ACCOUNT_PASSWORD_MAX, true);
    if (action == PROTECTED_ACTION_FILES_PROMPT) {
        files_prompt_kind = FILES_PROMPT_NONE;
    }
    set_status("PROTECTED FILE ACTION CANCELLED");
}

static void protected_continue(void) {
    enum protected_action action = protected_action;
    protected_active = false;
    protected_action = PROTECTED_ACTION_NONE;
    protected_grant = action;
    field_reset(&protected_password, ACCOUNT_PASSWORD_MAX, true);
    switch (action) {
    case PROTECTED_ACTION_EDITOR_SAVE:
        editor_save_to(protected_path, protected_path_length);
        break;
    case PROTECTED_ACTION_FILES_PROMPT:
        files_prompt_commit();
        break;
    case PROTECTED_ACTION_FILES_MOVE:
        files_move_selection(protected_path, protected_path_length);
        break;
    default:
        break;
    }
    /* A continuation must consume its grant. Never leave an unlock behind. */
    protected_grant = PROTECTED_ACTION_NONE;
}

static void protected_attempt(void) {
    if (protected_action == PROTECTED_ACTION_APP_PERMISSION) {
        /* Enter answers with the safe choice; allowing takes a click. */
        app_permission_answer(2);
        return;
    }
    struct permission_identity identity = permission_session_identity();
    if (!identity.admin) {
        protected_cancel();
        set_status("ACCESS DENIED");
        return;
    }
    size_t account = accounts_current();
    if (protected_needs_password()
        && !accounts_password_matches(account, protected_password.text)) {
        field_reset(&protected_password, ACCOUNT_PASSWORD_MAX, true);
        protected_feedback = "WRONG PASSWORD";
        return;
    }
    protected_continue();
}

static struct rect protected_panel_rect(void) {
    int64_t width = screen_width() - 40 < 620 ? screen_width() - 40 : 620;
    int64_t height = protected_action != PROTECTED_ACTION_APP_PERMISSION
        && protected_needs_password() ? 270 : 220;
    return (struct rect){(screen_width() - width) / 2,
                         (screen_height() - height) / 2, width, height};
}

static struct rect protected_button_rect(size_t index) {
    struct rect panel = protected_panel_rect();
    int64_t width = (panel.width - 48 - 12) / 2;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         panel.y + panel.height - 54, width, 34};
}

/* What a capability lets a program do, in the person's words. */
static void capability_text(uint32_t capability, const char **what,
                            const char **detail) {
    switch (capability) {
    case PERMISSION_CAP_FILES_SHARED:
        /* At most 46 characters: the panel's width at 1280 and above. */
        *what = "READ ALL NON-PRIVATE FILES ON YOUR DISKS";
        *detail = "EVERYTHING BUT HOME FOLDERS AND SYSTEM FILES.";
        return;
    case PERMISSION_CAP_NET:
        *what = "USE THE NETWORK";
        *detail = "IT COULD SEND WHAT IT CAN READ TO THE INTERNET.";
        return;
    case PERMISSION_CAP_CLIPBOARD_READ:
        *what = "READ THE CLIPBOARD";
        *detail = "WHATEVER YOU COPY, IN ANY PROGRAM.";
        return;
    case PERMISSION_CAP_NOTIFY:
        *what = "SHOW NOTIFICATIONS";
        *detail = "POPUPS BY THE CLOCK, WITH A SOUND.";
        return;
    default:
        *what = "USE A RESTRICTED FEATURE";
        *detail = "";
        return;
    }
}

static void draw_app_permission(void) {
    struct rect panel = protected_panel_rect();
    fill(panel, 120, 170, 255);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 31, 33, 42);
    const char *what;
    const char *detail;
    capability_text(app_permission.capability, &what, &detail);
    char title[96];
    size_t used = 0;
    for (const char *p = "ALLOW "; *p != '\0'; p++) {
        title[used++] = *p;
    }
    for (size_t i = 0; app_permission.name[i] != '\0'
                       && used + 2 < sizeof(title); i++) {
        char c = app_permission.name[i];
        title[used++] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
    }
    title[used++] = '?';
    title[used] = '\0';
    draw_text_clipped(panel.x + 24, panel.y + 20, panel.width - 48,
                      title, 150, 195, 255);
    draw_text_clipped(panel.x + 24, panel.y + 50, panel.width - 48,
                      "THIS PROGRAM WANTS TO:", 220, 225, 238);
    draw_text_clipped(panel.x + 24, panel.y + 78, panel.width - 48,
                      what, 245, 245, 250);
    draw_text_clipped(panel.x + 24, panel.y + 106, panel.width - 48,
                      detail, 175, 190, 220);
    draw_text_clipped(panel.x + 24, panel.y + 134, panel.width - 48,
                      "YOU CAN CHANGE THIS LATER.", 150, 160, 180);
    draw_button(protected_button_rect(0), "DENY", true);
    draw_button(protected_button_rect(1), "ALLOW", false);
}

static void draw_protected_confirmation(void) {
    if (!protected_active) {
        return;
    }
    if (protected_action == PROTECTED_ACTION_APP_PERMISSION) {
        draw_app_permission();
        return;
    }
    struct rect panel = protected_panel_rect();
    fill(panel, 255, 175, 75);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 35, 31, 35);
    draw_text_clipped(panel.x + 24, panel.y + 20, panel.width - 48,
                      "PROTECTED SYSTEM FILE", 255, 190, 110);
    draw_text_clipped(panel.x + 24, panel.y + 50, panel.width - 48,
                      protected_message, 245, 245, 250);
    draw_text_clipped(panel.x + 24, panel.y + 78, panel.width - 48,
                      protected_path, 175, 190, 220);
    if (protected_needs_password()) {
        draw_text_clipped(panel.x + 24, panel.y + 112, panel.width - 48,
                          "ENTER YOUR ADMINISTRATOR PASSWORD TO CONTINUE:",
                          220, 225, 238);
        struct rect field = {panel.x + 24, panel.y + 138,
                             panel.width - 48, 34};
        draw_field(field, &protected_password, true);
        draw_text_clipped(panel.x + 24, panel.y + 180, panel.width - 48,
                          protected_feedback, 255, 120, 120);
    } else {
        draw_text_clipped(panel.x + 24, panel.y + 116, panel.width - 48,
                          "THIS MAY PREVENT OPOS FROM BOOTING OR WORKING.",
                          255, 145, 120);
    }
    draw_button(protected_button_rect(0), "CANCEL", false);
    draw_button(protected_button_rect(1), "CONTINUE", true);
}

static void protected_key(char character) {
    if (character == KEY_ESCAPE) {
        protected_cancel();
    } else if (character == '\n') {
        protected_attempt();
    } else if (protected_action != PROTECTED_ACTION_APP_PERMISSION
               && protected_needs_password()) {
        protected_feedback = "";
        (void)field_key(&protected_password, character);
    }
}

static void protected_press(int32_t x, int32_t y) {
    if (protected_action == PROTECTED_ACTION_APP_PERMISSION) {
        if (timer_ticks() - app_permission.opened_tick < 50) {
            return;
        }
        if (rect_contains(protected_button_rect(0), x, y)) {
            app_permission_answer(2);
        } else if (rect_contains(protected_button_rect(1), x, y)) {
            app_permission_answer(1);
        }
        return;
    }
    if (rect_contains(protected_button_rect(0), x, y)) {
        protected_cancel();
    } else if (rect_contains(protected_button_rect(1), x, y)) {
        protected_attempt();
    }
}

/* ---------------------------------------------------------- login screen */

/*
 * Shown instead of the desktop when the disk has several accounts or a
 * password-protected one (see accounts_login_required).
 */
#define LOGIN_PANEL_WIDTH 560
#define LOGIN_ROW_HEIGHT 54

static bool login_active;
static size_t login_selection;
static struct text_field login_password;
static const char *login_message = "";

static void desktop_session_start(void);
static void desktop_session_end(void);

static struct rect login_panel_rect(void) {
    int64_t height = 150 + (int64_t)accounts_count() * LOGIN_ROW_HEIGHT
        + 2 * 48 + 40;
    int64_t width = LOGIN_PANEL_WIDTH < screen_width() - 20
        ? LOGIN_PANEL_WIDTH : screen_width() - 20;
    return (struct rect){(screen_width() - width) / 2,
                         (screen_height() - height) / 2, width, height};
}

static struct rect login_row_rect(size_t index) {
    struct rect panel = login_panel_rect();
    return (struct rect){panel.x + 24,
                         panel.y + 84 + (int64_t)index * LOGIN_ROW_HEIGHT,
                         panel.width - 48, LOGIN_ROW_HEIGHT - 4};
}

static struct rect login_field_rect(void) {
    struct rect row = login_row_rect(accounts_count());
    return (struct rect){row.x, row.y + 36, row.width, 36};
}

static struct rect login_button_rect(size_t index) {
    /* 0: LOG IN, 1: RESTART, 2: SHUT DOWN */
    struct rect panel = login_panel_rect();
    int64_t width = (panel.width - 48 - 2 * 12) / 3;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         panel.y + panel.height - 56, width, 36};
}

static void login_show(void) {
    login_active = true;
    login_selection = 0;
    login_message = "";
    field_reset(&login_password, ACCOUNT_PASSWORD_MAX, true);
}

static void login_select(size_t index) {
    if (index < accounts_count() && index != login_selection) {
        login_selection = index;
        field_reset(&login_password, ACCOUNT_PASSWORD_MAX, true);
        login_message = "";
    }
}

static void login_attempt(void) {
    if (accounts_login(login_selection, login_password.text)) {
        field_reset(&login_password, ACCOUNT_PASSWORD_MAX, true);
        login_active = false;
        desktop_session_start();
    } else {
        field_reset(&login_password, ACCOUNT_PASSWORD_MAX, true);
        login_message = "WRONG PASSWORD";
    }
}

static bool recovery_active;
static void draw_recovery(void);
static void recovery_key(char character);
static void recovery_press(int32_t x, int32_t y);

static void draw_login(void) {
    if (recovery_active) {
        draw_recovery();
        return;
    }
    struct rect panel = login_panel_rect();
    fill(panel, 110, 160, 255);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 24, 30, 46);
    draw_text_clipped(panel.x + 24, panel.y + 20, panel.width - 48,
                      "OPOS", 151, 190, 255);
    draw_text_clipped(panel.x + 24, panel.y + 50, panel.width - 48,
                      "CHOOSE YOUR ACCOUNT", 200, 214, 255);
    for (size_t i = 0; i < accounts_count(); i++) {
        struct rect row = login_row_rect(i);
        bool selected = i == login_selection;
        uint8_t red = selected ? 70 : 32;
        uint8_t green = selected ? 100 : 40;
        uint8_t blue = selected ? 160 : 62;
        fill(row, red, green, blue);
        draw_avatar(row.x + 4, row.y + 3, row.height - 6, i, red, green, blue);
        draw_text_clipped(row.x + row.height + 8,
                          row.y + (row.height - CHAR_HEIGHT) / 2,
                          row.width - row.height - 18 - 9 * CHAR_WIDTH,
                          accounts_name(i), 240, 245, 255);
        if (accounts_has_password(i)) {
            draw_text_clipped(row.x + row.width - 9 * CHAR_WIDTH - 10,
                              row.y + (row.height - CHAR_HEIGHT) / 2,
                              9 * CHAR_WIDTH, "PASSWORD", 170, 185, 215);
        }
    }
    struct rect field = login_field_rect();
    if (accounts_has_password(login_selection)) {
        draw_text_clipped(field.x, field.y - 28, field.width,
                          "PASSWORD:", 200, 214, 255);
        draw_field(field, &login_password, true);
    }
    draw_text_clipped(field.x, field.y + 44, field.width, login_message,
                      255, 120, 120);
    draw_button(login_button_rect(0), "LOG IN", true);
    draw_button(login_button_rect(1), "RESTART", false);
    draw_button(login_button_rect(2), "SHUT DOWN", false);
}

static void login_key(char character) {
    if (recovery_active) {
        recovery_key(character);
        return;
    }
    if (character == KEY_UP && login_selection > 0) {
        login_select(login_selection - 1);
    } else if (character == KEY_DOWN) {
        login_select(login_selection + 1);
    } else if (character == '\n') {
        login_attempt();
    } else if (character == KEY_ESCAPE) {
        field_reset(&login_password, ACCOUNT_PASSWORD_MAX, true);
    } else if (accounts_has_password(login_selection)) {
        login_message = "";
        (void)field_key(&login_password, character);
    }
}

static void login_press(int32_t x, int32_t y) {
    if (recovery_active) {
        recovery_press(x, y);
        return;
    }
    for (size_t i = 0; i < accounts_count(); i++) {
        if (rect_contains(login_row_rect(i), x, y)) {
            login_select(i);
            return;
        }
    }
    if (rect_contains(login_button_rect(0), x, y)) {
        login_attempt();
    } else if (rect_contains(login_button_rect(1), x, y)) {
        desktop_power_off(true);
    } else if (rect_contains(login_button_rect(2), x, y)) {
        if (!desktop_power_off(false)) {
            login_message = "ACPI SHUTDOWN UNAVAILABLE";
        }
    }
}

/* -------------------------------------------------------- OPOS Recovery */

/*
 * docs/recovery.md. Shown instead of the login screen when main.c set a
 * recovery reason: chosen in the boot menu, after failed starts, or with
 * damaged system files. It runs as a login screen (login_active), so no
 * programs, notifications or update checks start behind it.
 */
#define RECOVERY_PANEL_WIDTH 800
#define RECOVERY_BUTTON_HEIGHT 40
#define RECOVERY_BUTTON_GAP 10
#define RECOVERY_REASON_LINES 5

enum recovery_page {
    RECOVERY_PAGE_SIGN_IN,
    RECOVERY_PAGE_MENU,
    /* "Undo the last update?" */
    RECOVERY_PAGE_CONFIRM,
    /* A job is running: its step and a progress bar. */
    RECOVERY_PAGE_WORKING,
    /* What the job did, with RESTART NOW and BACK. */
    RECOVERY_PAGE_RESULT,
    /* RESCUE MY FILES: which accounts, which drive. */
    RECOVERY_PAGE_RESCUE,
    /* RESET A PASSWORD: which account, the new password. */
    RECOVERY_PAGE_PASSWORD,
    /* START-UP LOG: this start's or the previous start's log. */
    RECOVERY_PAGE_LOG,
};

/* Shown in two columns, in this order. */
enum recovery_action {
    RECOVERY_ACTION_START,
    RECOVERY_ACTION_SAFE_START,
    RECOVERY_ACTION_UNDO,
    RECOVERY_ACTION_REPAIR,
    RECOVERY_ACTION_RESCUE,
    RECOVERY_ACTION_RESET_SETTINGS,
    RECOVERY_ACTION_RESET_PASSWORD,
    RECOVERY_ACTION_LOG,
    RECOVERY_ACTION_COMMAND_LINE,
    RECOVERY_ACTION_RESTART,
    RECOVERY_ACTION_SHUT_DOWN,
    RECOVERY_ACTION_COUNT,
};
#define RECOVERY_COLUMNS 2

static const char *const recovery_action_labels[RECOVERY_ACTION_COUNT] = {
    "START OPOS NORMALLY",
    "SAFE START",
    "UNDO THE LAST UPDATE",
    "REPAIR SYSTEM FILES",
    "RESCUE MY FILES",
    "RESET SETTINGS",
    "RESET A PASSWORD",
    "START-UP LOG",
    "COMMAND LINE",
    "RESTART",
    "SHUT DOWN",
};

static const char *const recovery_action_help[RECOVERY_ACTION_COUNT] = {
    "CONTINUES TO THE LOGIN SCREEN AND THE DESKTOP.",
    "THE DESKTOP WITH THE BASICS ONLY: STANDARD RESOLUTION, NO SOUND, NO"
    " UPDATE CHECKS. FOR WHEN SOMETHING ON THE DESKTOP BREAKS.",
    "GOES BACK TO THE VERSION OF OPOS FROM BEFORE THE LAST UPDATE. YOUR"
    " FILES, ACCOUNTS AND PROGRAMS STAY.",
    "CHECKS THE SYSTEM FILES ON THE DISK AND REPLACES DAMAGED OR MISSING"
    " ONES. YOUR FILES STAY.",
    "COPIES YOUR FILES (DOCUMENTS, PICTURES, MUSIC AND THE REST OF YOUR"
    " FOLDER) TO A USB STICK OR ANOTHER DRIVE.",
    "PUTS DISPLAY, SOUND, APPEARANCE AND DESKTOP SETTINGS BACK TO THEIR"
    " DEFAULTS. FILES, ACCOUNTS AND PASSWORDS STAY.",
    "SETS A NEW PASSWORD FOR AN ACCOUNT, OR REMOVES IT.",
    "SHOWS WHAT OPOS REPORTED WHILE IT STARTED, THIS TIME AND THE TIME"
    " BEFORE. USEFUL WHEN ASKING SOMEONE FOR HELP.",
    "THE TEXT COMMAND LINE, FOR ADVANCED USERS. TYPE DESKTOP TO COME BACK.",
    "RESTARTS THE COMPUTER.",
    "TURNS THE COMPUTER OFF.",
};

static enum recovery_page recovery_page;
/* Kept for this start: coming back from the command line needs no new
   sign-in. */
static bool recovery_signed_in;
static size_t recovery_selection;
/* The administrators who can sign in (accounts with a password). */
static size_t recovery_admins[ACCOUNT_MAX];
static size_t recovery_admin_count;
static size_t recovery_admin_selection;
/* An administrator without a password, or ACCOUNT_NONE. */
static size_t recovery_open_admin = ACCOUNT_NONE;
static struct text_field recovery_password;
static const char *recovery_message = "";
/* Whether /disk/boot/old has a version to go back to (checked on show). */
static bool recovery_undo_ok;
/* RECOVERY_PAGE_WORKING. */
static const char *recovery_work_step = "";
static unsigned recovery_work_percent;
/* RECOVERY_PAGE_RESULT; recovery_result_restart offers RESTART NOW. */
static char recovery_result[200];
static bool recovery_result_good;
static bool recovery_result_restart;
/* The highlighted button of a two-button page (0 or 1). */
static size_t recovery_pair_selection;
/* RECOVERY_PAGE_RESCUE: chosen accounts, the drives found (volume
   numbers), the chosen one, and the focused row (accounts, drives, COPY,
   BACK). */
#define RECOVERY_ROW_HEIGHT 36
#define RECOVERY_HEADING_HEIGHT 30
/* SAFE START was chosen: no saved display mode, sound or update checks
   until the next start. */
static bool safe_start;
/* RECOVERY_PAGE_CONFIRM asks about UNDO or RESET_SETTINGS. */
static enum recovery_action recovery_confirming;
/* RECOVERY_PAGE_PASSWORD: the chosen account and the focused row
   (accounts, the field, SAVE, BACK). */
static size_t recovery_password_account;
static size_t recovery_password_focus;
static struct text_field recovery_new_password;
/* RECOVERY_PAGE_LOG: the text shown, where each wrapped line starts, the
   first line on screen, and whether it is the previous start's log. */
#define RECOVERY_LOG_LINES 8192
static char recovery_log_view[RECOVERY_LOG_CAPACITY];
static size_t recovery_log_view_length;
static uint32_t recovery_log_line_start[RECOVERY_LOG_LINES];
static size_t recovery_log_line_count;
static size_t recovery_log_columns;
static size_t recovery_log_top;
static bool recovery_log_showing_previous;
static bool recovery_rescue_account[ACCOUNT_MAX];
static size_t recovery_drives[FAT16_MAX_VOLUMES];
static size_t recovery_drive_count;
static size_t recovery_drive_volume;
static size_t recovery_rescue_focus;

static void desktop_start_normal(void);
static int64_t draw_wrapped(int64_t x, int64_t y, int64_t width,
                            int64_t bottom, const char *text, uint8_t red,
                            uint8_t green, uint8_t blue);

/*
 * Recovery can read every account's files, so it asks for an
 * administrator's password, unless some administrator has none (that
 * person could sign in to the desktop without one anyway). The
 * administrator stays logged in while Recovery is up, so the command line
 * opens without asking again; START OPOS NORMALLY logs out first.
 */
static bool recovery_sign_in_needed(void) {
    recovery_admin_count = 0;
    recovery_open_admin = ACCOUNT_NONE;
    for (size_t i = 0; i < accounts_count() && i < ACCOUNT_MAX; i++) {
        if (!accounts_is_admin(i)) {
            continue;
        }
        if (accounts_has_password(i)) {
            recovery_admins[recovery_admin_count++] = i;
        } else if (recovery_open_admin == ACCOUNT_NONE) {
            recovery_open_admin = i;
        }
    }
    return recovery_admin_count != 0 && recovery_open_admin == ACCOUNT_NONE;
}

static void recovery_show(void) {
    login_active = true;
    recovery_active = true;
    recovery_selection = 0;
    recovery_admin_selection = 0;
    recovery_message = "";
    recovery_undo_ok = recovery_undo_available();
    field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX, true);
    bool needed = recovery_sign_in_needed();
    recovery_page = needed && !recovery_signed_in
        ? RECOVERY_PAGE_SIGN_IN : RECOVERY_PAGE_MENU;
    if (!needed && accounts_current() == ACCOUNT_NONE
        && recovery_open_admin != ACCOUNT_NONE) {
        (void)accounts_login(recovery_open_admin, "");
    }
}

static void recovery_reason_text(char *text, size_t capacity) {
    text[0] = '\0';
    switch (recovery_reason()) {
    case RECOVERY_REQUESTED:
        append_text(text, capacity, 0,
                    "YOU ASKED FOR OPOS RECOVERY (IN THE BOOT MENU OR IN"
                    " SETTINGS > UPDATES).");
        break;
    case RECOVERY_FAILED_STARTS: {
        size_t at = append_text(text, capacity, 0,
                                "OPOS DID NOT START CORRECTLY THE LAST ");
        at = append_decimal(text, capacity, at, recovery_failed_starts());
        append_text(text, capacity, at,
                    " TIMES. IF IT KEEPS FAILING, RESTART AND CHOOSE"
                    " \"OPOS (PREVIOUS VERSION)\" IN THE BOOT MENU, IF IT"
                    " IS THERE.");
        break;
    }
    case RECOVERY_SYSTEM_FILES:
        append_text(text, capacity, 0,
                    "THE SYSTEM FILES ON THE DISK DID NOT PASS THEIR CHECK."
                    " STARTING NORMALLY USES THE BUILT-IN COPY INSTEAD."
                    " YOU CAN ALSO RESTART AND CHOOSE \"OPOS (PREVIOUS"
                    " VERSION)\" IN THE BOOT MENU, IF IT IS THERE.");
        break;
    default:
        break;
    }
}

static struct rect recovery_panel_rect(void) {
    int64_t rows = recovery_page == RECOVERY_PAGE_SIGN_IN
        ? (int64_t)recovery_admin_count * LOGIN_ROW_HEIGHT + 2 * 48 + 96
        : recovery_page == RECOVERY_PAGE_MENU
        ? (RECOVERY_ACTION_COUNT + RECOVERY_COLUMNS - 1) / RECOVERY_COLUMNS
              * (RECOVERY_BUTTON_HEIGHT + RECOVERY_BUTTON_GAP) + 84
        : recovery_page == RECOVERY_PAGE_PASSWORD
        ? 2 * RECOVERY_HEADING_HEIGHT
              + (int64_t)(accounts_count() + 1) * RECOVERY_ROW_HEIGHT
              + 16 + RECOVERY_BUTTON_HEIGHT + 40
        : recovery_page == RECOVERY_PAGE_RESCUE
        ? 2 * RECOVERY_HEADING_HEIGHT
              + (int64_t)(accounts_count()
                          + (recovery_drive_count != 0 ? recovery_drive_count
                                                       : 1))
                  * RECOVERY_ROW_HEIGHT
              + 16 + RECOVERY_BUTTON_HEIGHT + 40
        : RECOVERY_BUTTON_HEIGHT + 40;
    int64_t height = 96 + RECOVERY_REASON_LINES * (CHAR_HEIGHT + 6) + 24 + rows;
    int64_t width = RECOVERY_PANEL_WIDTH < screen_width() - 20
        ? RECOVERY_PANEL_WIDTH : screen_width() - 20;
    if (height > screen_height() - 20 || recovery_page == RECOVERY_PAGE_LOG) {
        height = screen_height() - 20;
    }
    return (struct rect){(screen_width() - width) / 2,
                         (screen_height() - height) / 2, width, height};
}

/* Where the sign-in rows or the buttons start. */
static int64_t recovery_content_top(void) {
    return recovery_panel_rect().y + 96
        + RECOVERY_REASON_LINES * (CHAR_HEIGHT + 6) + 24;
}

static struct rect recovery_button_rect(size_t index) {
    struct rect panel = recovery_panel_rect();
    int64_t width = (panel.width - 48 - (RECOVERY_COLUMNS - 1) * 12)
        / RECOVERY_COLUMNS;
    size_t row = index / RECOVERY_COLUMNS;
    size_t column = index % RECOVERY_COLUMNS;
    return (struct rect){panel.x + 24 + (int64_t)column * (width + 12),
                         recovery_content_top() + (int64_t)row
                             * (RECOVERY_BUTTON_HEIGHT + RECOVERY_BUTTON_GAP),
                         width, RECOVERY_BUTTON_HEIGHT};
}

/* CONFIRM and RESULT pages: 0 left, 1 right. */
static struct rect recovery_pair_rect(size_t index) {
    struct rect panel = recovery_panel_rect();
    int64_t width = (panel.width - 48 - 12) / 2;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         recovery_content_top(), width,
                         RECOVERY_BUTTON_HEIGHT};
}

/* Mounted extra FAT volumes (USB sticks, other disks). */
static void recovery_scan_drives(void) {
    recovery_drive_count = 0;
    bool chosen_found = false;
    for (size_t i = 1; i < FAT16_MAX_VOLUMES; i++) {
        struct fat16_volume_info info;
        if (fat16_volume_info(i, &info)) {
            recovery_drives[recovery_drive_count++] = i;
            chosen_found |= i == recovery_drive_volume;
        }
    }
    if (!chosen_found) {
        recovery_drive_volume = recovery_drive_count != 0
            ? recovery_drives[0] : 0;
    }
    size_t rows = accounts_count() + recovery_drive_count + 2;
    if (recovery_rescue_focus >= rows) {
        recovery_rescue_focus = rows - 1;
    }
}

static void recovery_drive_text(size_t volume, char *text, size_t capacity) {
    struct fat16_volume_info info;
    text[0] = '\0';
    if (!fat16_volume_info(volume, &info)) {
        return;
    }
    size_t at;
    if (info.label[0] != '\0') {
        at = append_text(text, capacity, 0, info.label);
    } else {
        at = append_decimal(text, capacity,
                            append_text(text, capacity, 0, "DISK "),
                            volume + 1);
    }
    at = append_text(text, capacity, at, "  ");
    at = append_decimal(text, capacity, at,
                        (uint64_t)info.sectors * 512 / (1024 * 1024));
    at = append_text(text, capacity, at, " MB");
    struct block_disk_info disk;
    if (block_disk_info(info.disk, &disk) && disk.removable) {
        (void)append_text(text, capacity, at, "  USB");
    }
}

/* Row `index` of the rescue page: accounts, then drives. */
static struct rect recovery_rescue_row(size_t index) {
    struct rect panel = recovery_panel_rect();
    int64_t y = recovery_content_top() + RECOVERY_HEADING_HEIGHT;
    if (index >= accounts_count()) {
        y += RECOVERY_HEADING_HEIGHT;
    }
    return (struct rect){panel.x + 24, y + (int64_t)index * RECOVERY_ROW_HEIGHT,
                         panel.width - 48, RECOVERY_ROW_HEIGHT - 4};
}

/* COPY (0) and BACK (1) at the bottom of the rescue page. */
static struct rect recovery_rescue_button(size_t index) {
    struct rect panel = recovery_panel_rect();
    size_t rows = accounts_count()
        + (recovery_drive_count != 0 ? recovery_drive_count : 1);
    struct rect last = recovery_rescue_row(rows - 1);
    int64_t width = (panel.width - 48 - 12) / 2;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         last.y + last.height + 20, width,
                         RECOVERY_BUTTON_HEIGHT};
}

static bool recovery_rescue_ready(void) {
    bool any = false;
    for (size_t i = 0; i < accounts_count() && i < ACCOUNT_MAX; i++) {
        any |= recovery_rescue_account[i];
    }
    return any && recovery_drive_count != 0;
}

static void draw_recovery_rescue(void) {
    struct rect first = recovery_rescue_row(0);
    draw_text_clipped(first.x, first.y - RECOVERY_HEADING_HEIGHT + 6,
                      first.width, "ACCOUNTS TO COPY", 200, 214, 255);
    size_t accounts = accounts_count();
    for (size_t i = 0; i < accounts && i < ACCOUNT_MAX; i++) {
        struct rect row = recovery_rescue_row(i);
        bool focused = recovery_rescue_focus == i;
        fill(row, focused ? 70 : 32, focused ? 100 : 40, focused ? 160 : 62);
        char line[64];
        size_t at = append_text(line, sizeof(line), 0,
                                recovery_rescue_account[i] ? "[X] " : "[ ] ");
        (void)append_text(line, sizeof(line), at, accounts_name(i));
        draw_text_clipped(row.x + 10, row.y + (row.height - CHAR_HEIGHT) / 2,
                          row.width - 20, line, 240, 245, 255);
    }
    struct rect drive_first = recovery_rescue_row(accounts);
    draw_text_clipped(drive_first.x,
                      drive_first.y - RECOVERY_HEADING_HEIGHT + 6,
                      drive_first.width, "COPY TO", 200, 214, 255);
    if (recovery_drive_count == 0) {
        draw_text_clipped(drive_first.x + 10,
                          drive_first.y + (drive_first.height - CHAR_HEIGHT) / 2,
                          drive_first.width - 20,
                          "PLUG IN A USB STICK. IT SHOWS UP HERE.",
                          255, 200, 130);
    }
    for (size_t j = 0; j < recovery_drive_count; j++) {
        struct rect row = recovery_rescue_row(accounts + j);
        bool focused = recovery_rescue_focus == accounts + j;
        fill(row, focused ? 70 : 32, focused ? 100 : 40, focused ? 160 : 62);
        char line[64];
        size_t at = append_text(line, sizeof(line), 0,
                                recovery_drives[j] == recovery_drive_volume
                                    ? "(*) " : "( ) ");
        recovery_drive_text(recovery_drives[j], line + at, sizeof(line) - at);
        draw_text_clipped(row.x + 10, row.y + (row.height - CHAR_HEIGHT) / 2,
                          row.width - 20, line, 240, 245, 255);
    }
    size_t buttons = accounts + recovery_drive_count;
    if (recovery_rescue_ready()) {
        draw_button(recovery_rescue_button(0), "COPY",
                    recovery_rescue_focus == buttons);
    } else {
        draw_text_button(recovery_rescue_button(0), "COPY", false);
    }
    draw_button(recovery_rescue_button(1), "BACK",
                recovery_rescue_focus == buttons + 1);
}

/* RESET A PASSWORD: accounts are rows 0..n-1 (like the rescue page), the
   field is row n, under its own heading. */
static struct rect recovery_password_field(void) {
    return recovery_rescue_row(accounts_count());
}

/* SAVE (0) and BACK (1). */
static struct rect recovery_password_button(size_t index) {
    struct rect panel = recovery_panel_rect();
    struct rect field = recovery_password_field();
    int64_t width = (panel.width - 48 - 12) / 2;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         field.y + field.height + 20, width,
                         RECOVERY_BUTTON_HEIGHT};
}

static void draw_recovery_password(void) {
    size_t accounts = accounts_count();
    struct rect first = recovery_rescue_row(0);
    draw_text_clipped(first.x, first.y - RECOVERY_HEADING_HEIGHT + 6,
                      first.width, "ACCOUNT", 200, 214, 255);
    for (size_t i = 0; i < accounts && i < ACCOUNT_MAX; i++) {
        struct rect row = recovery_rescue_row(i);
        bool focused = recovery_password_focus == i;
        fill(row, focused ? 70 : 32, focused ? 100 : 40, focused ? 160 : 62);
        char line[80];
        size_t at = append_text(line, sizeof(line), 0,
                                recovery_password_account == i ? "(*) "
                                                               : "( ) ");
        at = append_text(line, sizeof(line), at, accounts_name(i));
        if (accounts_is_admin(i)) {
            at = append_text(line, sizeof(line), at, "  ADMINISTRATOR");
        }
        (void)append_text(line, sizeof(line), at,
                          accounts_has_password(i) ? "" : "  NO PASSWORD");
        draw_text_clipped(row.x + 10, row.y + (row.height - CHAR_HEIGHT) / 2,
                          row.width - 20, line, 240, 245, 255);
    }
    struct rect field = recovery_password_field();
    draw_text_clipped(field.x, field.y - RECOVERY_HEADING_HEIGHT + 6,
                      field.width, "NEW PASSWORD (LEAVE EMPTY FOR NONE)",
                      200, 214, 255);
    draw_field(field, &recovery_new_password,
               recovery_password_focus == accounts);
    draw_button(recovery_password_button(0),
                recovery_new_password.length == 0 ? "REMOVE PASSWORD"
                                                  : "SAVE",
                recovery_password_focus == accounts + 1);
    draw_button(recovery_password_button(1), "BACK",
                recovery_password_focus == accounts + 2);
}

/* ------------------------------------------------ Recovery: start-up log */

static struct rect recovery_log_area(void) {
    struct rect panel = recovery_panel_rect();
    return (struct rect){panel.x + 24, panel.y + 80, panel.width - 48,
                         panel.height - 80 - RECOVERY_BUTTON_HEIGHT - 32};
}

static size_t recovery_log_visible(void) {
    int64_t lines = recovery_log_area().height / (CHAR_HEIGHT + 4);
    return lines > 0 ? (size_t)lines : 1;
}

/* LOG SWITCH (0) and BACK (1) along the bottom. */
static struct rect recovery_log_button(size_t index) {
    struct rect panel = recovery_panel_rect();
    int64_t width = (panel.width - 48 - 12) / 2;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         panel.y + panel.height - RECOVERY_BUTTON_HEIGHT - 16,
                         width, RECOVERY_BUTTON_HEIGHT};
}

static void recovery_log_scroll_to_end(void) {
    size_t visible = recovery_log_visible();
    recovery_log_top = recovery_log_line_count > visible
        ? recovery_log_line_count - visible : 0;
}

/* Splits the text into lines of at most `columns` characters. */
static void recovery_log_wrap(size_t columns) {
    recovery_log_columns = columns;
    recovery_log_line_count = 0;
    size_t start = 0;
    while (start < recovery_log_view_length
           && recovery_log_line_count < RECOVERY_LOG_LINES) {
        recovery_log_line_start[recovery_log_line_count++] = (uint32_t)start;
        size_t at = start;
        while (at < recovery_log_view_length && recovery_log_view[at] != '\n'
               && at - start < columns) {
            at++;
        }
        start = at < recovery_log_view_length && recovery_log_view[at] == '\n'
            ? at + 1 : at;
    }
}

static void recovery_log_load(bool previous) {
    recovery_log_showing_previous = previous;
    size_t length = 0;
    if (previous) {
        if (!recovery_log_previous(recovery_log_view,
                                   sizeof(recovery_log_view), &length)
            || length == 0) {
            length = append_text(recovery_log_view,
                                 sizeof(recovery_log_view), 0,
                                 "NO LOG IS KEPT FROM AN EARLIER START YET.");
        }
    } else {
        const char *text = recovery_log_text(&length);
        if (length > sizeof(recovery_log_view)) {
            length = sizeof(recovery_log_view);
        }
        for (size_t i = 0; i < length; i++) {
            recovery_log_view[i] = text[i];
        }
    }
    recovery_log_view_length = length;
    recovery_log_columns = 0; /* wrapped when drawn */
}

static void recovery_log_open_page(void) {
    recovery_log_load(true);
    recovery_pair_selection = 1; /* BACK */
    recovery_page = RECOVERY_PAGE_LOG;
    recovery_log_top = (size_t)-1; /* the end, once wrapped */
}

static char lower_ascii(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Whether a log line reports a problem (drawn in orange). */
static bool recovery_log_line_bad(const char *line) {
    static const char *const words[] = {
        "fail", "error", "invalid", "could not", "cannot", "damaged",
    };
    for (size_t w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
        for (size_t i = 0; line[i] != '\0'; i++) {
            size_t j = 0;
            while (words[w][j] != '\0'
                   && lower_ascii(line[i + j]) == words[w][j]) {
                j++;
            }
            if (words[w][j] == '\0') {
                return true;
            }
        }
    }
    return false;
}

static void draw_recovery_log(void) {
    struct rect area = recovery_log_area();
    size_t columns = (size_t)(area.width / CHAR_WIDTH);
    if (columns == 0) {
        columns = 1;
    }
    if (columns != recovery_log_columns) {
        recovery_log_wrap(columns);
        if (recovery_log_top == (size_t)-1
            || recovery_log_top >= recovery_log_line_count) {
            recovery_log_scroll_to_end();
        }
    }
    fill(area, 14, 18, 28);
    size_t visible = recovery_log_visible();
    for (size_t row = 0; row < visible; row++) {
        size_t index = recovery_log_top + row;
        if (index >= recovery_log_line_count) {
            break;
        }
        size_t start = recovery_log_line_start[index];
        size_t end = index + 1 < recovery_log_line_count
            ? recovery_log_line_start[index + 1] : recovery_log_view_length;
        char line[160];
        size_t length = 0;
        for (size_t i = start; i < end && length + 1 < sizeof(line); i++) {
            char c = recovery_log_view[i];
            if (c == '\n') {
                break;
            }
            line[length++] = (c >= ' ' && c <= '~') ? c : ' ';
        }
        line[length] = '\0';
        bool bad = recovery_log_line_bad(line);
        draw_text_clipped(area.x + 4,
                          area.y + 4 + (int64_t)row * (CHAR_HEIGHT + 4),
                          area.width - 8, line, bad ? 255 : 200,
                          bad ? 170 : 210, bad ? 110 : 225);
    }
    /* Where the view is in the whole log. */
    if (recovery_log_line_count > visible) {
        int64_t track = area.height - 8;
        int64_t thumb = track * (int64_t)visible
            / (int64_t)recovery_log_line_count;
        if (thumb < 12) {
            thumb = 12;
        }
        int64_t y = area.y + 4 + (track - thumb) * (int64_t)recovery_log_top
            / (int64_t)(recovery_log_line_count - visible);
        fill((struct rect){area.x + area.width - 6, y, 4, thumb},
             110, 160, 255);
    }
    draw_button(recovery_log_button(0),
                recovery_log_showing_previous ? "SHOW THIS START"
                                              : "SHOW THE START BEFORE",
                recovery_pair_selection == 0);
    draw_button(recovery_log_button(1), "BACK", recovery_pair_selection == 1);
}

static void recovery_log_key(char character) {
    size_t visible = recovery_log_visible();
    size_t last = recovery_log_line_count > visible
        ? recovery_log_line_count - visible : 0;
    if (character == KEY_UP) {
        recovery_log_top = recovery_log_top > 0 ? recovery_log_top - 1 : 0;
    } else if (character == KEY_DOWN) {
        recovery_log_top = recovery_log_top < last ? recovery_log_top + 1
                                                   : last;
    } else if (character == KEY_PAGE_UP) {
        recovery_log_top = recovery_log_top > visible
            ? recovery_log_top - visible : 0;
    } else if (character == KEY_PAGE_DOWN) {
        recovery_log_top = recovery_log_top + visible < last
            ? recovery_log_top + visible : last;
    } else if (character == KEY_HOME) {
        recovery_log_top = 0;
    } else if (character == KEY_END) {
        recovery_log_top = last;
    } else if (character == KEY_LEFT) {
        recovery_pair_selection = 0;
    } else if (character == KEY_RIGHT || character == '\t') {
        recovery_pair_selection = recovery_pair_selection == 0 ? 1 : 0;
    } else if (character == KEY_ESCAPE) {
        recovery_page = RECOVERY_PAGE_MENU;
    } else if (character == '\n' || character == ' ') {
        if (recovery_pair_selection == 0) {
            recovery_log_load(!recovery_log_showing_previous);
            recovery_log_top = (size_t)-1;
        } else {
            recovery_page = RECOVERY_PAGE_MENU;
        }
    }
}

static struct rect recovery_admin_rect(size_t index) {
    struct rect panel = recovery_panel_rect();
    return (struct rect){panel.x + 24,
                         recovery_content_top() + (int64_t)index
                             * LOGIN_ROW_HEIGHT,
                         panel.width - 48, LOGIN_ROW_HEIGHT - 4};
}

static struct rect recovery_field_rect(void) {
    struct rect row = recovery_admin_rect(recovery_admin_count);
    return (struct rect){row.x, row.y + 36, row.width, 36};
}

static struct rect recovery_sign_in_button_rect(size_t index) {
    /* 0: CONTINUE, 1: RESTART, 2: SHUT DOWN */
    struct rect panel = recovery_panel_rect();
    int64_t width = (panel.width - 48 - 2 * 12) / 3;
    return (struct rect){panel.x + 24 + (int64_t)index * (width + 12),
                         panel.y + panel.height - 56, width, 36};
}

static void draw_recovery(void) {
    if (recovery_page == RECOVERY_PAGE_RESCUE) {
        recovery_scan_drives();
    }
    struct rect panel = recovery_panel_rect();
    fill(panel, 230, 170, 90);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 24, 30, 46);
    draw_text_clipped(panel.x + 24, panel.y + 20, panel.width - 48,
                      "OPOS RECOVERY", 255, 200, 130);
    const char *subtitle = "CHOOSE WHAT TO DO";
    char reason[400];
    recovery_reason_text(reason, sizeof(reason));
    const char *text = reason;
    uint8_t text_red = 240;
    uint8_t text_green = 225;
    uint8_t text_blue = 200;
    switch (recovery_page) {
    case RECOVERY_PAGE_SIGN_IN:
        subtitle = "AN ADMINISTRATOR NEEDS TO SIGN IN";
        break;
    case RECOVERY_PAGE_CONFIRM:
        subtitle = recovery_confirming == RECOVERY_ACTION_RESET_SETTINGS
            ? "RESET SETTINGS?" : "UNDO THE LAST UPDATE?";
        text = recovery_confirming == RECOVERY_ACTION_RESET_SETTINGS
            ? "THE SCREEN RESOLUTION, VOLUME, BACKGROUND, COLOR THEME,"
              " TASKBAR AND THE OTHER SETTINGS OF EVERY ACCOUNT GO BACK TO"
              " THEIR DEFAULTS. FILES, PROGRAMS, ACCOUNTS AND PASSWORDS STAY."
            : "THE NEXT START RUNS THE VERSION OF OPOS FROM BEFORE THE LAST"
              " UPDATE. YOUR FILES, ACCOUNTS AND PROGRAMS STAY. THE NEWER"
              " VERSION IS KEPT: \"OPOS (PREVIOUS VERSION)\" IN THE BOOT"
              " MENU STARTS IT, AND UNDOING AGAIN BRINGS IT BACK.";
        text_red = 220;
        text_green = 228;
        text_blue = 245;
        break;
    case RECOVERY_PAGE_WORKING:
        subtitle = "PLEASE WAIT. DO NOT TURN THE COMPUTER OFF.";
        text = recovery_work_step;
        text_red = 220;
        text_green = 228;
        text_blue = 245;
        break;
    case RECOVERY_PAGE_RESCUE:
        subtitle = "RESCUE MY FILES";
        text = "CHOOSE THE ACCOUNTS TO COPY AND A USB STICK OR OTHER DRIVE."
               " THE COPIES GO INTO A NEW OPOS-RESCUE FOLDER ON IT. NOTHING"
               " ON THIS COMPUTER CHANGES.";
        text_red = 220;
        text_green = 228;
        text_blue = 245;
        break;
    case RECOVERY_PAGE_LOG:
        subtitle = recovery_log_showing_previous
            ? "START-UP LOG: THE START BEFORE THIS ONE"
            : "START-UP LOG: THIS START";
        text = "";
        break;
    case RECOVERY_PAGE_PASSWORD:
        subtitle = "RESET A PASSWORD";
        text = "CHOOSE AN ACCOUNT AND TYPE ITS NEW PASSWORD. THE OLD ONE IS"
               " NOT NEEDED. FILES STAY.";
        text_red = 220;
        text_green = 228;
        text_blue = 245;
        break;
    case RECOVERY_PAGE_RESULT:
        subtitle = recovery_result_good ? "DONE" : "THAT DID NOT WORK";
        text = recovery_result;
        if (recovery_result_good) {
            text_red = 170;
            text_green = 235;
            text_blue = 170;
        } else {
            text_red = 255;
            text_green = 150;
            text_blue = 140;
        }
        break;
    default:
        break;
    }
    draw_text_clipped(panel.x + 24, panel.y + 50, panel.width - 48,
                      subtitle, 200, 214, 255);
    draw_wrapped(panel.x + 24, panel.y + 90, panel.width - 48,
                 panel.y + 90 + RECOVERY_REASON_LINES * (CHAR_HEIGHT + 6), text,
                 text_red, text_green, text_blue);

    if (recovery_page == RECOVERY_PAGE_RESCUE) {
        draw_recovery_rescue();
        return;
    }
    if (recovery_page == RECOVERY_PAGE_PASSWORD) {
        draw_recovery_password();
        return;
    }
    if (recovery_page == RECOVERY_PAGE_LOG) {
        draw_recovery_log();
        return;
    }
    if (recovery_page == RECOVERY_PAGE_WORKING) {
        struct rect bar = recovery_pair_rect(0);
        bar.width = panel.width - 48;
        fill(bar, 58, 66, 88);
        fill((struct rect){bar.x + 2, bar.y + 2, bar.width - 4,
                           bar.height - 4}, 32, 40, 62);
        int64_t done = (bar.width - 4) * (int64_t)recovery_work_percent / 100;
        fill((struct rect){bar.x + 2, bar.y + 2, done, bar.height - 4},
             110, 160, 255);
        return;
    }
    if (recovery_page == RECOVERY_PAGE_CONFIRM
        || recovery_page == RECOVERY_PAGE_RESULT) {
        const char *left = recovery_page == RECOVERY_PAGE_CONFIRM
            ? (recovery_confirming == RECOVERY_ACTION_RESET_SETTINGS
                   ? "RESET SETTINGS" : "UNDO THE UPDATE")
            : recovery_result_restart ? "RESTART NOW" : "BACK";
        const char *right = recovery_page == RECOVERY_PAGE_CONFIRM
            ? "CANCEL"
            : recovery_result_restart ? "BACK" : NULL;
        draw_button(recovery_pair_rect(0), left, recovery_pair_selection == 0);
        if (right != NULL) {
            draw_button(recovery_pair_rect(1), right,
                        recovery_pair_selection == 1);
        }
        return;
    }

    if (recovery_page == RECOVERY_PAGE_SIGN_IN) {
        for (size_t i = 0; i < recovery_admin_count; i++) {
            struct rect row = recovery_admin_rect(i);
            bool selected = i == recovery_admin_selection;
            uint8_t red = selected ? 70 : 32;
            uint8_t green = selected ? 100 : 40;
            uint8_t blue = selected ? 160 : 62;
            fill(row, red, green, blue);
            draw_avatar(row.x + 4, row.y + 3, row.height - 6,
                        recovery_admins[i], red, green, blue);
            draw_text_clipped(row.x + row.height + 8,
                              row.y + (row.height - CHAR_HEIGHT) / 2,
                              row.width - row.height - 18,
                              accounts_name(recovery_admins[i]),
                              240, 245, 255);
        }
        struct rect field = recovery_field_rect();
        draw_text_clipped(field.x, field.y - 28, field.width, "PASSWORD:",
                          200, 214, 255);
        draw_field(field, &recovery_password, true);
        draw_text_clipped(field.x, field.y + 44, field.width,
                          recovery_message, 255, 120, 120);
        draw_button(recovery_sign_in_button_rect(0), "CONTINUE", true);
        draw_button(recovery_sign_in_button_rect(1), "RESTART", false);
        draw_button(recovery_sign_in_button_rect(2), "SHUT DOWN", false);
        return;
    }

    for (size_t i = 0; i < RECOVERY_ACTION_COUNT; i++) {
        if (i == RECOVERY_ACTION_UNDO && !recovery_undo_ok) {
            draw_text_button(recovery_button_rect(i),
                             recovery_action_labels[i], false);
            if (i == recovery_selection) {
                struct rect area = recovery_button_rect(i);
                fill((struct rect){area.x, area.y + area.height - 3,
                                   area.width, 3}, 110, 160, 255);
            }
        } else {
            draw_button(recovery_button_rect(i), recovery_action_labels[i],
                        i == recovery_selection);
        }
    }
    struct rect last = recovery_button_rect(RECOVERY_ACTION_COUNT - 1);
    int64_t help_top = last.y + last.height + 16;
    if (recovery_message[0] != '\0') {
        draw_text_clipped(panel.x + 24, help_top, panel.width - 48,
                          recovery_message, 255, 120, 120);
    } else {
        draw_wrapped(panel.x + 24, help_top, panel.width - 48,
                     panel.y + panel.height - 8,
                     recovery_selection == RECOVERY_ACTION_UNDO
                             && !recovery_undo_ok
                         ? "NOT AVAILABLE: NO EARLIER VERSION IS KEPT ON"
                           " THIS COMPUTER. ONE IS KEPT WHEN OPOS UPDATES."
                         : recovery_action_help[recovery_selection],
                     170, 185, 215);
    }
}

static void recovery_sign_in(void) {
    if (recovery_admin_selection < recovery_admin_count
        && accounts_login(recovery_admins[recovery_admin_selection],
                          recovery_password.text)) {
        recovery_signed_in = true;
        recovery_page = RECOVERY_PAGE_MENU;
        recovery_selection = 0;
        recovery_message = "";
        console_serial_log("OPOS: OPOS Recovery sign-in accepted\n");
    } else {
        recovery_message = "WRONG PASSWORD";
    }
    field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX, true);
}

static void recovery_power(bool restart) {
    if (!desktop_power_off(restart)) {
        recovery_message = "ACPI SHUTDOWN UNAVAILABLE";
    }
}

static void recovery_work_progress(const char *step, unsigned percent) {
    recovery_work_step = step;
    recovery_work_percent = percent > 100 ? 100 : percent;
    draw_scene();
}

/* installer.c reports staging the system root as 84-94 percent. */
static void recovery_repair_progress(const char *step, unsigned percent) {
    unsigned scaled = percent >= 100 ? 100
        : percent < 84 ? 0 : (percent - 84) * 10;
    recovery_work_progress(step, scaled > 100 ? 100 : scaled);
}

static void recovery_show_result(bool good, bool restart, const char *text) {
    recovery_result_good = good;
    recovery_result_restart = restart;
    recovery_result[0] = '\0';
    append_text(recovery_result, sizeof(recovery_result), 0, text);
    recovery_pair_selection = 0;
    recovery_page = RECOVERY_PAGE_RESULT;
}

static void recovery_begin_work(const char *step) {
    recovery_page = RECOVERY_PAGE_WORKING;
    recovery_work_step = step;
    recovery_work_percent = 0;
    draw_scene();
}

static void recovery_undo(void) {
    console_serial_log("OPOS: OPOS Recovery: undoing the last update\n");
    recovery_begin_work("CHECKING THE TWO VERSIONS");
    const char *error = "UNKNOWN ERROR";
    bool done = recovery_undo_update(recovery_work_progress, &error);
    recovery_undo_ok = recovery_undo_available();
    if (done) {
        console_serial_log("OPOS: OPOS Recovery: update undone\n");
        recovery_show_result(true, true,
            "THE PREVIOUS VERSION IS BACK IN PLACE. RESTART TO USE IT."
            " TO RETURN TO THE NEWER VERSION, UNDO AGAIN OR CHOOSE \"OPOS"
            " (PREVIOUS VERSION)\" IN THE BOOT MENU.");
    } else {
        console_serial_log("OPOS: OPOS Recovery: undo failed\n");
        recovery_show_result(false, false, error);
    }
}

static void recovery_repair(void) {
    console_serial_log("OPOS: OPOS Recovery: repairing system files\n");
    recovery_begin_work("CHECKING SYSTEM FILES");
    const char *error = "UNKNOWN ERROR";
    switch (installer_repair_system_root(recovery_repair_progress, &error)) {
    case INSTALLER_REPAIR_FINE:
        console_serial_log("OPOS: OPOS Recovery: system files are fine\n");
        recovery_show_result(true, recovery_reason() == RECOVERY_SYSTEM_FILES,
            "THE SYSTEM FILES ON THE DISK ARE FINE. NOTHING NEEDED"
            " REPAIRING.");
        break;
    case INSTALLER_REPAIR_FIXED:
        console_serial_log("OPOS: OPOS Recovery: system files repaired\n");
        recovery_show_result(true, true,
            "THE SYSTEM FILES ON THE DISK ARE REPAIRED. RESTART TO USE"
            " THEM.");
        break;
    case INSTALLER_REPAIR_IN_USE:
        recovery_show_result(false, true,
            "SOME SYSTEM FILES CHANGED WHILE OPOS WAS RUNNING. RESTART:"
            " OPOS CHECKS THEM WHEN IT STARTS, AND OPENS RECOVERY AGAIN IF"
            " THEY ARE DAMAGED.");
        break;
    default:
        console_serial_log("OPOS: OPOS Recovery: repair failed\n");
        recovery_show_result(false, false, error);
        break;
    }
}

static void recovery_rescue(void) {
    if (!recovery_rescue_ready()) {
        return;
    }
    const char *names[ACCOUNT_MAX];
    size_t count = 0;
    for (size_t i = 0; i < accounts_count() && i < ACCOUNT_MAX; i++) {
        if (recovery_rescue_account[i]) {
            names[count++] = accounts_name(i);
        }
    }
    char drive[48];
    recovery_drive_text(recovery_drive_volume, drive, sizeof(drive));
    console_serial_log("OPOS: OPOS Recovery: rescuing files\n");
    recovery_begin_work("COUNTING FILES");
    struct recovery_rescue_result result;
    const char *error = "UNKNOWN ERROR";
    if (!recovery_rescue_files(names, count, recovery_drive_volume,
                               recovery_work_progress, &result, &error)) {
        recovery_show_result(false, false, error);
        return;
    }
    char text[200];
    size_t at = append_text(text, sizeof(text), 0,
                            result.stopped ? "COPYING STOPPED AFTER "
                                           : "COPIED ");
    at = append_decimal(text, sizeof(text), at, result.copied);
    at = append_text(text, sizeof(text), at, " FILES (");
    at = append_decimal(text, sizeof(text), at,
                        (result.bytes + 1024 * 1024 - 1) / (1024 * 1024));
    at = append_text(text, sizeof(text), at, " MB) TO ");
    /* The drive's name without its size. */
    size_t name_end = 0;
    while (drive[name_end] != '\0'
           && !(drive[name_end] == ' ' && drive[name_end + 1] == ' ')) {
        name_end++;
    }
    drive[name_end] = '\0';
    at = append_text(text, sizeof(text), at, drive);
    at = append_text(text, sizeof(text), at, ", FOLDER ");
    at = append_text(text, sizeof(text), at, result.folder + 7);
    at = append_text(text, sizeof(text), at, ".");
    if (result.stopped) {
        at = append_text(text, sizeof(text), at,
                         " THE DRIVE IS FULL OR WAS REMOVED.");
    }
    if (result.unreadable != 0) {
        at = append_text(text, sizeof(text), at, " ");
        at = append_decimal(text, sizeof(text), at, result.unreadable);
        (void)append_text(text, sizeof(text), at,
                          " COULD NOT BE READ AND WERE LEFT OUT.");
    }
    console_serial_log(result.stopped
                           ? "OPOS: OPOS Recovery: rescue stopped\n"
                           : "OPOS: OPOS Recovery: files rescued\n");
    recovery_show_result(!result.stopped, false, text);
}

static void recovery_rescue_open(void) {
    for (size_t i = 0; i < ACCOUNT_MAX; i++) {
        recovery_rescue_account[i] = true;
    }
    recovery_rescue_focus = 0;
    recovery_page = RECOVERY_PAGE_RESCUE;
    recovery_scan_drives();
}

/* Space, Enter or a click on rescue row `index`. */
static void recovery_rescue_choose(size_t index) {
    size_t accounts = accounts_count();
    recovery_rescue_focus = index;
    if (index < accounts && index < ACCOUNT_MAX) {
        recovery_rescue_account[index] = !recovery_rescue_account[index];
    } else if (index < accounts + recovery_drive_count) {
        recovery_drive_volume = recovery_drives[index - accounts];
    } else if (index == accounts + recovery_drive_count) {
        recovery_rescue();
    } else {
        recovery_page = RECOVERY_PAGE_MENU;
    }
}

static void recovery_reset(void) {
    console_serial_log("OPOS: OPOS Recovery: resetting settings\n");
    recovery_begin_work("RESETTING SETTINGS");
    bool done = recovery_reset_settings();
    appearance_load();
    if (done) {
        console_serial_log("OPOS: OPOS Recovery: settings reset\n");
        recovery_show_result(true, true,
            "SETTINGS ARE BACK TO THEIR DEFAULTS. RESTART SO THAT THE"
            " SCREEN RESOLUTION AND VOLUME CHANGE TOO.");
    } else {
        console_serial_log("OPOS: OPOS Recovery: settings reset failed\n");
        recovery_show_result(false, false,
            "SOME SETTINGS COULD NOT BE RESET: THE DISK COULD NOT BE"
            " WRITTEN.");
    }
}

static void recovery_password_open(void) {
    recovery_password_account = 0;
    recovery_password_focus = 0;
    field_reset(&recovery_new_password, ACCOUNT_PASSWORD_MAX, false);
    recovery_page = RECOVERY_PAGE_PASSWORD;
}

static void recovery_password_save(void) {
    size_t index = recovery_password_account;
    if (index >= accounts_count()) {
        return;
    }
    bool removing = recovery_new_password.length == 0;
    enum account_result result =
        accounts_set_password(index, recovery_new_password.text);
    field_reset(&recovery_new_password, ACCOUNT_PASSWORD_MAX, false);
    char text[120];
    size_t at = append_text(text, sizeof(text), 0, "THE PASSWORD OF ");
    at = append_text(text, sizeof(text), at, accounts_name(index));
    if (result != ACCOUNT_OK) {
        (void)append_text(text, sizeof(text), at,
                          " COULD NOT BE CHANGED: THE DISK COULD NOT BE"
                          " WRITTEN.");
        recovery_show_result(false, false, text);
        return;
    }
    console_serial_log(removing
                           ? "OPOS: OPOS Recovery: password removed\n"
                           : "OPOS: OPOS Recovery: password changed\n");
    (void)append_text(text, sizeof(text), at,
                      removing ? " WAS REMOVED. IT SIGNS IN WITHOUT ONE."
                               : " WAS CHANGED.");
    recovery_show_result(true, false, text);
}

/* Enter, Space or a click on password row `index`. */
static void recovery_password_choose(size_t index) {
    size_t accounts = accounts_count();
    recovery_password_focus = index;
    if (index < accounts) {
        recovery_password_account = index;
        recovery_password_focus = accounts; /* on to the field */
    } else if (index == accounts || index == accounts + 1) {
        recovery_password_save();
    } else {
        recovery_page = RECOVERY_PAGE_MENU;
    }
}

/* START OPOS NORMALLY and SAFE START. */
static void recovery_start(bool safe) {
    /* The failed-start count stays: a start that fails again comes
       straight back here, one that lasts clears it. */
    console_serial_log(safe ? "OPOS: OPOS Recovery: safe start\n"
                            : "OPOS: OPOS Recovery: starting normally\n");
    if (safe) {
        safe_start = true;
        vmware_set_autofit(false);
        if (svga_available() && svga_current_mode() != 0) {
            (void)svga_set_mode(0);
        }
        sound_set_muted(true);
    }
    recovery_active = false;
    login_active = false;
    recovery_set_reason(RECOVERY_NONE);
    /* The normal login screen decides who uses the desktop. */
    accounts_logout();
    desktop_start_normal();
    if (safe) {
        set_status("SAFE START: BASICS ONLY. RESTART TO LEAVE IT.");
    }
}

/* The left (0) or right (1) button of CONFIRM or RESULT. */
static void recovery_pair_run(size_t index) {
    if (recovery_page == RECOVERY_PAGE_CONFIRM) {
        if (index == 0) {
            if (recovery_confirming == RECOVERY_ACTION_RESET_SETTINGS) {
                recovery_reset();
            } else {
                recovery_undo();
            }
        } else {
            recovery_page = RECOVERY_PAGE_MENU;
        }
        return;
    }
    if (recovery_result_restart && index == 0) {
        recovery_power(true);
        return;
    }
    if (recovery_result_restart || index == 0) {
        recovery_page = RECOVERY_PAGE_MENU;
        recovery_message = "";
    }
}

static void recovery_run(enum recovery_action action) {
    switch (action) {
    case RECOVERY_ACTION_UNDO:
        if (recovery_undo_ok) {
            recovery_confirming = RECOVERY_ACTION_UNDO;
            recovery_pair_selection = 1; /* CANCEL */
            recovery_page = RECOVERY_PAGE_CONFIRM;
        }
        break;
    case RECOVERY_ACTION_RESET_SETTINGS:
        recovery_confirming = RECOVERY_ACTION_RESET_SETTINGS;
        recovery_pair_selection = 1; /* CANCEL */
        recovery_page = RECOVERY_PAGE_CONFIRM;
        break;
    case RECOVERY_ACTION_RESET_PASSWORD:
        recovery_password_open();
        break;
    case RECOVERY_ACTION_LOG:
        recovery_log_open_page();
        break;
    case RECOVERY_ACTION_REPAIR:
        recovery_repair();
        break;
    case RECOVERY_ACTION_RESCUE:
        recovery_rescue_open();
        break;
    case RECOVERY_ACTION_START:
    case RECOVERY_ACTION_SAFE_START:
        recovery_start(action == RECOVERY_ACTION_SAFE_START);
        break;
    case RECOVERY_ACTION_COMMAND_LINE:
        console_serial_log("OPOS: OPOS Recovery: command line\n");
        exit_to_shell = true;
        break;
    case RECOVERY_ACTION_RESTART:
        recovery_power(true);
        break;
    case RECOVERY_ACTION_SHUT_DOWN:
        recovery_power(false);
        break;
    default:
        break;
    }
}

static void recovery_key(char character) {
    if (recovery_page == RECOVERY_PAGE_SIGN_IN) {
        if (character == KEY_UP && recovery_admin_selection > 0) {
            recovery_admin_selection--;
            field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX, true);
        } else if (character == KEY_DOWN
                   && recovery_admin_selection + 1 < recovery_admin_count) {
            recovery_admin_selection++;
            field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX, true);
        } else if (character == '\n') {
            recovery_sign_in();
        } else if (character == KEY_ESCAPE) {
            field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX, true);
        } else {
            recovery_message = "";
            (void)field_key(&recovery_password, character);
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_WORKING) {
        return;
    }
    if (recovery_page == RECOVERY_PAGE_LOG) {
        recovery_log_key(character);
        return;
    }
    if (recovery_page == RECOVERY_PAGE_PASSWORD) {
        size_t accounts = accounts_count();
        size_t rows = accounts + 3;
        if (character == KEY_UP && recovery_password_focus > 0) {
            recovery_password_focus--;
        } else if ((character == KEY_DOWN || character == '\t')
                   && recovery_password_focus + 1 < rows) {
            recovery_password_focus++;
        } else if (character == KEY_ESCAPE) {
            recovery_page = RECOVERY_PAGE_MENU;
        } else if (recovery_password_focus == accounts) {
            if (character == '\n') {
                recovery_password_save();
            } else {
                (void)field_key(&recovery_new_password, character);
            }
        } else if (character == '\n' || character == ' ') {
            recovery_password_choose(recovery_password_focus);
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_RESCUE) {
        recovery_scan_drives();
        size_t rows = accounts_count() + recovery_drive_count + 2;
        if ((character == KEY_UP || character == KEY_LEFT)
            && recovery_rescue_focus > 0) {
            recovery_rescue_focus--;
        } else if ((character == KEY_DOWN || character == KEY_RIGHT
                    || character == '\t')
                   && recovery_rescue_focus + 1 < rows) {
            recovery_rescue_focus++;
        } else if (character == '\n' || character == ' ') {
            recovery_rescue_choose(recovery_rescue_focus);
        } else if (character == KEY_ESCAPE) {
            recovery_page = RECOVERY_PAGE_MENU;
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_CONFIRM
        || recovery_page == RECOVERY_PAGE_RESULT) {
        bool two = recovery_page == RECOVERY_PAGE_CONFIRM
            || recovery_result_restart;
        if (character == KEY_LEFT || character == KEY_UP) {
            recovery_pair_selection = 0;
        } else if (two && (character == KEY_RIGHT || character == KEY_DOWN
                           || character == '\t')) {
            recovery_pair_selection = 1;
        } else if (character == '\n' || character == ' ') {
            recovery_pair_run(recovery_pair_selection);
        } else if (character == KEY_ESCAPE) {
            recovery_page = RECOVERY_PAGE_MENU;
        }
        return;
    }
    size_t step = character == KEY_UP || character == KEY_DOWN
        ? RECOVERY_COLUMNS : 1;
    if ((character == KEY_UP || character == KEY_LEFT)
        && recovery_selection >= step) {
        recovery_selection -= step;
        recovery_message = "";
    } else if ((character == KEY_DOWN || character == KEY_RIGHT
                || character == '\t')
               && recovery_selection + step < RECOVERY_ACTION_COUNT) {
        recovery_selection += step;
        recovery_message = "";
    } else if (character == '\n' || character == ' ') {
        recovery_run((enum recovery_action)recovery_selection);
    }
}

static void recovery_press(int32_t x, int32_t y) {
    if (recovery_page == RECOVERY_PAGE_SIGN_IN) {
        for (size_t i = 0; i < recovery_admin_count; i++) {
            if (rect_contains(recovery_admin_rect(i), x, y)) {
                if (i != recovery_admin_selection) {
                    recovery_admin_selection = i;
                    field_reset(&recovery_password, ACCOUNT_PASSWORD_MAX,
                                true);
                    recovery_message = "";
                }
                return;
            }
        }
        if (rect_contains(recovery_sign_in_button_rect(0), x, y)) {
            recovery_sign_in();
        } else if (rect_contains(recovery_sign_in_button_rect(1), x, y)) {
            recovery_power(true);
        } else if (rect_contains(recovery_sign_in_button_rect(2), x, y)) {
            recovery_power(false);
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_WORKING) {
        return;
    }
    if (recovery_page == RECOVERY_PAGE_LOG) {
        for (size_t i = 0; i < 2; i++) {
            if (rect_contains(recovery_log_button(i), x, y)) {
                recovery_pair_selection = i;
                recovery_log_key('\n');
                return;
            }
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_PASSWORD) {
        size_t accounts = accounts_count();
        for (size_t i = 0; i < accounts; i++) {
            if (rect_contains(recovery_rescue_row(i), x, y)) {
                recovery_password_choose(i);
                return;
            }
        }
        if (rect_contains(recovery_password_field(), x, y)) {
            recovery_password_focus = accounts;
            return;
        }
        for (size_t i = 0; i < 2; i++) {
            if (rect_contains(recovery_password_button(i), x, y)) {
                recovery_password_choose(accounts + 1 + i);
                return;
            }
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_RESCUE) {
        recovery_scan_drives();
        size_t rows = accounts_count() + recovery_drive_count;
        for (size_t i = 0; i < rows; i++) {
            if (rect_contains(recovery_rescue_row(i), x, y)) {
                recovery_rescue_choose(i);
                return;
            }
        }
        for (size_t i = 0; i < 2; i++) {
            if (rect_contains(recovery_rescue_button(i), x, y)) {
                recovery_rescue_choose(rows + i);
                return;
            }
        }
        return;
    }
    if (recovery_page == RECOVERY_PAGE_CONFIRM
        || recovery_page == RECOVERY_PAGE_RESULT) {
        bool two = recovery_page == RECOVERY_PAGE_CONFIRM
            || recovery_result_restart;
        for (size_t i = 0; i < (two ? 2u : 1u); i++) {
            if (rect_contains(recovery_pair_rect(i), x, y)) {
                recovery_pair_selection = i;
                recovery_pair_run(i);
                return;
            }
        }
        return;
    }
    for (size_t i = 0; i < RECOVERY_ACTION_COUNT; i++) {
        if (rect_contains(recovery_button_rect(i), x, y)) {
            recovery_selection = i;
            recovery_message = "";
            recovery_run((enum recovery_action)i);
            return;
        }
    }
}

/* -------------------------------------------------------- accounts page */

/* Settings > ACCOUNTS. */

enum accounts_action {
    ACCOUNTS_NEW,
    ACCOUNTS_RENAME,
    ACCOUNTS_PASSWORD,
    ACCOUNTS_ADMIN,
    ACCOUNTS_DELETE,
    ACCOUNTS_PICTURE,
    ACCOUNTS_ACTION_COUNT
};

static const char *const accounts_action_labels[ACCOUNTS_ACTION_COUNT] = {
    "NEW", "RENAME", "PASSWORD", "ADMIN", "DELETE", "PICTURE",
};

/* PICTURE becomes NO PICTURE (remove) while the account has one. */
static const char *accounts_action_label(size_t action) {
    if (action == ACCOUNTS_PICTURE && accounts_current() != ACCOUNT_NONE
        && appearance_account_picture(accounts_current()) != NULL) {
        return "NO PICTURE";
    }
    return accounts_action_labels[action];
}

enum accounts_prompt {
    ACCOUNTS_PROMPT_NONE,
    ACCOUNTS_PROMPT_NEW_NAME,
    ACCOUNTS_PROMPT_NEW_PASSWORD,
    ACCOUNTS_PROMPT_RENAME,
    ACCOUNTS_PROMPT_PASSWORD,
    ACCOUNTS_PROMPT_DELETE,
};

static size_t accounts_selection;
static enum accounts_prompt accounts_prompt;
static struct text_field accounts_field;
static char accounts_new_name[ACCOUNT_NAME_MAX + 1];
static const char *accounts_message = "";
static bool accounts_message_error;

static bool accounts_live_session(void) {
    return installer_available();
}

/* Administrators manage every account; others only their own. With no
   accounts yet, anyone may create the first (administrator) account. */
static bool accounts_action_allowed(enum accounts_action action) {
    if (accounts_live_session() || !fat16_system_mounted()) {
        return false;
    }
    size_t me = accounts_current();
    bool admin = me != ACCOUNT_NONE && accounts_is_admin(me);
    bool self = me != ACCOUNT_NONE && accounts_selection == me;
    bool selected = accounts_selection < accounts_count();
    switch (action) {
    case ACCOUNTS_NEW:
        return accounts_count() == 0 || admin;
    case ACCOUNTS_RENAME:
    case ACCOUNTS_PASSWORD:
        return selected && (admin || self);
    case ACCOUNTS_ADMIN:
        return selected && admin;
    case ACCOUNTS_DELETE:
        return selected && admin && !self;
    case ACCOUNTS_PICTURE:
        return self;
    default:
        return false;
    }
}

static void files_browse_pictures(void);

static void accounts_report(enum account_result result, const char *done) {
    accounts_message_error = result != ACCOUNT_OK;
    accounts_message = result == ACCOUNT_OK ? done
                                            : accounts_result_text(result);
}

static void accounts_start(enum accounts_action action) {
    if (!accounts_action_allowed(action)) {
        return;
    }
    accounts_message = "";
    switch (action) {
    case ACCOUNTS_NEW:
        accounts_prompt = ACCOUNTS_PROMPT_NEW_NAME;
        field_reset(&accounts_field, ACCOUNT_NAME_MAX, false);
        break;
    case ACCOUNTS_RENAME:
        accounts_prompt = ACCOUNTS_PROMPT_RENAME;
        field_reset(&accounts_field, ACCOUNT_NAME_MAX, false);
        field_set(&accounts_field, accounts_name(accounts_selection));
        break;
    case ACCOUNTS_PASSWORD:
        accounts_prompt = ACCOUNTS_PROMPT_PASSWORD;
        field_reset(&accounts_field, ACCOUNT_PASSWORD_MAX, true);
        break;
    case ACCOUNTS_ADMIN:
        accounts_report(accounts_set_admin(accounts_selection,
                                           !accounts_is_admin(
                                               accounts_selection)),
                        "ADMINISTRATOR SETTING CHANGED");
        break;
    case ACCOUNTS_DELETE:
        accounts_prompt = ACCOUNTS_PROMPT_DELETE;
        break;
    case ACCOUNTS_PICTURE:
        if (appearance_account_picture(accounts_current()) != NULL) {
            accounts_message_error = !appearance_remove_account_picture();
            accounts_message = accounts_message_error
                ? "THE PICTURE COULD NOT BE REMOVED" : "PICTURE REMOVED";
        } else {
            files_browse_pictures();
        }
        break;
    default:
        break;
    }
}

static void accounts_commit(void) {
    enum accounts_prompt prompt = accounts_prompt;
    accounts_prompt = ACCOUNTS_PROMPT_NONE;
    switch (prompt) {
    case ACCOUNTS_PROMPT_NEW_NAME:
        if (!accounts_name_valid(accounts_field.text)) {
            accounts_report(ACCOUNT_BAD_NAME, "");
            accounts_prompt = ACCOUNTS_PROMPT_NEW_NAME;
            return;
        }
        if (accounts_find(accounts_field.text) != ACCOUNT_NONE) {
            accounts_report(ACCOUNT_NAME_TAKEN, "");
            accounts_prompt = ACCOUNTS_PROMPT_NEW_NAME;
            return;
        }
        text_copy(accounts_new_name, sizeof(accounts_new_name),
                  accounts_field.text);
        accounts_prompt = ACCOUNTS_PROMPT_NEW_PASSWORD;
        field_reset(&accounts_field, ACCOUNT_PASSWORD_MAX, true);
        return;
    case ACCOUNTS_PROMPT_NEW_PASSWORD: {
        bool first = accounts_count() == 0;
        enum account_result result = accounts_create(
            accounts_new_name, accounts_field.text, false);
        accounts_report(result, "ACCOUNT CREATED");
        if (result == ACCOUNT_OK) {
            accounts_selection = accounts_find(accounts_new_name);
            /* The first account starts a session right away. */
            if (first && accounts_login(accounts_selection, accounts_field.text)) {
                desktop_session_start();
            }
        }
        break;
    }
    case ACCOUNTS_PROMPT_RENAME: {
        bool self = accounts_selection == accounts_current();
        accounts_report(accounts_rename(accounts_selection,
                                        accounts_field.text),
                        "ACCOUNT RENAMED");
        if (self) {
            files_places_rebuild();
        }
        break;
    }
    case ACCOUNTS_PROMPT_PASSWORD:
        accounts_report(accounts_set_password(accounts_selection,
                                              accounts_field.text),
                        accounts_field.length == 0 ? "PASSWORD REMOVED"
                                                   : "PASSWORD CHANGED");
        break;
    default:
        break;
    }
    field_reset(&accounts_field, ACCOUNT_PASSWORD_MAX, true);
}

static bool accounts_prompt_active(void) {
    return accounts_prompt != ACCOUNTS_PROMPT_NONE;
}

static void accounts_key(char character) {
    if (accounts_prompt == ACCOUNTS_PROMPT_DELETE) {
        if (character == 'y' || character == 'Y') {
            accounts_prompt = ACCOUNTS_PROMPT_NONE;
            accounts_report(accounts_delete(accounts_selection),
                            "ACCOUNT DELETED (FILES KEPT)");
            if (accounts_selection >= accounts_count()
                && accounts_selection != 0) {
                accounts_selection--;
            }
        } else if (character == 'n' || character == 'N'
                   || character == KEY_ESCAPE) {
            accounts_prompt = ACCOUNTS_PROMPT_NONE;
        }
        return;
    }
    if (accounts_prompt != ACCOUNTS_PROMPT_NONE) {
        if (character == '\n') {
            accounts_commit();
        } else if (character == KEY_ESCAPE) {
            accounts_prompt = ACCOUNTS_PROMPT_NONE;
            field_reset(&accounts_field, ACCOUNT_PASSWORD_MAX, true);
        } else {
            (void)field_key(&accounts_field, character);
        }
        return;
    }
    if (character == KEY_UP && accounts_selection > 0) {
        accounts_selection--;
    } else if (character == KEY_DOWN
               && accounts_selection + 1 < accounts_count()) {
        accounts_selection++;
    } else if (character == 'n' || character == 'N') {
        accounts_start(ACCOUNTS_NEW);
    } else if (character == 'r' || character == 'R') {
        accounts_start(ACCOUNTS_RENAME);
    } else if (character == 'p' || character == 'P') {
        accounts_start(ACCOUNTS_PASSWORD);
    } else if (character == 'a' || character == 'A') {
        accounts_start(ACCOUNTS_ADMIN);
    } else if (character == KEY_DELETE) {
        accounts_start(ACCOUNTS_DELETE);
    } else if (character == 'i' || character == 'I') {
        accounts_start(ACCOUNTS_PICTURE);
    }
}

static struct rect accounts_row_rect(struct rect area, size_t index) {
    return (struct rect){area.x + 16, area.y + 70 + (int64_t)index * 40,
                         area.width - 32, 36};
}

/* The action buttons sit in one row, or in two when the labels (up to
   "NO PICTURE") would not fit. */
static size_t accounts_action_columns(struct rect area) {
    int64_t width = (area.width - 32 - (ACCOUNTS_ACTION_COUNT - 1) * 8)
                  / ACCOUNTS_ACTION_COUNT;
    return width >= 10 * CHAR_WIDTH + 20 ? ACCOUNTS_ACTION_COUNT
                                          : (ACCOUNTS_ACTION_COUNT + 1) / 2;
}

static struct rect accounts_action_rect(struct rect area, size_t index) {
    size_t columns = accounts_action_columns(area);
    size_t rows = (ACCOUNTS_ACTION_COUNT + columns - 1) / columns;
    int64_t width = (area.width - 32 - ((int64_t)columns - 1) * 8)
                  / (int64_t)columns;
    int64_t row = (int64_t)(index / columns);
    return (struct rect){
        area.x + 16 + (int64_t)(index % columns) * (width + 8),
        area.y + area.height - 48 - ((int64_t)rows - 1 - row) * 40,
        width, 34};
}

static struct rect accounts_field_rect(struct rect area) {
    size_t columns = accounts_action_columns(area);
    int64_t extra = columns < ACCOUNTS_ACTION_COUNT ? 40 : 0;
    return (struct rect){area.x + 16, area.y + area.height - 128 - extra,
                         area.width - 32, 34};
}

static void draw_accounts(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    char heading[64] = "SIGNED IN AS ";
    size_t me = accounts_current();
    if (me != ACCOUNT_NONE) {
        append_text(heading, sizeof(heading), text_length(heading),
                    accounts_name(me));
    } else {
        text_copy(heading, sizeof(heading), "NOT SIGNED IN");
    }
    draw_text_clipped(area.x + 16, area.y + 16, area.width - 32, heading,
                      151, 190, 255);
    if (accounts_live_session()) {
        draw_text_clipped(area.x + 16, area.y + 70, area.width - 32,
                          "ACCOUNTS ARE MANAGED ON AN INSTALLED SYSTEM.",
                          200, 214, 255);
        return;
    }
    if (!fat16_system_mounted()) {
        draw_text_clipped(area.x + 16, area.y + 70, area.width - 32,
                          "NO DISK: ACCOUNTS NEED A FORMATTED DISK.",
                          200, 214, 255);
        return;
    }
    if (accounts_count() == 0) {
        draw_text_clipped(area.x + 16, area.y + 70, area.width - 32,
                          "NO ACCOUNTS YET. CHOOSE NEW TO CREATE ONE;",
                          200, 214, 255);
        draw_text_clipped(area.x + 16, area.y + 98, area.width - 32,
                          "THE FIRST ACCOUNT IS AN ADMINISTRATOR.",
                          200, 214, 255);
    }
    for (size_t i = 0; i < accounts_count(); i++) {
        struct rect row = accounts_row_rect(area, i);
        bool selected = i == accounts_selection;
        uint8_t red = selected ? (focused ? 70 : 46) : 32;
        uint8_t green = selected ? (focused ? 100 : 62) : 40;
        uint8_t blue = selected ? (focused ? 160 : 96) : 62;
        fill(row, red, green, blue);
        draw_avatar(row.x + 4, row.y + 3, row.height - 6, i, red, green, blue);
        char line[96] = "";
        size_t length = append_text(line, sizeof(line), 0, accounts_name(i));
        if (i == me) {
            length = append_text(line, sizeof(line), length, " (YOU)");
        }
        int64_t text_y = row.y + (row.height - CHAR_HEIGHT) / 2;
        draw_text_clipped(row.x + row.height + 6, text_y,
                          row.width / 2 - row.height - 6, line,
                          240, 245, 255);
        char details[48] = "";
        size_t details_length = append_text(
            details, sizeof(details), 0,
            accounts_is_admin(i) ? "ADMIN" : "STANDARD");
        append_text(details, sizeof(details), details_length,
                    accounts_has_password(i) ? ", PASSWORD" : ", NO PASSWORD");
        draw_text_clipped(row.x + row.width / 2, text_y,
                          row.width / 2 - 10, details, 170, 185, 215);
    }

    struct rect field = accounts_field_rect(area);
    const char *label = NULL;
    switch (accounts_prompt) {
    case ACCOUNTS_PROMPT_NEW_NAME:
        label = "NEW ACCOUNT NAME (ENTER: NEXT, ESC: CANCEL):";
        break;
    case ACCOUNTS_PROMPT_NEW_PASSWORD:
        label = "PASSWORD (EMPTY: NONE):";
        break;
    case ACCOUNTS_PROMPT_RENAME:
        label = "NEW NAME:";
        break;
    case ACCOUNTS_PROMPT_PASSWORD:
        label = "NEW PASSWORD (EMPTY: REMOVE PASSWORD):";
        break;
    case ACCOUNTS_PROMPT_DELETE:
        draw_text_clipped(field.x, field.y + 6, field.width,
                          "DELETE THIS ACCOUNT? FILES ARE KEPT. (Y/N)",
                          240, 205, 120);
        break;
    default:
        break;
    }
    if (label != NULL) {
        draw_text_clipped(field.x, field.y - 28, field.width, label,
                          200, 214, 255);
        draw_field(field, &accounts_field, focused);
    }
    if (accounts_message[0] != '\0') {
        draw_text_clipped(field.x, field.y + 42, field.width,
                          accounts_message,
                          accounts_message_error ? 255 : 150,
                          accounts_message_error ? 120 : 220,
                          accounts_message_error ? 120 : 150);
    }
    for (size_t i = 0; i < ACCOUNTS_ACTION_COUNT; i++) {
        draw_text_button(accounts_action_rect(area, i),
                         accounts_action_label(i),
                         accounts_prompt == ACCOUNTS_PROMPT_NONE
                         && accounts_action_allowed(
                             (enum accounts_action)i));
    }
}

static void accounts_click(struct rect area, int32_t x, int32_t y) {
    if (accounts_prompt != ACCOUNTS_PROMPT_NONE) {
        return;
    }
    for (size_t i = 0; i < accounts_count(); i++) {
        if (rect_contains(accounts_row_rect(area, i), x, y)) {
            accounts_selection = i;
            return;
        }
    }
    for (size_t i = 0; i < ACCOUNTS_ACTION_COUNT; i++) {
        if (rect_contains(accounts_action_rect(area, i), x, y)) {
            accounts_start((enum accounts_action)i);
            return;
        }
    }
}

/* --------------------------------------------------------- updates page */

/*
 * Settings > UPDATES runs /bin/update --gui (check or install) without a
 * Terminal. Its output comes here (updates_feed): lines starting with '@'
 * carry the state (see sdk/examples/update.c), the rest is the log shown
 * under SHOW LOG.
 */
#define UPDATES_TEXT 100
/* Release note lines are word-wrapped when drawn, so they can be longer. */
#define UPDATES_NOTE_TEXT 256
#define UPDATES_NOTE_LINES 32
#define UPDATES_LOG_LINES 48

enum updates_status {
    UPDATES_UNKNOWN,
    UPDATES_NONE,
    UPDATES_UP_TO_DATE,
    UPDATES_AVAILABLE,
    UPDATES_INSTALLED,
    UPDATES_ERROR,
};

enum updates_button {
    UPDATES_BUTTON_REFRESH,
    UPDATES_BUTTON_UPDATE, /* RESTART once installed */
    UPDATES_BUTTON_DETAILS,
    UPDATES_BUTTON_STORE, /* programs: opens the OPOS Store */
    UPDATES_BUTTON_RECOVERY, /* restart into OPOS Recovery */
    UPDATES_BUTTON_COUNT,
};

static enum updates_status updates_status;
static char updates_latest[32];
static char updates_phase[48];
static char updates_error[UPDATES_TEXT];
static int updates_progress = -1;
static char updates_notes[UPDATES_NOTE_LINES][UPDATES_NOTE_TEXT];
static size_t updates_note_count;
static char updates_log[UPDATES_LOG_LINES][UPDATES_TEXT];
static size_t updates_log_first;
static size_t updates_log_count;
static char updates_line[UPDATES_NOTE_TEXT + 16];
static size_t updates_line_length;
static bool updates_details;
static size_t updates_button;

static bool updates_admin(void) {
    return permission_session_identity().admin;
}

static bool updates_button_enabled(size_t button) {
    switch (button) {
    case UPDATES_BUTTON_REFRESH:
        return !updates_running && !installer_available();
    case UPDATES_BUTTON_UPDATE:
        return !updates_running
            && (updates_status == UPDATES_INSTALLED
                || (updates_status == UPDATES_AVAILABLE && updates_admin()));
    case UPDATES_BUTTON_RECOVERY:
        return !updates_running && !installer_available() && updates_admin();
    default:
        return true;
    }
}

static const char *updates_button_label(size_t button) {
    switch (button) {
    case UPDATES_BUTTON_REFRESH:
        return "REFRESH";
    case UPDATES_BUTTON_UPDATE:
        return updates_status == UPDATES_INSTALLED ? "RESTART NOW" : "UPDATE";
    case UPDATES_BUTTON_STORE:
        return "OPOS STORE";
    case UPDATES_BUTTON_RECOVERY:
        return "RECOVERY";
    default:
        return updates_details ? "HIDE LOG" : "SHOW LOG";
    }
}

static void updates_log_add(const char *text, size_t length) {
    size_t slot = (updates_log_first + updates_log_count) % UPDATES_LOG_LINES;
    if (updates_log_count == UPDATES_LOG_LINES) {
        updates_log_first = (updates_log_first + 1) % UPDATES_LOG_LINES;
    } else {
        updates_log_count++;
    }
    if (length >= UPDATES_TEXT) {
        length = UPDATES_TEXT - 1;
    }
    for (size_t i = 0; i < length; i++) {
        updates_log[slot][i] = text[i];
    }
    updates_log[slot][length] = '\0';
}

static void updates_copy(char *out, size_t capacity, const char *text,
                         size_t length) {
    if (length >= capacity) {
        length = capacity - 1;
    }
    for (size_t i = 0; i < length; i++) {
        out[i] = text[i];
    }
    out[length] = '\0';
}

/* One complete output line from the updater. */
static void updates_line_done(void) {
    const char *line = updates_line;
    size_t length = updates_line_length;
    updates_line_length = 0;
    if (length == 0 || line[0] != '@') {
        updates_log_add(line, length);
        return;
    }
    size_t key_end = 1;
    while (key_end < length && line[key_end] != ' ') {
        key_end++;
    }
    const char *value = line + (key_end < length ? key_end + 1 : length);
    size_t value_length = length - (size_t)(value - line);
    const char *key = line + 1;
    size_t key_length = key_end - 1;
    if (text_equals(key, key_length, "latest")) {
        updates_copy(updates_latest, sizeof(updates_latest), value,
                     value_length);
    } else if (text_equals(key, key_length, "notes")) {
        if (updates_note_count < UPDATES_NOTE_LINES) {
            updates_copy(updates_notes[updates_note_count++], UPDATES_NOTE_TEXT,
                         value, value_length);
        }
    } else if (text_equals(key, key_length, "phase")) {
        updates_copy(updates_phase, sizeof(updates_phase), value,
                     value_length);
    } else if (text_equals(key, key_length, "progress")) {
        int percent = 0;
        for (size_t i = 0; i < value_length && value[i] >= '0'
                           && value[i] <= '9' && percent < 1000; i++) {
            percent = percent * 10 + (value[i] - '0');
        }
        updates_progress = percent > 100 ? 100 : percent;
    } else if (text_equals(key, key_length, "error")) {
        updates_copy(updates_error, sizeof(updates_error), value,
                     value_length);
    } else if (text_equals(key, key_length, "status")) {
        if (text_equals(value, value_length, "none")) {
            updates_status = UPDATES_NONE;
        } else if (text_equals(value, value_length, "uptodate")) {
            updates_status = UPDATES_UP_TO_DATE;
        } else if (text_equals(value, value_length, "available")) {
            updates_status = UPDATES_AVAILABLE;
            updates_notify_available();
        } else if (text_equals(value, value_length, "installed")) {
            updates_status = UPDATES_INSTALLED;
        } else if (text_equals(value, value_length, "error")) {
            updates_status = UPDATES_ERROR;
        }
    }
}

/* Once per version, unless the UPDATES page is already in front. */
static void updates_notify_available(void) {
    static char notified[sizeof(updates_latest)];
    if (window_focused(WINDOW_SETTINGS)
        && settings_category == CATEGORY_UPDATES) {
        return;
    }
    if (updates_latest[0] != '\0'
        && text_equals(notified, text_length(notified), updates_latest)) {
        return;
    }
    text_copy(notified, sizeof(notified), updates_latest);
    char title[NOTIFY_TITLE_MAX] = "OPOS ";
    size_t length = append_text(title, sizeof(title), text_length(title),
                                updates_latest[0] != '\0' ? updates_latest
                                                          : "UPDATE");
    append_text(title, sizeof(title), length, " IS AVAILABLE");
    notify_post("OPOS UPDATES", title,
                "OPEN SETTINGS > UPDATES TO INSTALL IT.");
}

static void updates_feed(char character) {
    if (character == '\n') {
        updates_line_done();
    } else if (character != '\r'
               && updates_line_length + 1 < sizeof(updates_line)) {
        updates_line[updates_line_length++] = character;
    }
}

/* Runs /bin/update --gui check (install: --gui install). */
static void updates_start(bool install) {
    if (updates_running || installer_available()) {
        return;
    }
    updates_error[0] = '\0';
    updates_phase[0] = '\0';
    updates_progress = -1;
    updates_line_length = 0;
    /* An install sends the notes again. */
    updates_note_count = 0;
    if (!install) {
        updates_status = UPDATES_UNKNOWN;
        updates_latest[0] = '\0';
    }
    updates_log_add("", 0);
    static const char program[] = "/bin/update";
    const char *arguments = install ? "--gui install" : "--gui check";
    enum run_result result = app_launch(
        APP_FROM_UPDATES, program, sizeof(program) - 1, arguments,
        text_length(arguments), NULL, 0);
    updates_checked = true;
    if (result != RUN_STARTED) {
        updates_status = UPDATES_ERROR;
        text_copy(updates_error, sizeof(updates_error),
                  run_result_text(result));
        return;
    }
    updates_running = true;
}

/* The updater ended (from app_job_report). */
static void updates_finished(bool started, uint64_t exit_status) {
    if (updates_line_length != 0) {
        updates_line_done();
    }
    updates_running = false;
    updates_phase[0] = '\0';
    if (!started) {
        updates_status = UPDATES_ERROR;
        text_copy(updates_error, sizeof(updates_error),
                  "/BIN/UPDATE COULD NOT START");
    } else if (exit_status != 0 && updates_status != UPDATES_ERROR) {
        updates_status = UPDATES_ERROR;
        if (updates_error[0] == '\0') {
            text_copy(updates_error, sizeof(updates_error),
                      exit_status == 128 + 9 ? "THE UPDATER WAS ENDED"
                                             : "THE UPDATER FAILED");
        }
    }
    if (updates_status != UPDATES_INSTALLED) {
        updates_progress = -1;
    }
    if (updates_auto && updates_status == UPDATES_ERROR) {
        /* A background check failed (often no network yet): the next
           visit to UPDATES checks again instead of showing this error. */
        updates_checked = false;
    }
    updates_auto = false;
}

/*
 * Background checks: for an administrator, a minute after logging in and
 * then every 6 hours, so a new version shows up as a notification
 * (updates_notify_available) without opening Settings. Standard accounts
 * cannot install, so they are left out.
 */
#define UPDATES_AUTO_FIRST_TICKS (60u * 100u)
#define UPDATES_AUTO_EVERY_TICKS (6u * 60u * 60u * 100u)

static void updates_auto_schedule(void) {
    updates_auto_tick = timer_ticks() + UPDATES_AUTO_FIRST_TICKS;
}

static void updates_auto_poll(void) {
    if (updates_auto_tick == 0 || login_active || protected_active
        || timer_ticks() < updates_auto_tick) {
        return;
    }
    updates_auto_tick = timer_ticks() + UPDATES_AUTO_EVERY_TICKS;
    if (!updates_admin() || updates_running || installer_available()
        || updates_status == UPDATES_INSTALLED) {
        return;
    }
    updates_auto = true;
    updates_start(false);
    if (!updates_running) {
        updates_auto = false;
    }
}

/* Draws text word-wrapped in [x, x + width); returns the next line's y,
   stopping before bottom. */
static int64_t draw_wrapped(int64_t x, int64_t y, int64_t width,
                            int64_t bottom, const char *text, uint8_t red,
                            uint8_t green, uint8_t blue) {
    size_t columns = width > CHAR_WIDTH ? (size_t)(width / CHAR_WIDTH) : 1;
    if (columns > UPDATES_TEXT) {
        columns = UPDATES_TEXT; /* the piece buffer below */
    }
    size_t length = text_length(text);
    size_t start = 0;
    do {
        if (y + CHAR_HEIGHT > bottom) {
            return y;
        }
        size_t end = length - start > columns ? start + columns : length;
        if (end < length) {
            size_t space = end;
            while (space > start && text[space] != ' ') {
                space--;
            }
            if (space > start) {
                end = space;
            }
        }
        char piece[UPDATES_TEXT + 1];
        size_t count = end - start < UPDATES_TEXT ? end - start : UPDATES_TEXT;
        for (size_t i = 0; i < count; i++) {
            piece[i] = text[start + i];
        }
        piece[count] = '\0';
        draw_text_clipped(x, y, width, piece, red, green, blue);
        y += CHAR_HEIGHT + 6;
        start = end;
        while (start < length && text[start] == ' ') {
            start++;
        }
    } while (start < length);
    return y;
}

static struct rect updates_button_rect(struct rect area, size_t index) {
    int64_t width = (area.width - 32 - 2 * 8) / UPDATES_BUTTON_COUNT;
    return (struct rect){area.x + 16 + (int64_t)index * (width + 8),
                         area.y + area.height - 48, width, 34};
}

static void draw_updates(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    int64_t x = area.x + 16;
    int64_t width = area.width - 32;
    int64_t y = area.y + 16;

    char versions[96] = "OPOS ";
    size_t length = append_text(versions, sizeof(versions), 5,
                                update_current_version());
    if (updates_latest[0] != '\0'
        && (updates_status == UPDATES_AVAILABLE
            || updates_status == UPDATES_INSTALLED
            || (updates_running && updates_status != UPDATES_UP_TO_DATE))) {
        length = append_text(versions, sizeof(versions), length, "  ->  ");
        append_text(versions, sizeof(versions), length, updates_latest);
    }
    draw_text_clipped(x, y, width, versions, 151, 190, 255);
    y += 30;

    const char *status;
    uint8_t red = 200;
    uint8_t green = 214;
    uint8_t blue = 255;
    if (installer_available()) {
        status = "UPDATES NEED AN INSTALLED OPOS (THIS IS THE LIVE SYSTEM).";
    } else if (updates_running) {
        status = updates_phase[0] != '\0' ? updates_phase : "STARTING...";
    } else {
        switch (updates_status) {
        case UPDATES_NONE:
            status = "NO OPOS RELEASE HAS BEEN PUBLISHED YET.";
            break;
        case UPDATES_UP_TO_DATE:
            status = "OPOS IS UP TO DATE.";
            red = 150, green = 220, blue = 150;
            break;
        case UPDATES_AVAILABLE:
            status = updates_admin()
                ? "A NEW VERSION IS AVAILABLE."
                : "A NEW VERSION IS AVAILABLE. ONLY AN ADMINISTRATOR CAN "
                  "INSTALL IT.";
            red = 240, green = 210, blue = 120;
            break;
        case UPDATES_INSTALLED:
            status = "INSTALLED. RESTART TO USE THE NEW VERSION. THE BOOT "
                     "MENU KEEPS \"OPOS (PREVIOUS VERSION)\".";
            red = 150, green = 220, blue = 150;
            break;
        case UPDATES_ERROR:
            status = updates_error[0] != '\0' ? updates_error
                                              : "THE UPDATE FAILED.";
            red = 255, green = 120, blue = 120;
            break;
        default:
            status = "NOT CHECKED YET.";
            break;
        }
    }
    int64_t buttons_top = updates_button_rect(area, 0).y;
    y = draw_wrapped(x, y, width, buttons_top, status, red, green, blue);
    y += 6;
    /* Programs from the OPOS Store update separately (OPOS STORE). */
    char programs[80];
    if (store_running && !store_loaded) {
        text_copy(programs, sizeof(programs),
                  "PROGRAMS: CHECKING THE OPOS STORE...");
    } else if (!store_loaded) {
        text_copy(programs, sizeof(programs),
                  "PROGRAMS: OPEN THE OPOS STORE TO CHECK FOR UPDATES.");
    } else if (store_update_count == 0) {
        text_copy(programs, sizeof(programs),
                  "PROGRAMS: EVERY PROGRAM FROM THE OPOS STORE IS UP TO "
                  "DATE.");
    } else {
        size_t used = append_text(programs, sizeof(programs), 0,
                                  "PROGRAMS: ");
        used = append_decimal(programs, sizeof(programs), used,
                              store_update_count);
        append_text(programs, sizeof(programs), used,
                    store_update_count == 1
                        ? " UPDATE IN THE OPOS STORE."
                        : " UPDATES IN THE OPOS STORE.");
    }
    y = draw_wrapped(x, y, width, buttons_top, programs,
                     store_loaded && store_update_count != 0 ? 240 : 170,
                     store_loaded && store_update_count != 0 ? 210 : 180,
                     store_loaded && store_update_count != 0 ? 120 : 205);
    y += 6;

    if (updates_progress >= 0) {
        struct rect bar = {x, y, width - 70, 18};
        fill(bar, 40, 48, 70);
        fill((struct rect){bar.x, bar.y, bar.width * updates_progress / 100,
                           bar.height},
             90, 160, 240);
        char percent[8];
        size_t used = append_decimal(percent, sizeof(percent), 0,
                                     (uint64_t)updates_progress);
        append_text(percent, sizeof(percent), used, "%");
        draw_text_clipped(bar.x + bar.width + 12, bar.y, 60, percent,
                          230, 238, 255);
        y += 32;
    }

    /* Release notes, and the log below them under SHOW LOG. */
    int64_t bottom = buttons_top - 10;
    int64_t log_top = bottom;
    if (updates_details) {
        log_top = y + (bottom - y) / 2;
        if (updates_note_count == 0) {
            log_top = y;
        }
    }
    if (updates_note_count != 0 && y + 2 * LINE_HEIGHT < log_top) {
        struct rect box = {x, y, width, log_top - y - 8};
        fill(box, 32, 40, 62);
        draw_text_clipped(box.x + 10, box.y + 8, box.width - 20,
                          "RELEASE NOTES", 151, 190, 235);
        int64_t line_y = box.y + 8 + LINE_HEIGHT;
        for (size_t i = 0; i < updates_note_count; i++) {
            line_y = draw_wrapped(box.x + 10, line_y, box.width - 20,
                                  box.y + box.height - 4, updates_notes[i],
                                  225, 232, 245);
        }
    }
    if (updates_details && log_top + LINE_HEIGHT < bottom) {
        struct rect box = {x, log_top, width, bottom - log_top};
        fill(box, 14, 18, 28);
        /* The newest lines that fit. */
        size_t fit = (size_t)((box.height - 12) / (CHAR_HEIGHT + 6));
        size_t first = updates_log_count > fit ? updates_log_count - fit : 0;
        int64_t line_y = box.y + 6;
        for (size_t i = first; i < updates_log_count; i++) {
            const char *text =
                updates_log[(updates_log_first + i) % UPDATES_LOG_LINES];
            draw_text_clipped(box.x + 8, line_y, box.width - 16, text,
                              190, 200, 220);
            line_y += CHAR_HEIGHT + 6;
        }
    }

    for (size_t i = 0; i < UPDATES_BUTTON_COUNT; i++) {
        struct rect button = updates_button_rect(area, i);
        if (!updates_button_enabled(i)) {
            draw_text_button(button, updates_button_label(i), false);
        } else {
            draw_button(button, updates_button_label(i),
                        focused && i == updates_button);
        }
    }
}

static void updates_press(size_t button) {
    if (!updates_button_enabled(button)) {
        return;
    }
    switch (button) {
    case UPDATES_BUTTON_REFRESH:
        updates_start(false);
        break;
    case UPDATES_BUTTON_UPDATE:
        if (updates_status == UPDATES_INSTALLED) {
            desktop_power_off(true);
        } else {
            updates_start(true);
        }
        break;
    case UPDATES_BUTTON_STORE:
        store_open();
        break;
    case UPDATES_BUTTON_RECOVERY:
        /* The next start opens OPOS Recovery, once. */
        if (!recovery_request_next_start() || !desktop_power_off(true)) {
            set_status("COULD NOT RESTART INTO OPOS RECOVERY");
        }
        break;
    default:
        updates_details = !updates_details;
        break;
    }
}

static void updates_key(char character) {
    if (character == KEY_LEFT) {
        updates_button = (updates_button + UPDATES_BUTTON_COUNT - 1)
                       % UPDATES_BUTTON_COUNT;
    } else if (character == KEY_RIGHT) {
        updates_button = (updates_button + 1) % UPDATES_BUTTON_COUNT;
    } else if (character == '\n' || character == ' ') {
        updates_press(updates_button);
    }
}

static void updates_click(struct rect area, int32_t x, int32_t y) {
    for (size_t i = 0; i < UPDATES_BUTTON_COUNT; i++) {
        if (rect_contains(updates_button_rect(area, i), x, y)) {
            updates_button = i;
            updates_press(i);
            return;
        }
    }
}

/* -------------------------------------------------------------- session */

/* Shut down (false when ACPI cannot) or restart, after the shutdown sound
   (at most 1.5 s). The kernel shell's commands stay silent. */
static bool desktop_power_off(bool restart) {
    recovery_start_finished();
    if (system_sound_play(SYSTEM_SOUND_SHUTDOWN)) {
        system_sound_wait(1500);
    }
    if (restart) {
        power_reboot();
    }
    return power_shutdown();
}

/* timer_ticks() at which this start counts as finished (0: not pending). */
static uint64_t start_finished_tick;

/* After login: the account's places and home folder, default windows. */
static void desktop_session_start(void) {
    if (start_finished_tick == 0) {
        start_finished_tick = timer_ticks() + 60u * 100u;
    }
    appearance_load();
    files_places_rebuild();
    char home[96];
    size_t length = accounts_home_path(NULL, home, sizeof(home));
    if (length != 0) {
        files_set_path(home, length);
    }
    layout_load();
    if (z_count == 0) {
        welcome_open_first_time();
        window_open(WINDOW_TERMINAL);
    }
    char greeting[64] = "WELCOME, ";
    append_text(greeting, sizeof(greeting), text_length(greeting),
                accounts_name(accounts_current()));
    if (safe_start) {
        set_status("SAFE START: BASICS ONLY. RESTART TO LEAVE IT.");
    } else {
        set_status(greeting);
        updates_auto_schedule();
    }
}

/* Log out: close every window (the editor warns once about unsaved
   changes) and show the login screen. */
static void desktop_session_end(void) {
    if (!editor_may_discard()) {
        return;
    }
    system_sound_play(SYSTEM_SOUND_LOGOUT);
    apps_stop_all(); /* nothing keeps running as the old account */
    while (z_count != 0) {
        window_close(z_order[z_count - 1]);
    }
    accounts_logout();
    updates_auto_tick = 0;
    notify_clear();
    notifications_session_end();
    appearance_load();
    files_places_rebuild();
    files_set_path("/", 1);
    status_text[0] = '\0';
    login_show();
}

/* ------------------------------------------------------------ installer */

/*
 * OPOS Installer wizard, opened on boot from installation media. Closing it
 * leaves a live session ("try OPOS"). The engine is in installer.c.
 */
enum installer_page {
    INSTALLER_WELCOME,
    INSTALLER_DISK,
    INSTALLER_MODE,
    INSTALLER_PARTITIONS,
    INSTALLER_BOOT,
    INSTALLER_ACCOUNT,
    INSTALLER_CONFIRM,
    INSTALLER_RUNNING,
    INSTALLER_DONE,
    INSTALLER_FAILED,
    /* REPAIR AN INSTALLED OPOS: which one (RUNNING, DONE and FAILED
       follow, with installer_repairing set). */
    INSTALLER_REPAIR,
};

#define INSTALLER_BUTTON_WIDTH (16 * CHAR_WIDTH + 20)
#define INSTALLER_BUTTON_HEIGHT 36

static enum installer_page installer_page;
static const char *installer_step = "";
static unsigned installer_percent;
static const char *installer_error = "";
/* Account page: name, password, password again. */
static struct text_field installer_fields[3];
static size_t installer_focus;
static const char *installer_account_error = "";
/* Disk page: the chosen block disk (BLOCK_NO_DISK until the user picks
   one, unless only one disk can take OPOS), and what each disk holds. */
static size_t installer_disk = BLOCK_NO_DISK;
static size_t installer_disk_scroll;
static struct installer_disk_summary installer_summaries[BLOCK_MAX_DISKS];
/* Repair page: installed OPOS volumes found, the chosen one. */
static bool installer_repairing;
static size_t installer_repair_volumes[FAT16_MAX_VOLUMES];
static size_t installer_repair_count;
static size_t installer_repair_choice;

#define INSTALLER_DISK_ROW_HEIGHT 60
#define INSTALLER_DISK_LIST_TOP 98

/* Reads every disk's contents and drops a choice that became unusable. */
static void installer_scan_disks(void) {
    size_t usable = 0;
    size_t only_usable = 0;
    for (size_t i = 0; i < block_disk_count() && i < BLOCK_MAX_DISKS; i++) {
        (void)installer_disk_summary(i, &installer_summaries[i]);
        if (installer_disk_unusable(i) == NULL) {
            usable++;
            only_usable = i;
        }
    }
    if (installer_disk != BLOCK_NO_DISK
        && (installer_disk >= block_disk_count()
            || installer_disk_unusable(installer_disk) != NULL)) {
        installer_disk = BLOCK_NO_DISK;
    }
    if (installer_disk == BLOCK_NO_DISK && usable == 1) {
        installer_disk = only_usable;
    }
    installer_disk_scroll = 0;
}

static void installer_repair_open(void) {
    installer_repairing = true;
    installer_repair_count = installer_find_installs(
        installer_repair_volumes, FAT16_MAX_VOLUMES);
    installer_repair_choice = 0;
    installer_page = INSTALLER_REPAIR;
}

static void installer_open(void) {
    if (!windows[WINDOW_INSTALLER].open) {
        installer_repairing = false;
        installer_page = INSTALLER_WELCOME;
        installer_disk = BLOCK_NO_DISK;
        field_reset(&installer_fields[0], ACCOUNT_NAME_MAX, false);
        field_reset(&installer_fields[1], ACCOUNT_PASSWORD_MAX, true);
        field_reset(&installer_fields[2], ACCOUNT_PASSWORD_MAX, true);
        installer_focus = 0;
        installer_account_error = "";
    }
    window_open(WINDOW_INSTALLER);
}

/* Checks the account page; sets installer_account_error on failure. */
static bool installer_account_valid(void) {
    if (!accounts_name_valid(installer_fields[0].text)) {
        installer_account_error = accounts_result_text(ACCOUNT_BAD_NAME);
        installer_focus = 0;
        return false;
    }
    if (installer_fields[1].length != installer_fields[2].length
        || !text_equals(installer_fields[1].text, installer_fields[1].length,
                        installer_fields[2].text)) {
        installer_account_error = "THE PASSWORDS DO NOT MATCH";
        installer_focus = 2;
        return false;
    }
    installer_account_error = "";
    return true;
}

static struct rect installer_field_rect(struct rect area, size_t index) {
    int64_t width = area.width - 48 < 520 ? area.width - 48 : 520;
    return (struct rect){area.x + 24, area.y + 170 + (int64_t)index * 76,
                         width, 36};
}

static void draw_scene(void);
static void draw_button(struct rect area, const char *label, bool active);

static bool installer_disk_chosen(void) {
    return installer_disk != BLOCK_NO_DISK
        && installer_disk_unusable(installer_disk) == NULL;
}

static bool installer_disk_has_data(size_t disk) {
    return disk >= BLOCK_MAX_DISKS || !installer_summaries[disk].blank;
}

static size_t append_disk_size(char *buffer, size_t capacity, size_t offset,
                               uint64_t sectors) {
    uint64_t megabytes = sectors / 2048;
    if (megabytes >= 10240) {
        offset = append_decimal(buffer, capacity, offset, megabytes / 1024);
        return append_text(buffer, capacity, offset, " GB");
    }
    offset = append_decimal(buffer, capacity, offset, megabytes);
    return append_text(buffer, capacity, offset, " MB");
}

/* "20 GB  NVME NAMESPACE 1  VMware Virtual NVMe Disk" */
static void installer_disk_title(size_t disk, char *buffer, size_t capacity) {
    struct block_disk_info info;
    buffer[0] = '\0';
    if (!block_disk_info(disk, &info)) {
        return;
    }
    size_t length = append_disk_size(buffer, capacity, 0, info.sectors);
    length = append_text(buffer, capacity, length, "  ");
    length = append_text(buffer, capacity, length, info.location);
    if (info.model[0] != '\0') {
        length = append_text(buffer, capacity, length, "  ");
        append_text(buffer, capacity, length, info.model);
    }
}

/* "MBR: FAT32 19 GB, LINUX 1 GB" and the like. */
static void installer_disk_contents(size_t disk, char *buffer,
                                    size_t capacity) {
    const struct installer_disk_summary *summary = &installer_summaries[disk];
    size_t length = 0;
    buffer[0] = '\0';
    if (!summary->readable) {
        append_text(buffer, capacity, 0, "CANNOT BE READ");
    } else if (summary->blank) {
        append_text(buffer, capacity, 0, "EMPTY");
    } else if (summary->whole_disk_fat) {
        append_text(buffer, capacity, 0, "FAT FILESYSTEM, NO PARTITION TABLE");
    } else if (summary->gpt) {
        length = append_text(buffer, capacity, 0, "GPT: ");
        length = append_decimal(buffer, capacity, length,
                                summary->partition_count);
        append_text(buffer, capacity, length,
                    summary->partition_count == 1 ? " PARTITION"
                                                  : " PARTITIONS");
    } else if (summary->partition_count != 0) {
        length = append_text(buffer, capacity, 0, "MBR: ");
        for (size_t i = 0; i < summary->partition_count; i++) {
            if (i != 0) {
                length = append_text(buffer, capacity, length, ", ");
            }
            length = append_text(buffer, capacity, length,
                                 installer_partition_type_name(
                                     summary->mbr_types[i]));
            length = append_text(buffer, capacity, length, " ");
            length = append_disk_size(buffer, capacity, length,
                                      summary->mbr_sectors[i]);
        }
    } else {
        append_text(buffer, capacity, 0, "UNKNOWN DATA");
    }
}

static struct rect installer_disk_row(struct rect area, size_t row) {
    return (struct rect){area.x + 24,
                         area.y + INSTALLER_DISK_LIST_TOP
                             + (int64_t)row * INSTALLER_DISK_ROW_HEIGHT,
                         area.width - 48, INSTALLER_DISK_ROW_HEIGHT - 6};
}

/* Rows that fit between the list top and the buttons. */
static size_t installer_disk_rows(struct rect area) {
    int64_t space = area.height - INSTALLER_DISK_LIST_TOP
        - INSTALLER_BUTTON_HEIGHT - 70;
    return space < INSTALLER_DISK_ROW_HEIGHT
        ? 1 : (size_t)(space / INSTALLER_DISK_ROW_HEIGHT);
}

static void installer_disk_move(int direction) {
    size_t count = block_disk_count();
    if (count == 0) {
        return;
    }
    if (installer_disk == BLOCK_NO_DISK) {
        installer_disk = direction > 0 ? 0 : count - 1;
    } else if (direction > 0 && installer_disk + 1 < count) {
        installer_disk++;
    } else if (direction < 0 && installer_disk > 0) {
        installer_disk--;
    }
}

/* Mode page: erase the whole disk, or put OPOS into one partition. The
   partition plan is loaded when the mode page opens for a new disk and is
   kept while the user moves between the pages. */
static bool installer_manual;
static struct installer_layout installer_layout;
static size_t installer_layout_disk = BLOCK_NO_DISK;
/* Why manual partitioning is not offered for this disk, or NULL. */
static const char *installer_layout_error;
/* Partition page: selected row, size prompt for a new partition. */
static size_t installer_part_selection;
static bool installer_size_prompt;
static struct text_field installer_size_field;
static struct installer_region installer_size_region;
static const char *installer_part_message = "";
/* Boot page (partition installs): other systems found, and how OPOS is
   started on BIOS computers. The scan is also shown on the confirm page. */
static struct installer_boot_scan installer_boot;
static enum installer_boot_mode installer_boot_mode;

struct installer_part_row {
    bool free;
    size_t slot;
    struct installer_region region;
};

#define INSTALLER_PART_ROWS_MAX (INSTALLER_SLOTS * 2 + 1)

/* Partitions and free space in disk order. */
static size_t installer_part_rows(struct installer_part_row *rows) {
    struct installer_region free_regions[INSTALLER_SLOTS + 1];
    size_t free_count = installer_layout_free(&installer_layout,
                                              free_regions,
                                              INSTALLER_SLOTS + 1);
    size_t count = 0;
    for (size_t i = 0; i < INSTALLER_SLOTS; i++) {
        const struct installer_slot *slot = &installer_layout.slots[i];
        if (slot->type != 0) {
            rows[count++] = (struct installer_part_row){
                false, i, {slot->first, slot->sectors}};
        }
    }
    for (size_t i = 0; i < free_count; i++) {
        rows[count++] = (struct installer_part_row){
            true, INSTALLER_NO_SLOT, free_regions[i]};
    }
    for (size_t i = 1; i < count; i++) {
        struct installer_part_row row = rows[i];
        size_t at = i;
        while (at > 0 && rows[at - 1].region.first > row.region.first) {
            rows[at] = rows[at - 1];
            at--;
        }
        rows[at] = row;
    }
    return count;
}

static void installer_load_layout(void) {
    if (installer_layout_disk == installer_disk) {
        return;
    }
    installer_layout_disk = installer_disk;
    installer_layout_error = NULL;
    const char *error = "THE DISK CANNOT BE READ";
    if (!installer_layout_load(installer_disk, &installer_layout, &error)) {
        installer_layout_error = error;
        installer_manual = false;
    }
    installer_part_selection = 0;
    installer_size_prompt = false;
    installer_part_message = "";
}

static bool installer_layout_ready(void) {
    return installer_layout.target != INSTALLER_NO_SLOT
        && installer_layout_slot_problem(&installer_layout,
                                         installer_layout.target) == NULL;
}

static bool installer_boot_mode_ok(enum installer_boot_mode mode) {
    return installer_boot_mode_problem(&installer_layout, &installer_boot,
                                       mode) == NULL;
}

/* Scans for other systems; a partition install also gets the default
   boot choice for what it found. */
static void installer_scan_boot(bool choose_default) {
    installer_boot_scan(installer_disk,
                        installer_manual ? &installer_layout : NULL,
                        &installer_boot);
    if (choose_default && installer_manual) {
        installer_boot_mode =
            installer_boot_default_mode(&installer_layout, &installer_boot);
    }
}

static void installer_boot_move(int direction) {
    int mode = (int)installer_boot_mode;
    for (int step = 0; step < INSTALLER_BOOT_MODES; step++) {
        mode += direction;
        if (mode < 0 || mode >= INSTALLER_BOOT_MODES) {
            return;
        }
        if (installer_boot_mode_ok((enum installer_boot_mode)mode)) {
            installer_boot_mode = (enum installer_boot_mode)mode;
            return;
        }
    }
}

/* "menuentry ..." line for GRUB, to start the OPOS partition. */
static void installer_grub_entry(char *buffer, size_t capacity) {
    /* GPT disks normally boot with UEFI: GRUB starts OPOS's own Limine
       from the OPOS partition. */
    size_t length = append_text(buffer, capacity, 0,
                                installer_layout.gpt
                                    ? "menuentry \"OPOS\" { set root=(hd0,gpt"
                                    : "menuentry \"OPOS\" { set root=(hd0,msdos");
    length = append_decimal(buffer, capacity, length,
                            installer_layout.slots[installer_layout.target]
                                .number);
    append_text(buffer, capacity, length,
                installer_layout.gpt
                    ? "); chainloader /EFI/BOOT/BOOTX64.EFI }"
                    : "); chainloader +1 }");
}

static void installer_part_new(const struct installer_part_row *row) {
    installer_size_region = row->region;
    field_reset(&installer_size_field, 7, false);
    size_t length = append_decimal(installer_size_field.text,
                                   sizeof(installer_size_field.text), 0,
                                   row->region.sectors / 2048);
    installer_size_field.length = length;
    installer_size_prompt = true;
    installer_part_message = "";
}

static void installer_part_create(void) {
    uint64_t megabytes = 0;
    for (size_t i = 0; i < installer_size_field.length; i++) {
        char digit = installer_size_field.text[i];
        if (digit < '0' || digit > '9') {
            installer_part_message = "TYPE THE SIZE IN MB (DIGITS ONLY)";
            return;
        }
        megabytes = megabytes * 10 + (uint64_t)(digit - '0');
    }
    uint64_t sectors = megabytes * 2048;
    if (sectors > UINT32_MAX) {
        sectors = UINT32_MAX;
    }
    const char *error = "";
    if (!installer_layout_create(&installer_layout, &installer_size_region,
                                 (uint32_t)sectors, &error)) {
        installer_part_message = error;
        return;
    }
    installer_size_prompt = false;
    installer_part_message = "THE NEW PARTITION WILL HOLD OPOS";
    /* Select the new partition's row. */
    struct installer_part_row rows[INSTALLER_PART_ROWS_MAX];
    size_t count = installer_part_rows(rows);
    for (size_t i = 0; i < count; i++) {
        if (!rows[i].free && rows[i].slot == installer_layout.target) {
            installer_part_selection = i;
        }
    }
}

/* action: 'N' new, 'D' delete, 'U' use for OPOS. */
static void installer_part_action(char action) {
    struct installer_part_row rows[INSTALLER_PART_ROWS_MAX];
    size_t count = installer_part_rows(rows);
    if (installer_part_selection >= count) {
        return;
    }
    const struct installer_part_row *row = &rows[installer_part_selection];
    installer_part_message = "";
    if (action == 'N') {
        if (!row->free) {
            installer_part_message = "SELECT FREE SPACE TO MAKE A PARTITION";
        } else {
            installer_part_new(row);
        }
    } else if (action == 'D') {
        if (row->free) {
            installer_part_message = "SELECT A PARTITION TO DELETE";
        } else {
            (void)installer_layout_delete(&installer_layout, row->slot);
            installer_part_message = "DELETED IN THE PLAN; NOTHING IS WRITTEN YET";
            size_t remaining = installer_part_rows(rows);
            if (installer_part_selection >= remaining && remaining != 0) {
                installer_part_selection = remaining - 1;
            }
        }
    } else if (action == 'U') {
        if (row->free) {
            installer_part_new(row);
            return;
        }
        const char *problem =
            installer_layout_slot_problem(&installer_layout, row->slot);
        if (problem != NULL) {
            installer_part_message = problem;
        } else {
            installer_layout.target = row->slot;
            installer_part_message = "OPOS WILL BE INSTALLED HERE";
        }
    }
}

/* "PARTITION 2  NTFS/EXFAT  40 GB" */
static size_t installer_slot_text(size_t slot, char *buffer, size_t capacity,
                                  bool original) {
    const struct installer_slot *entry = &installer_layout.slots[slot];
    uint8_t type = original ? entry->original_type : entry->type;
    uint32_t sectors = original ? entry->original_sectors : entry->sectors;
    size_t length = append_text(buffer, capacity, 0, "PARTITION ");
    length = append_decimal(buffer, capacity, length,
                            original ? entry->original_number
                                     : entry->number);
    length = append_text(buffer, capacity, length, "  ");
    length = append_text(buffer, capacity, length,
                         !original && entry->created
                             ? "NEW"
                             : installer_partition_type_name(type));
    length = append_text(buffer, capacity, length, "  ");
    return append_disk_size(buffer, capacity, length, sectors);
}

/* Buttons under the partition list: NEW, DELETE, INSTALL HERE. */
static struct rect installer_part_button(struct rect area, size_t index) {
    int64_t width = INSTALLER_BUTTON_WIDTH;
    return (struct rect){area.x + 24 + (int64_t)index * (width + 12),
                         area.y + area.height - 2 * INSTALLER_BUTTON_HEIGHT
                             - 40,
                         width, INSTALLER_BUTTON_HEIGHT};
}

static struct rect installer_size_rect(struct rect area) {
    return (struct rect){area.x + 24,
                         area.y + area.height - 3 * INSTALLER_BUTTON_HEIGHT
                             - 70,
                         200, 36};
}

/* Right button is the primary action, left button goes back. */
static struct rect installer_button_rect(struct rect area, bool primary) {
    int64_t y = area.y + area.height - INSTALLER_BUTTON_HEIGHT - 16;
    int64_t x = primary
        ? area.x + area.width - INSTALLER_BUTTON_WIDTH - 16
        : area.x + area.width - 2 * INSTALLER_BUTTON_WIDTH - 32;
    return (struct rect){x, y, INSTALLER_BUTTON_WIDTH, INSTALLER_BUTTON_HEIGHT};
}

static struct rect installer_repair_button(struct rect area) {
    struct rect primary = installer_button_rect(area, true);
    return (struct rect){area.x + 16, primary.y, INSTALLER_BUTTON_WIDTH,
                         INSTALLER_BUTTON_HEIGHT};
}

static const char *installer_primary_label(void) {
    switch (installer_page) {
    case INSTALLER_WELCOME:
    case INSTALLER_DISK:
    case INSTALLER_MODE:
    case INSTALLER_PARTITIONS:
    case INSTALLER_BOOT:
    case INSTALLER_ACCOUNT:
        return "NEXT";
    case INSTALLER_CONFIRM:
        return installer_manual ? "FORMAT + INSTALL" : "ERASE + INSTALL";
    case INSTALLER_DONE:
        return "RESTART";
    case INSTALLER_FAILED:
        return "TRY AGAIN";
    case INSTALLER_REPAIR:
        return "REPAIR";
    default:
        return NULL;
    }
}

static const char *installer_back_label(void) {
    switch (installer_page) {
    case INSTALLER_WELCOME:
        return "TRY OPOS";
    case INSTALLER_DISK:
    case INSTALLER_MODE:
    case INSTALLER_PARTITIONS:
    case INSTALLER_BOOT:
    case INSTALLER_ACCOUNT:
    case INSTALLER_CONFIRM:
    case INSTALLER_REPAIR:
        return "BACK";
    case INSTALLER_DONE:
    case INSTALLER_FAILED:
        return "CLOSE";
    default:
        return NULL;
    }
}

static bool installer_primary_enabled(void) {
    switch (installer_page) {
    case INSTALLER_DISK:
    case INSTALLER_MODE:
        return installer_disk_chosen();
    case INSTALLER_PARTITIONS:
        return installer_disk_chosen() && !installer_size_prompt
            && installer_layout_ready();
    case INSTALLER_BOOT:
        return installer_disk_chosen() && installer_layout_ready()
            && installer_boot_mode_ok(installer_boot_mode);
    case INSTALLER_REPAIR:
        return installer_repair_choice < installer_repair_count;
    case INSTALLER_CONFIRM:
        return installer_disk_chosen()
            && (!installer_manual
                || (installer_layout_ready()
                    && installer_boot_mode_ok(installer_boot_mode)));
    default:
        return installer_primary_label() != NULL;
    }
}

static void installer_progress_update(const char *step, unsigned percent) {
    installer_step = step;
    installer_percent = percent > 100 ? 100 : percent;
    draw_scene();
}

static void installer_start(void) {
    installer_page = INSTALLER_RUNNING;
    installer_step = "STARTING";
    installer_percent = 0;
    draw_scene();
    const char *error = "UNKNOWN ERROR";
    bool installed = installer_manual
        ? installer_install_partition(&installer_layout, installer_boot_mode,
                                      installer_progress_update, &error)
        : installer_install(installer_disk, installer_progress_update,
                            &error);
    if (installed) {
        /* The fresh volume has no accounts; create the first one. */
        installer_progress_update("CREATING YOUR ACCOUNT", 100);
        accounts_load();
        enum account_result result = accounts_create(
            installer_fields[0].text, installer_fields[1].text, true);
        if (result == ACCOUNT_OK) {
            installer_page = INSTALLER_DONE;
        } else {
            installer_error = accounts_result_text(result);
            installer_page = INSTALLER_FAILED;
        }
    } else {
        installer_error = error;
        installer_page = INSTALLER_FAILED;
    }
    field_reset(&installer_fields[1], ACCOUNT_PASSWORD_MAX, true);
    field_reset(&installer_fields[2], ACCOUNT_PASSWORD_MAX, true);
    /* The disk changed: re-read its table next time, drop old listings. */
    installer_layout_disk = BLOCK_NO_DISK;
    files_refresh();
}

static void installer_repair_start(void) {
    installer_page = INSTALLER_RUNNING;
    installer_step = "STARTING";
    installer_percent = 0;
    draw_scene();
    const char *error = "UNKNOWN ERROR";
    size_t volume = installer_repair_volumes[installer_repair_choice];
    console_serial_log("OPOS: repairing an installed OPOS\n");
    if (installer_repair_install(volume, installer_progress_update, &error)) {
        console_serial_log("OPOS: installed OPOS repaired\n");
        installer_page = INSTALLER_DONE;
    } else {
        console_serial_log("OPOS: repairing the installed OPOS failed\n");
        installer_error = error;
        installer_page = INSTALLER_FAILED;
    }
    files_refresh();
}

static void installer_primary(void) {
    if (!installer_primary_enabled()) {
        return;
    }
    switch (installer_page) {
    case INSTALLER_REPAIR:
        installer_repair_start();
        break;
    case INSTALLER_WELCOME:
        installer_repairing = false;
        installer_page = INSTALLER_DISK;
        installer_scan_disks();
        break;
    case INSTALLER_DISK:
        installer_load_layout();
        installer_page = INSTALLER_MODE;
        break;
    case INSTALLER_MODE:
        installer_page = installer_manual ? INSTALLER_PARTITIONS
                                          : INSTALLER_ACCOUNT;
        break;
    case INSTALLER_PARTITIONS:
        installer_scan_boot(true);
        installer_page = INSTALLER_BOOT;
        break;
    case INSTALLER_BOOT:
        installer_page = INSTALLER_ACCOUNT;
        break;
    case INSTALLER_ACCOUNT:
        if (installer_account_valid()) {
            installer_scan_boot(false);
            installer_page = INSTALLER_CONFIRM;
        }
        break;
    case INSTALLER_CONFIRM:
        installer_start();
        break;
    case INSTALLER_DONE:
        power_reboot();
        break;
    case INSTALLER_FAILED:
        if (installer_repairing) {
            installer_repair_open();
            break;
        }
        installer_page = INSTALLER_DISK;
        installer_scan_disks();
        break;
    default:
        break;
    }
}

static void installer_back(void) {
    switch (installer_page) {
    case INSTALLER_DISK:
    case INSTALLER_REPAIR:
        installer_repairing = false;
        installer_page = INSTALLER_WELCOME;
        break;
    case INSTALLER_MODE:
        installer_page = INSTALLER_DISK;
        break;
    case INSTALLER_PARTITIONS:
        installer_size_prompt = false;
        installer_page = INSTALLER_MODE;
        break;
    case INSTALLER_BOOT:
        installer_page = INSTALLER_PARTITIONS;
        break;
    case INSTALLER_ACCOUNT:
        installer_page = installer_manual ? INSTALLER_BOOT : INSTALLER_MODE;
        break;
    case INSTALLER_CONFIRM:
        installer_page = INSTALLER_ACCOUNT;
        break;
    case INSTALLER_WELCOME:
    case INSTALLER_DONE:
    case INSTALLER_FAILED:
        window_close(WINDOW_INSTALLER);
        break;
    default:
        break;
    }
}

static void installer_partitions_key(char character) {
    if (installer_size_prompt) {
        if (character == '\n') {
            installer_part_create();
        } else if (character == KEY_ESCAPE) {
            installer_size_prompt = false;
            installer_part_message = "";
        } else if (character == '\b'
                   || (character >= '0' && character <= '9')) {
            installer_part_message = "";
            (void)field_key(&installer_size_field, character);
        }
        return;
    }
    struct installer_part_row rows[INSTALLER_PART_ROWS_MAX];
    size_t count = installer_part_rows(rows);
    if (character == KEY_UP && installer_part_selection > 0) {
        installer_part_selection--;
    } else if (character == KEY_DOWN && installer_part_selection + 1 < count) {
        installer_part_selection++;
    } else if (character == 'n' || character == 'N') {
        installer_part_action('N');
    } else if (character == 'd' || character == 'D'
               || character == KEY_DELETE) {
        installer_part_action('D');
    } else if (character == 'u' || character == 'U') {
        installer_part_action('U');
    } else if (character == '\n') {
        installer_primary();
    } else if (character == KEY_ESCAPE || character == '\b') {
        installer_back();
    }
}

static void installer_key(char character) {
    if (installer_page == INSTALLER_ACCOUNT) {
        if (character == '\t' || character == KEY_DOWN) {
            installer_focus = (installer_focus + 1) % 3;
        } else if (character == KEY_UP) {
            installer_focus = (installer_focus + 2) % 3;
        } else if (character == '\n') {
            /* Enter moves on from the name field; the password fields
               may stay empty, so Enter there tries NEXT. */
            if (installer_focus == 0) {
                installer_focus = 1;
            } else {
                installer_primary();
            }
        } else if (character == KEY_ESCAPE) {
            installer_back();
        } else {
            installer_account_error = "";
            (void)field_key(&installer_fields[installer_focus], character);
        }
        return;
    }
    if (installer_page == INSTALLER_PARTITIONS) {
        installer_partitions_key(character);
        return;
    }
    if (installer_page == INSTALLER_WELCOME
        && (character == 'r' || character == 'R')) {
        installer_repair_open();
    } else if (installer_page == INSTALLER_REPAIR
               && (character == KEY_UP || character == KEY_DOWN)) {
        if (character == KEY_UP && installer_repair_choice > 0) {
            installer_repair_choice--;
        } else if (character == KEY_DOWN
                   && installer_repair_choice + 1 < installer_repair_count) {
            installer_repair_choice++;
        }
    } else if (installer_page == INSTALLER_DISK
        && (character == KEY_UP || character == KEY_DOWN)) {
        installer_disk_move(character == KEY_UP ? -1 : 1);
    } else if (installer_page == INSTALLER_BOOT
               && (character == KEY_UP || character == KEY_DOWN)) {
        installer_boot_move(character == KEY_UP ? -1 : 1);
    } else if (installer_page == INSTALLER_MODE
               && (character == KEY_UP || character == KEY_DOWN)) {
        installer_manual = character == KEY_DOWN
            && installer_layout_error == NULL;
    } else if (character == '\n') {
        installer_primary();
    } else if (character == KEY_ESCAPE || character == '\b') {
        installer_back();
    }
}

#define INSTALLER_PART_ROW_HEIGHT 34

static struct rect installer_part_row_rect(struct rect area, size_t row) {
    return (struct rect){area.x + 24,
                         area.y + INSTALLER_DISK_LIST_TOP
                             + (int64_t)row * INSTALLER_PART_ROW_HEIGHT,
                         area.width - 48, INSTALLER_PART_ROW_HEIGHT - 4};
}

static void installer_partitions_click(struct rect area, int32_t x,
                                       int32_t y) {
    if (installer_size_prompt) {
        if (rect_contains(installer_part_button(area, 0), x, y)) {
            installer_part_create();
        } else if (rect_contains(installer_part_button(area, 1), x, y)) {
            installer_size_prompt = false;
            installer_part_message = "";
        }
        return;
    }
    struct installer_part_row rows[INSTALLER_PART_ROWS_MAX];
    size_t count = installer_part_rows(rows);
    for (size_t i = 0; i < count; i++) {
        if (rect_contains(installer_part_row_rect(area, i), x, y)) {
            installer_part_selection = i;
            return;
        }
    }
    static const char actions[3] = {'N', 'D', 'U'};
    for (size_t i = 0; i < 3; i++) {
        if (rect_contains(installer_part_button(area, i), x, y)) {
            installer_part_action(actions[i]);
            return;
        }
    }
}

static void installer_click(struct rect area, int32_t x, int32_t y) {
    if (installer_page == INSTALLER_DISK) {
        size_t rows = installer_disk_rows(area);
        for (size_t row = 0; row < rows; row++) {
            size_t disk = installer_disk_scroll + row;
            if (disk < block_disk_count()
                && rect_contains(installer_disk_row(area, row), x, y)) {
                installer_disk = disk;
                return;
            }
        }
    }
    if (installer_page == INSTALLER_MODE) {
        for (size_t option = 0; option < 2; option++) {
            if (rect_contains(installer_disk_row(area, option), x, y)) {
                installer_manual = option == 1
                    && installer_layout_error == NULL;
                return;
            }
        }
    }
    if (installer_page == INSTALLER_PARTITIONS) {
        installer_partitions_click(area, x, y);
    }
    if (installer_page == INSTALLER_BOOT) {
        for (size_t option = 0; option < INSTALLER_BOOT_MODES; option++) {
            if (rect_contains(installer_disk_row(area, option), x, y)) {
                if (installer_boot_mode_ok((enum installer_boot_mode)option)) {
                    installer_boot_mode = (enum installer_boot_mode)option;
                }
                return;
            }
        }
    }
    if (installer_page == INSTALLER_ACCOUNT) {
        for (size_t i = 0; i < 3; i++) {
            if (rect_contains(installer_field_rect(area, i), x, y)) {
                installer_focus = i;
                return;
            }
        }
    }
    if (installer_page == INSTALLER_WELCOME
        && rect_contains(installer_repair_button(area), x, y)) {
        installer_repair_open();
        return;
    }
    if (installer_page == INSTALLER_REPAIR) {
        for (size_t i = 0; i < installer_repair_count; i++) {
            if (rect_contains(installer_disk_row(area, i + 2), x, y)) {
                installer_repair_choice = i;
                return;
            }
        }
    }
    if (installer_primary_label() != NULL
        && rect_contains(installer_button_rect(area, true), x, y)) {
        installer_primary();
    } else if (installer_back_label() != NULL
               && rect_contains(installer_button_rect(area, false), x, y)) {
        installer_back();
    }
}

static void installer_line(struct rect area, size_t line, const char *text,
                           uint8_t red, uint8_t green, uint8_t blue) {
    draw_text_clipped(area.x + 24, area.y + 70 + (int64_t)line * 28,
                      area.width - 48, text, red, green, blue);
}

/* Lists the other systems the boot menu will offer, from screen line
   `line`, at most `limit` lines; returns the next free line. */
static size_t installer_boot_entries(struct rect area, size_t line,
                                     size_t limit) {
    if (installer_boot.entry_count == 0) {
        installer_line(area, line++,
                       "No other systems were found for the boot menu.",
                       130, 138, 155);
        return line;
    }
    installer_line(area, line++, "THE OPOS BOOT MENU WILL ALSO OFFER:", 200,
                   214, 255);
    for (size_t i = 0; i < installer_boot.entry_count; i++) {
        if (i + 2 > limit && i + 1 < installer_boot.entry_count) {
            char more[48] = "  ... AND ";
            size_t length = append_decimal(more, sizeof(more),
                                           text_length(more),
                                           installer_boot.entry_count - i);
            append_text(more, sizeof(more), length, " MORE");
            installer_line(area, line++, more, 170, 186, 225);
            break;
        }
        char text[64] = "  ";
        append_text(text, sizeof(text), 2, installer_boot.entries[i].title);
        installer_line(area, line++, text, 170, 186, 225);
    }
    return line;
}

/* What a boot mode does, for the boot and confirm pages. */
static const char *installer_boot_mode_detail(enum installer_boot_mode mode,
                                              bool *danger) {
    *danger = false;
    const char *problem = installer_boot_mode_problem(
        &installer_layout, &installer_boot, mode);
    if (problem != NULL) {
        return problem;
    }
    enum installer_boot_code code = installer_boot.code;
    switch (mode) {
    case INSTALLER_BOOT_LIMINE_MBR:
        if (code == INSTALLER_BOOT_CODE_GRUB) {
            *danger = true;
            return "REPLACES GRUB: LINUX WILL NOT START ON BIOS COMPUTERS.";
        }
        if (installer_boot.gap_used) {
            *danger = true;
            return "OVERWRITES BOOT DATA AFTER THE MBR (SAVED IN "
                   "/OPOS/BOOTBAK.BIN).";
        }
        if (code == INSTALLER_BOOT_CODE_STANDARD
            || code == INSTALLER_BOOT_CODE_UNKNOWN) {
            return "Replaces the boot code (saved in /OPOS/BOOTBAK.BIN); "
                   "other systems get menu entries.";
        }
        return "Limine starts first and shows OPOS and the other systems.";
    case INSTALLER_BOOT_ACTIVE:
        return "Marks the OPOS partition active; its menu offers the other "
               "systems.";
    case INSTALLER_BOOT_KEEP:
        if (installer_layout.gpt) {
            return "Start OPOS with GRUB (shown before installing) or by "
                   "choosing its loader in the firmware menu.";
        }
        if (code == INSTALLER_BOOT_CODE_GRUB) {
            return "GRUB stays. Add OPOS to the GRUB menu (shown before "
                   "installing).";
        }
        if (code == INSTALLER_BOOT_CODE_NONE) {
            *danger = true;
            return "Nothing starts OPOS on BIOS computers; UEFI only.";
        }
        return "Start OPOS from your boot manager or the UEFI boot menu.";
    case INSTALLER_BOOT_UEFI_DEFAULT:
        return "Limine replaces \\EFI\\BOOT\\BOOTX64.EFI (old one kept as "
               "BOOTX64.OLD) and offers all systems.";
    }
    return "";
}

/* GRUB needs an entry for OPOS: kept boot code on an MBR disk with GRUB,
   or any GPT disk left unchanged. */
static bool installer_shows_grub_entry(void) {
    return installer_manual && installer_boot_mode == INSTALLER_BOOT_KEEP
        && (installer_layout.gpt
            || installer_boot.code == INSTALLER_BOOT_CODE_GRUB);
}

static void draw_installer(struct rect area, bool focused) {
    (void)focused;
    fill(area, 24, 30, 46);
    static const char *const headings[] = {
        "WELCOME TO OPOS", "INSTALLATION DISK", "HOW TO USE THE DISK",
        "PARTITIONS", "STARTING OPOS AND OTHER SYSTEMS",
        "CREATE YOUR ACCOUNT",
        "READY TO INSTALL",
        "INSTALLING OPOS", "INSTALLATION COMPLETE", "INSTALLATION FAILED",
        "REPAIR AN INSTALLED OPOS",
    };
    const char *heading = headings[installer_page];
    if (installer_repairing) {
        heading = installer_page == INSTALLER_RUNNING ? "REPAIRING OPOS"
            : installer_page == INSTALLER_DONE ? "REPAIR COMPLETE"
            : installer_page == INSTALLER_FAILED ? "REPAIR FAILED"
            : heading;
    }
    draw_text_clipped(area.x + 24, area.y + 24, area.width - 48,
                      heading, 151, 190, 255);
    fill((struct rect){area.x + 24, area.y + 54, area.width - 48, 1},
         58, 66, 88);

    char disk[128] = "";
    char contents[128] = "";
    if (installer_disk != BLOCK_NO_DISK
        && installer_disk < block_disk_count()) {
        size_t length = append_text(disk, sizeof(disk), 0, "DISK: ");
        installer_disk_title(installer_disk, disk + length,
                             sizeof(disk) - length);
        length = append_text(contents, sizeof(contents), 0, "NOW HOLDS: ");
        installer_disk_contents(installer_disk, contents + length,
                                sizeof(contents) - length);
    }

    switch (installer_page) {
    case INSTALLER_WELCOME:
        installer_line(area, 0, "This wizard installs OPOS on this computer.",
                       230, 238, 255);
        installer_line(area, 2, "Choose TRY OPOS (or close this window) to use",
                       200, 214, 255);
        installer_line(area, 3, "OPOS from the installation media without",
                       200, 214, 255);
        installer_line(area, 4, "installing. Nothing is written to the disk.",
                       200, 214, 255);
        installer_line(area, 6, "You can reopen the installer from the Start menu.",
                       200, 214, 255);
        installer_line(area, 8, "OPOS on this computer no longer starts? Choose",
                       240, 205, 120);
        installer_line(area, 9, "REPAIR (or press R) to put its system files back.",
                       240, 205, 120);
        draw_button(installer_repair_button(area), "REPAIR", false);
        break;
    case INSTALLER_REPAIR: {
        char line[96];
        size_t at = append_text(line, sizeof(line), 0,
                                "Puts the system files of OPOS ");
        at = append_text(line, sizeof(line), at, update_current_version());
        (void)append_text(line, sizeof(line), at,
                          " from this media on the disk.");
        installer_line(area, 0, line, 230, 238, 255);
        installer_line(area, 1, "Files, accounts, settings and programs stay.",
                       200, 214, 255);
        if (installer_repair_count == 0) {
            installer_line(area, 3, "No installed OPOS was found.", 255, 120,
                           120);
            break;
        }
        for (size_t i = 0; i < installer_repair_count; i++) {
            struct rect row = installer_disk_row(area, i + 2);
            bool chosen = i == installer_repair_choice;
            fill(row, chosen ? 70 : 32, chosen ? 100 : 40, chosen ? 160 : 62);
            char text[80];
            size_t used = append_text(text, sizeof(text), 0,
                                      chosen ? "(*) " : "( ) ");
            recovery_drive_text(installer_repair_volumes[i], text + used,
                                sizeof(text) - used);
            draw_text_clipped(row.x + 12, row.y + (row.height - CHAR_HEIGHT) / 2,
                              row.width - 24, text, 240, 245, 255);
        }
        break;
    }
    case INSTALLER_DISK: {
        size_t count = block_disk_count();
        if (count == 0) {
            installer_line(area, 0, "No supported disk was found.", 255, 120,
                           120);
            installer_line(area, 2, "OPOS supports IDE, SATA, NVMe, PVSCSI, LSI Logic and BusLogic disks.",
                           200, 214, 255);
            break;
        }
        installer_line(area, 0,
                       "Choose the disk for OPOS (UP/DOWN or click).",
                       230, 238, 255);
        size_t rows = installer_disk_rows(area);
        if (installer_disk != BLOCK_NO_DISK) {
            if (installer_disk < installer_disk_scroll) {
                installer_disk_scroll = installer_disk;
            } else if (installer_disk >= installer_disk_scroll + rows) {
                installer_disk_scroll = installer_disk + 1 - rows;
            }
        }
        size_t shown = 0;
        for (size_t row = 0; row < rows; row++) {
            size_t index = installer_disk_scroll + row;
            if (index >= count) {
                break;
            }
            shown++;
            struct rect box = installer_disk_row(area, row);
            bool selected = index == installer_disk;
            const char *unusable = installer_disk_unusable(index);
            if (selected) {
                fill(box, 52, 72, 120);
            } else {
                fill(box, 34, 40, 58);
            }
            char title[128];
            char line[160];
            installer_disk_title(index, title, sizeof(title));
            installer_disk_contents(index, line, sizeof(line));
            if (unusable != NULL) {
                size_t length = text_length(line);
                length = append_text(line, sizeof(line), length, "  - ");
                append_text(line, sizeof(line), length, unusable);
            }
            draw_text_clipped(box.x + 12, box.y + 8, box.width - 24, title,
                              unusable != NULL ? 130 : 230,
                              unusable != NULL ? 138 : 238,
                              unusable != NULL ? 155 : 255);
            draw_text_clipped(box.x + 12, box.y + 30, box.width - 24, line,
                              unusable != NULL ? 200 : 170,
                              unusable != NULL ? 150 : 186,
                              unusable != NULL ? 110 : 225);
        }
        int64_t below = area.y + INSTALLER_DISK_LIST_TOP
            + (int64_t)shown * INSTALLER_DISK_ROW_HEIGHT + 8;
        if (count > rows) {
            char more[48] = "";
            size_t length = append_decimal(more, sizeof(more), 0, count);
            append_text(more, sizeof(more), length,
                        " DISKS - SCROLL WITH UP/DOWN");
            draw_text_clipped(area.x + 24, below, area.width - 48, more, 130,
                              138, 155);
            below += 28;
        }
        const char *status;
        uint8_t red = 200;
        uint8_t green = 214;
        uint8_t blue = 255;
        if (installer_disk == BLOCK_NO_DISK) {
            status = "Select a disk to continue.";
        } else if (installer_disk_unusable(installer_disk) != NULL) {
            status = "OPOS cannot be installed on the selected disk.";
            red = 255;
            green = 120;
            blue = 120;
        } else if (installer_disk_has_data(installer_disk)) {
            status = "ALL DATA ON THE SELECTED DISK WILL BE ERASED.";
            red = 240;
            green = 205;
            blue = 120;
        } else {
            status = "The selected disk is empty.";
        }
        draw_text_clipped(area.x + 24, below, area.width - 48, status, red,
                          green, blue);
        draw_text_clipped(area.x + 24, below + 28, area.width - 48,
                          "OPOS uses the whole disk: one FAT partition that "
                          "boots on BIOS and UEFI.",
                          130, 138, 155);
        break;
    }
    case INSTALLER_ACCOUNT: {
        installer_line(area, 0, "This account is an administrator. The password",
                       200, 214, 255);
        installer_line(area, 1, "is optional. TAB or ARROWS switch fields.",
                       200, 214, 255);
        static const char *const labels[] = {
            "NAME", "PASSWORD (OPTIONAL)", "PASSWORD AGAIN",
        };
        for (size_t i = 0; i < 3; i++) {
            struct rect field = installer_field_rect(area, i);
            draw_text_clipped(field.x, field.y - 26, field.width, labels[i],
                              230, 238, 255);
            draw_field(field, &installer_fields[i], installer_focus == i);
        }
        struct rect last = installer_field_rect(area, 2);
        draw_text_clipped(last.x, last.y + 50, area.width - 48,
                          installer_account_error, 255, 120, 120);
        break;
    }
    case INSTALLER_MODE: {
        installer_line(area, 0, disk, 230, 238, 255);
        static const char *const titles[2] = {
            "ERASE THE WHOLE DISK",
            "INSTALL INTO A PARTITION (KEEP THE OTHERS)",
        };
        const char *details[2] = {
            "OPOS gets one FAT partition that fills the disk.",
            installer_layout_error != NULL
                ? installer_layout_error
                : "Choose, make or delete partitions on the next page.",
        };
        for (size_t option = 0; option < 2; option++) {
            struct rect box = installer_disk_row(area, option);
            bool selected = installer_manual == (option == 1);
            bool usable = option == 0 || installer_layout_error == NULL;
            fill(box, selected ? 52 : 34, selected ? 72 : 40,
                 selected ? 120 : 58);
            draw_text_clipped(box.x + 12, box.y + 8, box.width - 24,
                              titles[option], usable ? 230 : 130,
                              usable ? 238 : 138, usable ? 255 : 155);
            draw_text_clipped(box.x + 12, box.y + 30, box.width - 24,
                              details[option], usable ? 170 : 200,
                              usable ? 186 : 150, usable ? 225 : 110);
        }
        draw_text_clipped(area.x + 24,
                          area.y + INSTALLER_DISK_LIST_TOP
                              + 2 * INSTALLER_DISK_ROW_HEIGHT + 8,
                          area.width - 48, contents, 200, 214, 255);
        break;
    }
    case INSTALLER_PARTITIONS: {
        installer_line(area, 0, disk, 230, 238, 255);
        struct installer_part_row rows[INSTALLER_PART_ROWS_MAX];
        size_t count = installer_part_rows(rows);
        if (installer_part_selection >= count && count != 0) {
            installer_part_selection = count - 1;
        }
        for (size_t i = 0; i < count; i++) {
            struct rect box = installer_part_row_rect(area, i);
            bool selected = i == installer_part_selection;
            char text[128];
            uint8_t red = 230;
            uint8_t green = 238;
            uint8_t blue = 255;
            if (rows[i].free) {
                size_t length = append_text(text, sizeof(text), 0,
                                            "FREE SPACE  ");
                append_disk_size(text, sizeof(text), length,
                                 rows[i].region.sectors);
                red = 150;
                green = 200;
                blue = 150;
            } else {
                size_t length = installer_slot_text(rows[i].slot, text,
                                                    sizeof(text), false);
                if (rows[i].slot == installer_layout.target) {
                    append_text(text, sizeof(text), length,
                                installer_layout.slots[rows[i].slot].created
                                    ? "  <- OPOS"
                                    : "  <- OPOS (WILL BE ERASED)");
                    red = 255;
                    green = 214;
                    blue = 120;
                }
            }
            fill(box, selected ? 52 : 34, selected ? 72 : 40,
                 selected ? 120 : 58);
            draw_text_clipped(box.x + 12,
                              box.y + (box.height - CHAR_HEIGHT) / 2,
                              box.width - 24, text, red, green, blue);
        }
        if (count == 0) {
            installer_line(area, 1, "The disk has no room for partitions.",
                           255, 120, 120);
        }
        int64_t below = area.y + INSTALLER_DISK_LIST_TOP
            + (int64_t)count * INSTALLER_PART_ROW_HEIGHT + 8;
        draw_text_clipped(area.x + 24, below, area.width - 48,
                          installer_part_message, 240, 205, 120);
        draw_text_clipped(area.x + 24, below + 28, area.width - 48,
                          "N: NEW  D: DELETE  U: INSTALL HERE  ENTER: NEXT",
                          130, 138, 155);
        if (installer_size_prompt) {
            struct rect field = installer_size_rect(area);
            draw_text_clipped(field.x, field.y - 26, area.width - 48,
                              "SIZE OF THE NEW PARTITION IN MB "
                              "(ENTER: CREATE, ESC: CANCEL)",
                              230, 238, 255);
            draw_field(field, &installer_size_field, true);
            draw_button(installer_part_button(area, 0), "CREATE", true);
            draw_button(installer_part_button(area, 1), "CANCEL", true);
        } else {
            static const char *const labels[3] = {
                "NEW", "DELETE", "INSTALL HERE",
            };
            for (size_t i = 0; i < 3; i++) {
                draw_button(installer_part_button(area, i), labels[i], true);
            }
        }
        break;
    }
    case INSTALLER_BOOT: {
        installer_line(area, 0, disk, 230, 238, 255);
        static const char *const titles[INSTALLER_BOOT_MODES] = {
            "OPOS BOOT MENU IN THE MBR (LIMINE)",
            "KEEP THE MBR CODE, MAKE THE OPOS PARTITION ACTIVE",
            "CHANGE NOTHING OUTSIDE THE OPOS PARTITION",
            "OPOS BOOT MENU AS THE DISK'S UEFI LOADER (EFI SYSTEM PARTITION)",
        };
        for (size_t option = 0; option < INSTALLER_BOOT_MODES; option++) {
            struct rect box = installer_disk_row(area, option);
            enum installer_boot_mode mode = (enum installer_boot_mode)option;
            bool selected = installer_boot_mode == mode;
            bool usable = installer_boot_mode_ok(mode);
            bool danger;
            const char *detail = installer_boot_mode_detail(mode, &danger);
            fill(box, selected ? 52 : 34, selected ? 72 : 40,
                 selected ? 120 : 58);
            draw_text_clipped(box.x + 12, box.y + 8, box.width - 24,
                              titles[option], usable ? 230 : 130,
                              usable ? 238 : 138, usable ? 255 : 155);
            draw_text_clipped(box.x + 12, box.y + 30, box.width - 24, detail,
                              !usable || danger ? 255 : 170,
                              !usable ? 150 : danger ? 120 : 186,
                              !usable ? 110 : danger ? 120 : 225);
        }
        /* Screen lines below the option rows. */
        size_t line = (size_t)(INSTALLER_DISK_LIST_TOP - 70
                               + INSTALLER_BOOT_MODES
                                   * INSTALLER_DISK_ROW_HEIGHT
                               + 27) / 28;
        char code[96] = "THE MBR NOW HOLDS: ";
        if (installer_layout.gpt) {
            size_t length = append_text(code, sizeof(code), 0,
                                        "GPT DISK. EFI SYSTEM PARTITION: ");
            if (installer_boot.esp_number != 0) {
                append_decimal(code, sizeof(code), length,
                               installer_boot.esp_number);
            } else {
                append_text(code, sizeof(code), length, "NONE");
            }
        } else {
            size_t length = append_text(code, sizeof(code), text_length(code),
                                        installer_boot_code_name(
                                            installer_boot.code));
            if (installer_boot.gap_used) {
                append_text(code, sizeof(code), length, " + DATA AFTER IT");
            }
        }
        installer_line(area, line++, code, 230, 238, 255);
        line = installer_boot_entries(area, line, 5);
        installer_line(area, line, "UP/DOWN or click to choose.", 130, 138,
                       155);
        break;
    }
    case INSTALLER_CONFIRM: {
        char account[64] = "ACCOUNT: ";
        size_t account_length = append_text(account, sizeof(account),
                                            text_length(account),
                                            installer_fields[0].text);
        append_text(account, sizeof(account), account_length,
                    installer_fields[1].length != 0 ? " (WITH PASSWORD)"
                                                    : " (NO PASSWORD)");
        installer_line(area, 0, disk, 230, 238, 255);
        installer_line(area, 1, account, 230, 238, 255);
        if (!installer_manual) {
            installer_line(area, 2, contents, 200, 214, 255);
            installer_line(area, 4, "ALL DATA ON THIS DISK WILL BE ERASED.",
                           255, 120, 120);
            installer_line(area, 5, "This cannot be undone.", 255, 120, 120);
            size_t next = installer_boot.entry_count != 0
                ? installer_boot_entries(area, 7, 4) + 1 : 7;
            installer_line(area, next, "Choose ERASE + INSTALL to start.",
                           200, 214, 255);
            break;
        }
        size_t line = 3;
        char text[160];
        if (installer_layout.target != INSTALLER_NO_SLOT) {
            size_t target = installer_layout.target;
            size_t length = append_text(text, sizeof(text), 0, "OPOS GOES INTO ");
            length += installer_slot_text(target, text + length,
                                          sizeof(text) - length, false);
            if (!installer_layout.slots[target].created) {
                append_text(text, sizeof(text), length,
                            ": ITS DATA WILL BE ERASED");
            }
            installer_line(area, line++, text,
                           installer_layout.slots[target].created ? 230 : 255,
                           installer_layout.slots[target].created ? 238 : 120,
                           installer_layout.slots[target].created ? 255 : 120);
        }
        for (size_t i = 0; i < INSTALLER_SLOTS; i++) {
            const struct installer_slot *slot = &installer_layout.slots[i];
            bool replaced = slot->original_type != 0
                && (slot->type == 0 || slot->created);
            if (!replaced) {
                continue;
            }
            size_t length = installer_slot_text(i, text, sizeof(text), true);
            append_text(text, sizeof(text), length,
                        " WILL BE DELETED WITH ITS DATA");
            installer_line(area, line++, text, 255, 120, 120);
        }
        bool others = false;
        for (size_t i = 0; i < INSTALLER_SLOTS; i++) {
            others = others
                || (installer_layout.slots[i].type != 0
                    && i != installer_layout.target);
        }
        line++;
        if (others) {
            installer_line(area, line++, "Other partitions are kept.",
                           200, 214, 255);
        }
        static const char *const boot_names[INSTALLER_BOOT_MODES] = {
            "BIOS BOOT: OPOS BOOT MENU (LIMINE) IN THE MBR",
            "BIOS BOOT: MBR CODE KEPT, OPOS PARTITION MADE ACTIVE",
            "BOOT: NOTHING CHANGES OUTSIDE THE OPOS PARTITION",
            "UEFI BOOT: OPOS BOOT MENU ON THE EFI SYSTEM PARTITION",
        };
        bool danger;
        const char *detail =
            installer_boot_mode_detail(installer_boot_mode, &danger);
        installer_line(area, line++, boot_names[installer_boot_mode], 230,
                       238, 255);
        installer_line(area, line++, detail, danger ? 255 : 200,
                       danger ? 120 : 214, danger ? 120 : 255);
        if (installer_shows_grub_entry()) {
            char entry[96];
            installer_grub_entry(entry, sizeof(entry));
            installer_line(area, line++,
                           "Then add to /etc/grub.d/40_custom (hd0 = the "
                           "first disk) and run update-grub:",
                           240, 205, 120);
            installer_line(area, line++, entry, 240, 205, 120);
        }
        if (installer_boot.entry_count != 0) {
            char count[64] = "OTHER SYSTEMS IN THE BOOT MENU: ";
            append_decimal(count, sizeof(count), text_length(count),
                           installer_boot.entry_count);
            installer_line(area, line++, count, 200, 214, 255);
        }
        line++;
        installer_line(area, line, "Choose FORMAT + INSTALL to start.", 200,
                       214, 255);
        break;
    }
    case INSTALLER_RUNNING: {
        installer_line(area, 0, installer_step, 230, 238, 255);
        struct rect bar = {area.x + 24, area.y + 120, area.width - 48, 24};
        fill(bar, 58, 66, 88);
        fill((struct rect){bar.x + 2, bar.y + 2,
                           (bar.width - 4) * installer_percent / 100,
                           bar.height - 4},
             110, 160, 255);
        char percent[16] = "";
        append_text(percent, sizeof(percent),
                    append_decimal(percent, sizeof(percent), 0,
                                   installer_percent),
                    "%");
        installer_line(area, 4, percent, 200, 214, 255);
        installer_line(area, 6, "Do not turn off the computer.", 240, 205,
                       120);
        break;
    }
    case INSTALLER_DONE:
        if (installer_repairing) {
            installer_line(area, 0, "The system files of OPOS on the disk "
                           "were replaced.", 230, 238, 255);
            installer_line(area, 2, "Remove the installation media, then "
                           "choose RESTART.", 200, 214, 255);
            installer_line(area, 3, "The first start checks the system "
                           "programs again; that can take", 200, 214, 255);
            installer_line(area, 4, "a few minutes.", 200, 214, 255);
            installer_line(area, 6, "If it still does not start, choose "
                           "OPOS Recovery in the boot menu.", 240, 205, 120);
            break;
        }
        installer_line(area, 0, "OPOS is installed.", 230, 238, 255);
        installer_line(area, 2, "Remove the installation media, then choose",
                       200, 214, 255);
        installer_line(area, 3, "RESTART to boot OPOS from the disk.", 200,
                       214, 255);
        installer_line(area, 5, "CLOSE keeps using this live session.", 200,
                       214, 255);
        if (installer_manual
            && installer_boot_mode == INSTALLER_BOOT_UEFI_DEFAULT) {
            installer_line(area, 7,
                           "If another system still starts first, choose "
                           "this disk itself (not its", 240, 205, 120);
            installer_line(area, 8,
                           "boot manager) in the firmware boot menu or move "
                           "it first in the boot order.", 240, 205, 120);
        }
        if (installer_shows_grub_entry()) {
            char entry[96];
            installer_grub_entry(entry, sizeof(entry));
            installer_line(area, 7,
                           "To start OPOS from GRUB, add this to "
                           "/etc/grub.d/40_custom and run update-grub:",
                           240, 205, 120);
            installer_line(area, 8, entry, 240, 205, 120);
        }
        break;
    case INSTALLER_FAILED:
        installer_line(area, 0, installer_error, 255, 120, 120);
        installer_line(area, 2, installer_repairing
                           ? "Choose TRY AGAIN to go back to the repair page."
                           : "Choose TRY AGAIN to go back to the disk page.",
                       200, 214, 255);
        break;
    }

    const char *primary = installer_primary_label();
    if (primary != NULL) {
        struct rect button = installer_button_rect(area, true);
        bool enabled = installer_primary_enabled();
        if (installer_page == INSTALLER_CONFIRM && enabled) {
            fill(button, 170, 60, 70);
            draw_text_clipped(button.x + 10,
                              button.y + (button.height - CHAR_HEIGHT) / 2,
                              button.width - 20, primary, 255, 255, 255);
        } else if (enabled) {
            draw_button(button, primary, true);
        } else {
            fill(button, 43, 48, 60);
            draw_text_clipped(button.x + 10,
                              button.y + (button.height - CHAR_HEIGHT) / 2,
                              button.width - 20, primary, 110, 118, 135);
        }
    }
    const char *back = installer_back_label();
    if (back != NULL) {
        draw_button(installer_button_rect(area, false), back, false);
    }
}

static void draw_window(enum window_kind kind) {
    struct rect frame = window_rect(kind);
    bool focused = window_focused(kind);
    /* Content never spills out of a window, however small it is resized. */
    int64_t clip_x = frame.x < 0 ? 0 : frame.x;
    int64_t clip_y = frame.y < 0 ? 0 : frame.y;
    int64_t clip_right = frame.x + frame.width;
    int64_t clip_bottom = frame.y + frame.height;
    if (clip_right <= clip_x || clip_bottom <= clip_y) {
        return;
    }
    if (windows[kind].fullscreen && window_is_app(kind)) {
        /* No frame: the program's picture is the whole screen. */
        console_set_clip(0, 0, (uint64_t)screen_width(),
                         (uint64_t)screen_height());
        draw_app(kind - WINDOW_APP, content_rect(frame));
        console_clear_clip();
        return;
    }
    console_set_clip((uint64_t)clip_x, (uint64_t)clip_y,
                     (uint64_t)(clip_right - clip_x),
                     (uint64_t)(clip_bottom - clip_y));
    if (focused) {
        fill(frame, 110, 160, 255);
    } else {
        fill(frame, 58, 66, 88);
    }
    struct rect title = title_rect(frame);
    fill(title, focused ? 36 : 30, focused ? 52 : 36, focused ? 86 : 52);
    draw_text_clipped(title.x + 10, title.y + 5,
                      title.width - 3 * TITLE_HEIGHT - 20, window_title(kind),
                      245, 248, 255);
    struct rect close = close_rect(frame);
    fill(close, focused ? 190 : 80, focused ? 70 : 60, focused ? 80 : 70);
    draw_text_clipped(close.x + 8, close.y + 5, CHAR_WIDTH, "X",
                      255, 255, 255);
    /* Maximize: a square outline; restore: two overlapping ones. */
    struct rect maximize = maximize_rect(frame);
    uint8_t icon = focused ? 235 : 170;
    if (windows[kind].maximized) {
        draw_frame_outline((struct rect){maximize.x + 11, maximize.y + 7,
                                         10, 10}, icon);
        fill((struct rect){maximize.x + 7, maximize.y + 11, 10, 10},
             focused ? 36 : 30, focused ? 52 : 36, focused ? 86 : 52);
        draw_frame_outline((struct rect){maximize.x + 7, maximize.y + 11,
                                         10, 10}, icon);
    } else {
        draw_frame_outline((struct rect){maximize.x + 8, maximize.y + 8,
                                         12, 12}, icon);
    }
    /* Minimize: a bar near the bottom. */
    struct rect minimize = minimize_rect(frame);
    fill((struct rect){minimize.x + 8, minimize.y + 18, 12, 2},
         icon, icon, icon);

    struct rect content = content_rect(frame);
    switch (kind) {
    case WINDOW_TERMINAL:
        draw_terminal(content, focused);
        break;
    case WINDOW_FILES:
        draw_files(content, focused);
        break;
    case WINDOW_TASKS:
        draw_tasks(content, focused);
        break;
    case WINDOW_SECURITY:
        draw_security(content, focused);
        break;
    case WINDOW_STORE:
        draw_store(content, focused);
        break;
    case WINDOW_IMAGE:
        draw_viewer(content);
        break;
    case WINDOW_SETTINGS:
        draw_settings(content, focused);
        break;
    case WINDOW_EDITOR:
        draw_editor(content, focused);
        break;
    case WINDOW_INSTALLER:
        draw_installer(content, focused);
        break;
    default:
        if (window_is_app(kind)) {
            draw_app(kind - WINDOW_APP, content);
        } else {
            draw_welcome(content);
        }
        break;
    }
    console_clear_clip();
}

/* -------------------------------------------------------------- taskbar */

static struct rect start_button_rect(void) {
    struct rect bar = taskbar_rect();
    if (taskbar_vertical()) {
        return (struct rect){bar.x + 6, bar.y + 6, bar.width - 12,
                             TASKBAR_HEIGHT - 10};
    }
    return (struct rect){bar.x + 6, bar.y + 5, START_BUTTON_WIDTH,
                         TASKBAR_HEIGHT - 10};
}

static struct rect task_button_rect(size_t index) {
    struct rect start = start_button_rect();
    if (taskbar_vertical()) {
        return (struct rect){
            start.x,
            start.y + start.height + 16 + (int64_t)index * (start.height + 6),
            start.width, start.height
        };
    }
    return (struct rect){
        start.x + start.width + 16 + (int64_t)index * (TASK_BUTTON_WIDTH + 6),
        start.y, TASK_BUTTON_WIDTH, start.height
    };
}

/* Date and time: one line along the top or bottom, two lines (date over
   time) at the bottom of a side taskbar. */
static struct rect clock_rect(void) {
    struct rect bar = taskbar_rect();
    if (taskbar_vertical()) {
        int64_t height = 2 * CHAR_HEIGHT + 16;
        return (struct rect){bar.x + 6, bar.y + bar.height - height - 6,
                             bar.width - 12, height};
    }
    return (struct rect){bar.x + bar.width - CLOCK_WIDTH, bar.y,
                         CLOCK_WIDTH - 10, bar.height};
}

/* Network status icon, next to the clock; only with a network card. */
#define NET_ICON_WIDTH 26
#define NET_ICON_HEIGHT 22

static bool net_icon_visible(void) {
    struct net_status status;
    net_get_status(&status);
    return status.card;
}

static struct rect net_icon_rect(void) {
    struct rect bar = taskbar_rect();
    struct rect clock = clock_rect();
    if (taskbar_vertical()) {
        return (struct rect){bar.x + (bar.width - NET_ICON_WIDTH) / 2,
                             clock.y - NET_ICON_HEIGHT - 8, NET_ICON_WIDTH,
                             NET_ICON_HEIGHT};
    }
    return (struct rect){clock.x - NET_ICON_WIDTH - 12,
                         bar.y + (bar.height - NET_ICON_HEIGHT) / 2,
                         NET_ICON_WIDTH, NET_ICON_HEIGHT};
}

/* Speaker icon, left of the network icon (or the clock); only with a
   sound output. A click opens the volume panel (volume_panel_*). */
#define SPEAKER_ICON_WIDTH 26
#define SPEAKER_ICON_HEIGHT 22

static bool speaker_icon_visible(void) {
    return sound_output_ready();
}

static struct rect speaker_icon_rect(void) {
    struct rect bar = taskbar_rect();
    struct rect next = net_icon_visible() ? net_icon_rect() : clock_rect();
    if (taskbar_vertical()) {
        return (struct rect){bar.x + (bar.width - SPEAKER_ICON_WIDTH) / 2,
                             next.y - SPEAKER_ICON_HEIGHT - 8,
                             SPEAKER_ICON_WIDTH, SPEAKER_ICON_HEIGHT};
    }
    return (struct rect){next.x - SPEAKER_ICON_WIDTH - 12,
                         bar.y + (bar.height - SPEAKER_ICON_HEIGHT) / 2,
                         SPEAKER_ICON_WIDTH, SPEAKER_ICON_HEIGHT};
}

/* Notification Center bell, left of the speaker icon (or the network
   icon, or the clock), with the unread count beside it. Not on the login
   screen. */
#define BELL_ICON_WIDTH 26
#define BELL_ICON_HEIGHT 22

/* "3", "9+" or "" without unread notifications. */
static void bell_count_text(char *text, size_t capacity) {
    size_t unread = notify_unread();
    text[0] = '\0';
    if (unread > 9) {
        append_text(text, capacity, 0, "9+");
    } else if (unread != 0) {
        char digit[2] = {(char)('0' + unread), '\0'};
        append_text(text, capacity, 0, digit);
    }
}

static struct rect bell_icon_rect(void) {
    struct rect bar = taskbar_rect();
    struct rect next = speaker_icon_visible() ? speaker_icon_rect()
                     : net_icon_visible() ? net_icon_rect() : clock_rect();
    char count[4];
    bell_count_text(count, sizeof(count));
    int64_t width = BELL_ICON_WIDTH;
    if (count[0] != '\0') {
        width += (int64_t)text_length(count) * CHAR_WIDTH + 4;
    }
    if (taskbar_vertical()) {
        int64_t room = bar.width - 12;
        width = width < room ? width : room;
        return (struct rect){bar.x + (bar.width - width) / 2,
                             next.y - BELL_ICON_HEIGHT - 8, width,
                             BELL_ICON_HEIGHT};
    }
    return (struct rect){next.x - width - 12,
                         bar.y + (bar.height - BELL_ICON_HEIGHT) / 2, width,
                         BELL_ICON_HEIGHT};
}

static void draw_bell_icon(void) {
    struct rect icon = bell_icon_rect();
    if (center_open) {
        fill(icon, 70, 100, 160);
    }
    char count[4];
    bell_count_text(count, sizeof(count));
    uint8_t red = count[0] != '\0' ? 255 : 150;
    uint8_t green = count[0] != '\0' ? 200 : 160;
    uint8_t blue = count[0] != '\0' ? 90 : 180;
    int64_t center = icon.x + BELL_ICON_WIDTH / 2;
    fill((struct rect){center - 1, icon.y + 2, 2, 2}, red, green, blue);
    for (int64_t row = 0; row < 12; row++) {
        int64_t half = 3 + row * 5 / 11;
        fill((struct rect){center - half, icon.y + 4 + row, 2 * half, 1},
             red, green, blue);
    }
    fill((struct rect){center - 10, icon.y + 16, 20, 2}, red, green, blue);
    fill((struct rect){center - 2, icon.y + 19, 4, 2}, red, green, blue);
    if (count[0] != '\0') {
        draw_text_clipped(icon.x + BELL_ICON_WIDTH,
                          icon.y + (icon.height - CHAR_HEIGHT) / 2,
                          icon.width - BELL_ICON_WIDTH, count, 255, 200, 90);
    }
}

/* False when the button would run into the clock or the status icons. */
static bool task_button_fits(struct rect button) {
    struct rect limit = bell_icon_rect();
    return taskbar_vertical() ? button.y + button.height <= limit.y - 10
                              : button.x + button.width <= limit.x - 10;
}

/* INSTALL OPOS is listed only on installation media, LOG OUT only while
   an account is logged in. */
static bool menu_action_visible(enum menu_action action) {
    if (action == MENU_INSTALL) {
        return installer_available();
    }
    if (action == MENU_LOG_OUT) {
        return accounts_current() != ACCOUNT_NONE;
    }
    return true;
}

static size_t menu_visible_count(void) {
    size_t count = 0;
    for (size_t i = 0; i < MENU_COUNT; i++) {
        count += menu_action_visible((enum menu_action)i) ? 1 : 0;
    }
    return count;
}

static enum menu_action menu_action_at(size_t index) {
    for (size_t i = 0; i < MENU_COUNT; i++) {
        if (!menu_action_visible((enum menu_action)i)) {
            continue;
        }
        if (index-- == 0) {
            return (enum menu_action)i;
        }
    }
    return MENU_COUNT;
}

/* With an account logged in, the menu starts with its picture and name. */
#define MENU_HEADER_HEIGHT 56

static int64_t menu_header_height(void) {
    return accounts_current() != ACCOUNT_NONE ? MENU_HEADER_HEIGHT : 0;
}

/*
 * A popup of the given size next to the taskbar: above or below it at x
 * (top/bottom taskbar), or beside it at y (side taskbar); kept on screen.
 */
static struct rect taskbar_popup_rect(int64_t x, int64_t y, int64_t width,
                                      int64_t height) {
    struct rect bar = taskbar_rect();
    switch (appearance_taskbar()) {
    case TASKBAR_TOP:
        y = bar.y + bar.height + 4;
        break;
    case TASKBAR_LEFT:
        x = bar.x + bar.width + 4;
        break;
    case TASKBAR_RIGHT:
        x = bar.x - width - 4;
        break;
    default:
        y = bar.y - height - 4;
        break;
    }
    if (x + width > screen_width()) {
        x = screen_width() - width;
    }
    if (y + height > screen_height()) {
        y = screen_height() - height;
    }
    return (struct rect){x < 0 ? 0 : x, y < 0 ? 0 : y, width, height};
}

static struct rect menu_rect(void) {
    int64_t height = (int64_t)menu_visible_count() * MENU_ITEM_HEIGHT + 12
                   + menu_header_height();
    struct rect start = start_button_rect();
    return taskbar_popup_rect(6, start.y, MENU_WIDTH, height);
}

static struct rect menu_item_rect(size_t index) {
    struct rect menu = menu_rect();
    return (struct rect){menu.x + 6,
                         menu.y + 6 + menu_header_height()
                             + (int64_t)index * MENU_ITEM_HEIGHT,
                         menu.width - 12, MENU_ITEM_HEIGHT};
}

/*
 * Taskbar context menu (right-click on the taskbar): window layout,
 * taskbar position, Task Manager and the Settings DESKTOP page.
 */
enum taskbar_menu_item {
    TASKBAR_MENU_LAYOUT,
    TASKBAR_MENU_BOTTOM,
    TASKBAR_MENU_TOP,
    TASKBAR_MENU_LEFT,
    TASKBAR_MENU_RIGHT,
    TASKBAR_MENU_AUTOHIDE,
    TASKBAR_MENU_TASKS,
    TASKBAR_MENU_SETTINGS,
    TASKBAR_MENU_COUNT
};

static bool taskbar_menu_open;
static size_t taskbar_menu_selection;
static int64_t taskbar_menu_x;
static int64_t taskbar_menu_y;

/*
 * Auto-hide: the taskbar shows while Super is held, while the Start menu or
 * the taskbar menu is open, and while the pointer is on it (it appears when
 * the pointer touches that screen edge, and stays while a button is being
 * dragged).
 */
static bool taskbar_pointer_reveal;
/* The network popup (click on the network icon). */
static bool net_popup_open;
/* The volume panel (click on the speaker icon). */
static bool volume_panel_open;

static bool front_window_fullscreen(void) {
    return z_count != 0 && windows[z_order[z_count - 1]].fullscreen;
}

/* A full-screen window in front hides the taskbar as auto-hide does, but
   the pointer at the screen edge does not bring it back (games move the
   pointer there); Super or the Start menu does. */
static bool taskbar_shown(void) {
    if (front_window_fullscreen()) {
        return start_menu_open || taskbar_menu_open || net_popup_open
            || volume_panel_open || keyboard_super_held();
    }
    return !appearance_taskbar_autohide() || start_menu_open
        || taskbar_menu_open || net_popup_open || volume_panel_open
        || taskbar_pointer_reveal || keyboard_super_held();
}

/* Returns true when the pointer revealed or hid the taskbar. */
static bool taskbar_track_pointer(int32_t x, int32_t y, bool dragging) {
    bool before = taskbar_pointer_reveal;
    bool at_edge;
    switch (appearance_taskbar()) {
    case TASKBAR_TOP:
        at_edge = y <= 1;
        break;
    case TASKBAR_LEFT:
        at_edge = x <= 1;
        break;
    case TASKBAR_RIGHT:
        at_edge = x >= screen_width() - 2;
        break;
    default:
        at_edge = y >= screen_height() - 2;
        break;
    }
    taskbar_pointer_reveal =
        appearance_taskbar_autohide()
        && (at_edge || dragging
            || (before && rect_contains(taskbar_rect(), x, y)));
    return taskbar_pointer_reveal != before;
}

static struct rect taskbar_menu_rect(void) {
    return taskbar_popup_rect(taskbar_menu_x, taskbar_menu_y,
                              TASKBAR_MENU_WIDTH,
                              TASKBAR_MENU_COUNT * MENU_ITEM_HEIGHT + 12);
}

static struct rect taskbar_menu_item_rect(size_t index) {
    struct rect menu = taskbar_menu_rect();
    return (struct rect){menu.x + 6,
                         menu.y + 6 + (int64_t)index * MENU_ITEM_HEIGHT,
                         menu.width - 12, MENU_ITEM_HEIGHT};
}

static void taskbar_menu_label(size_t item, char *text, size_t capacity) {
    static const char *const labels[TASKBAR_MENU_COUNT] = {
        "", "BOTTOM", "TOP", "LEFT", "RIGHT", "", "TASK MANAGER",
        "TASKBAR SETTINGS",
    };
    if (item == TASKBAR_MENU_LAYOUT) {
        append_text(text, capacity, 0,
                    tiled_layout ? "SWITCH TO FLOATING" : "SWITCH TO TILING");
        return;
    }
    if (item == TASKBAR_MENU_AUTOHIDE) {
        append_text(text, capacity, 0,
                    appearance_taskbar_autohide() ? "* AUTO-HIDE TASKBAR"
                                                  : "  AUTO-HIDE TASKBAR");
        return;
    }
    size_t length = 0;
    if (item >= TASKBAR_MENU_BOTTOM && item <= TASKBAR_MENU_RIGHT) {
        bool current = appearance_taskbar()
                     == (enum taskbar_position)(item - TASKBAR_MENU_BOTTOM);
        length = append_text(text, capacity, 0, current ? "* " : "  ");
        length = append_text(text, capacity, length, "TASKBAR ");
    }
    append_text(text, capacity, length, labels[item]);
}

static void draw_button(struct rect area, const char *label, bool active) {
    fill(area, active ? 70 : 43, active ? 100 : 56, active ? 160 : 84);
    draw_text_clipped(area.x + 10, area.y + (area.height - CHAR_HEIGHT) / 2,
                      area.width - 20, label, 240, 245, 255);
}

static void draw_net_icon(void);
static void draw_speaker_icon(void);

static void draw_taskbar(void) {
    struct rect bar = taskbar_rect();
    fill(bar, 20, 26, 40);
    /* A light line on the edge that faces the windows. */
    switch (appearance_taskbar()) {
    case TASKBAR_TOP:
        fill((struct rect){bar.x, bar.y + bar.height - 1, bar.width, 1},
             70, 90, 130);
        break;
    case TASKBAR_LEFT:
        fill((struct rect){bar.x + bar.width - 1, bar.y, 1, bar.height},
             70, 90, 130);
        break;
    case TASKBAR_RIGHT:
        fill((struct rect){bar.x, bar.y, 1, bar.height}, 70, 90, 130);
        break;
    default:
        fill((struct rect){bar.x, bar.y, bar.width, 1}, 70, 90, 130);
        break;
    }
    draw_button(start_button_rect(), "START", start_menu_open);
    for (size_t i = 0; i < bar_count; i++) {
        struct rect button = task_button_rect(i);
        if (!task_button_fits(button)) {
            break;
        }
        draw_button(button, window_title(bar_order[i]),
                    window_focused(bar_order[i]));
    }

    char date[16] = "";
    char time[16] = "";
    struct rtc_time now;
    if (rtc_read(&now)) {
        append_date(date, sizeof(date), 0, &now);
        append_time(time, sizeof(time), 0, &now);
    } else {
        uint64_t seconds = timer_ticks() / 100;
        size_t length = append_two_digits(time, sizeof(time), 0,
                                          seconds / 3600);
        length = append_text(time, sizeof(time), length, ":");
        length = append_two_digits(time, sizeof(time), length,
                                   seconds / 60 % 60);
        length = append_text(time, sizeof(time), length, ":");
        append_two_digits(time, sizeof(time), length, seconds % 60);
    }
    draw_net_icon();
    draw_speaker_icon();
    draw_bell_icon();
    struct rect clock = clock_rect();
    if (taskbar_vertical()) {
        draw_text_clipped(clock.x + 4, clock.y + 4, clock.width - 8, date,
                          230, 238, 255);
        draw_text_clipped(clock.x + 4, clock.y + 8 + CHAR_HEIGHT,
                          clock.width - 8, time, 230, 238, 255);
    } else {
        char line[32] = "";
        size_t length = append_text(line, sizeof(line), 0, date);
        if (length != 0) {
            length = append_text(line, sizeof(line), length, " ");
        }
        append_text(line, sizeof(line), length, time);
        draw_text_clipped(clock.x, clock.y + (clock.height - CHAR_HEIGHT) / 2,
                          clock.width, line, 230, 238, 255);
    }
}

/*
 * Three rising bars: bright when connected, dim while DHCP is still
 * asking, with a red cross when the link (cable) is down.
 */
static void draw_net_icon(void) {
    struct net_status status;
    net_get_status(&status);
    if (!status.card) {
        return;
    }
    struct rect icon = net_icon_rect();
    if (net_popup_open) {
        fill(icon, 70, 100, 160);
    }
    for (int i = 0; i < 3; i++) {
        int64_t height = 6 + 5 * i;
        struct rect bar = {icon.x + 4 + 7 * i,
                           icon.y + icon.height - 3 - height, 4, height};
        if (status.configured) {
            fill(bar, 230, 238, 255);
        } else {
            fill(bar, 110, 120, 140);
        }
    }
    if (!status.link) {
        for (int i = 0; i < 9; i++) {
            fill((struct rect){icon.x + icon.width - 11 + i, icon.y + 2 + i,
                               2, 2}, 240, 90, 90);
            fill((struct rect){icon.x + icon.width - 3 - i, icon.y + 2 + i,
                               2, 2}, 240, 90, 90);
        }
    }
}

#define NET_POPUP_LINES 6
static char net_popup_text[NET_POPUP_LINES][72];
static size_t net_popup_count;

static void net_popup_add(const char *line) {
    if (net_popup_count < NET_POPUP_LINES) {
        net_popup_text[net_popup_count][0] = '\0';
        append_text(net_popup_text[net_popup_count],
                    sizeof(net_popup_text[0]), 0, line);
        net_popup_count++;
    }
}

/* Sized to the current text (net_describe), so it fills the lines too. */
static struct rect net_popup_rect(void) {
    net_popup_count = 0;
    net_describe(net_popup_add);
    size_t columns = 20;
    for (size_t i = 0; i < net_popup_count; i++) {
        size_t length = text_length(net_popup_text[i]);
        columns = length > columns ? length : columns;
    }
    struct rect icon = net_icon_rect();
    int64_t width = (int64_t)columns * CHAR_WIDTH + 26;
    int64_t height = (int64_t)net_popup_count * (CHAR_HEIGHT + 6) + 16;
    return taskbar_popup_rect(icon.x + icon.width - width, icon.y, width,
                              height);
}

static void draw_net_popup(void) {
    if (!net_popup_open) {
        return;
    }
    struct rect popup = net_popup_rect();
    fill(popup, 110, 160, 255);
    fill((struct rect){popup.x + 2, popup.y + 2, popup.width - 4,
                       popup.height - 4}, 26, 34, 54);
    for (size_t i = 0; i < net_popup_count; i++) {
        draw_text_clipped(popup.x + 12,
                          popup.y + 10 + (int64_t)i * (CHAR_HEIGHT + 6),
                          popup.width - 24, net_popup_text[i], 230, 238, 255);
    }
}

/*
 * The volume keys (set-1 E0 30 up, E0 2E down, E0 20 mute) change the
 * master volume in steps of 5; a small popup over the clock shows the
 * result for two seconds.
 */
#define VOLUME_KEY_UP 0xb0
#define VOLUME_KEY_DOWN 0xae
#define VOLUME_KEY_MUTE 0xa0
#define VOLUME_STEP 5u
#define VOLUME_POPUP_TICKS 200u
static uint64_t volume_popup_until;

/* Raises (delta > 0) or lowers the master volume one step, unmutes, and
   clicks at the new level (volume keys and Settings > SOUND). */
static void volume_step(int delta) {
    uint32_t volume = sound_volume();
    volume = delta > 0
        ? (volume + VOLUME_STEP > 100 ? 100 : volume + VOLUME_STEP)
        : (volume < VOLUME_STEP ? 0 : volume - VOLUME_STEP);
    sound_set_muted(false);
    sound_set_volume(volume);
    system_sound_play(SYSTEM_SOUND_VOLUME);
}

/* True when key was a volume key (the popup then needs drawing). */
static bool volume_key(uint8_t key) {
    if (key == VOLUME_KEY_UP || key == VOLUME_KEY_DOWN) {
        volume_step(key == VOLUME_KEY_UP ? 1 : -1);
    } else if (key == VOLUME_KEY_MUTE) {
        sound_set_muted(!sound_muted());
    } else {
        return false;
    }
    /* An open volume panel shows the change itself. */
    if (!volume_panel_open) {
        volume_popup_until = timer_ticks() + VOLUME_POPUP_TICKS;
    }
    return true;
}

/* "VOLUME 45%", "MUTED" or "NO SOUND OUTPUT". */
static void volume_text(char *line, size_t capacity) {
    line[0] = '\0';
    if (!sound_output_ready()) {
        append_text(line, capacity, 0, "NO SOUND OUTPUT");
    } else if (sound_muted()) {
        append_text(line, capacity, 0, "MUTED");
    } else {
        size_t length = append_text(line, capacity, 0, "VOLUME ");
        length = append_decimal(line, capacity, length, sound_volume());
        append_text(line, capacity, length, "%");
    }
}

static struct rect volume_popup_rect(void) {
    struct rect clock = clock_rect();
    int64_t width = 16 * CHAR_WIDTH + 26;
    int64_t height = CHAR_HEIGHT + 30;
    return taskbar_popup_rect(clock.x + clock.width - width, clock.y, width,
                              height);
}

static void draw_volume_popup(void) {
    if (volume_popup_until == 0) {
        return;
    }
    struct rect popup = volume_popup_rect();
    fill(popup, 110, 160, 255);
    fill((struct rect){popup.x + 2, popup.y + 2, popup.width - 4,
                       popup.height - 4}, 26, 34, 54);
    char line[24];
    volume_text(line, sizeof(line));
    uint32_t volume = sound_volume();
    draw_text_clipped(popup.x + 12, popup.y + 8, popup.width - 24, line,
                      230, 238, 255);
    struct rect bar = {popup.x + 12, popup.y + 14 + CHAR_HEIGHT,
                       popup.width - 24, 6};
    fill(bar, 60, 70, 95);
    if (sound_output_ready() && !sound_muted()) {
        fill((struct rect){bar.x, bar.y, bar.width * (int64_t)volume / 100,
                           bar.height}, 110, 160, 255);
    }
}

/*
 * The speaker icon: a cone with one to three waves by volume, or a red
 * cross when muted or at 0.
 */
static void draw_speaker_icon(void) {
    if (!speaker_icon_visible()) {
        return;
    }
    struct rect icon = speaker_icon_rect();
    if (volume_panel_open) {
        fill(icon, 70, 100, 160);
    }
    int64_t middle = icon.y + icon.height / 2;
    fill((struct rect){icon.x + 3, middle - 3, 4, 6}, 230, 238, 255);
    for (int64_t c = 0; c < 6; c++) {
        fill((struct rect){icon.x + 7 + c, middle - 3 - c, 1, 6 + 2 * c},
             230, 238, 255);
    }
    uint32_t volume = sound_volume();
    if (sound_muted() || volume == 0) {
        for (int i = 0; i < 7; i++) {
            fill((struct rect){icon.x + 16 + i, middle - 4 + i, 2, 2},
                 240, 90, 90);
            fill((struct rect){icon.x + 22 - i, middle - 4 + i, 2, 2},
                 240, 90, 90);
        }
        return;
    }
    int waves = volume < 34 ? 1 : volume < 67 ? 2 : 3;
    for (int w = 0; w < waves; w++) {
        int64_t x = icon.x + 15 + 4 * w;
        int64_t half = 3 + 2 * w;
        fill((struct rect){x, middle - half + 1, 2, 2 * half - 2},
             230, 238, 255);
        fill((struct rect){x - 1, middle - half, 1, 1}, 230, 238, 255);
        fill((struct rect){x - 1, middle + half - 1, 1, 1}, 230, 238, 255);
    }
}

/*
 * The volume panel above (or beside) the speaker icon: the volume, a
 * slider that a click or drag sets, and MUTE / UNMUTE. Volume keys and
 * the wheel over the icon or panel change it too.
 */
#define VOLUME_SLIDER_HEIGHT 18

static struct rect volume_panel_rect(void) {
    struct rect icon = speaker_icon_rect();
    int64_t width = 18 * CHAR_WIDTH + 26;
    int64_t height = 2 * CHAR_HEIGHT + VOLUME_SLIDER_HEIGHT + 46;
    return taskbar_popup_rect(icon.x + icon.width - width, icon.y, width,
                              height);
}

static struct rect volume_slider_rect(void) {
    struct rect panel = volume_panel_rect();
    return (struct rect){panel.x + 14, panel.y + 16 + CHAR_HEIGHT,
                         panel.width - 28, VOLUME_SLIDER_HEIGHT};
}

static struct rect volume_mute_rect(void) {
    struct rect panel = volume_panel_rect();
    struct rect slider = volume_slider_rect();
    return (struct rect){panel.x + 12, slider.y + slider.height + 8,
                         panel.width - 24, CHAR_HEIGHT + 10};
}

/* Sets the volume from a pointer x over the slider; true if it changed.
   Not saved yet: letting go of the slider saves it (DRAG_VOLUME). */
static bool volume_slider_set(int32_t x) {
    struct rect slider = volume_slider_rect();
    int64_t offset = x - slider.x;
    offset = offset < 0 ? 0 : offset > slider.width ? slider.width : offset;
    uint32_t volume = (uint32_t)((offset * 100 + slider.width / 2)
                                 / slider.width);
    if (volume == sound_volume() && !sound_muted()) {
        return false;
    }
    sound_set_muted(false);
    sound_set_volume_unsaved(volume);
    return true;
}

static void draw_volume_panel(void) {
    if (!volume_panel_open) {
        return;
    }
    struct rect panel = volume_panel_rect();
    fill(panel, 110, 160, 255);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 26, 34, 54);
    char line[24];
    volume_text(line, sizeof(line));
    draw_text_clipped(panel.x + 12, panel.y + 10, panel.width - 24, line,
                      230, 238, 255);
    struct rect slider = volume_slider_rect();
    struct rect track = {slider.x, slider.y + slider.height / 2 - 3,
                         slider.width, 6};
    fill(track, 60, 70, 95);
    int64_t filled = slider.width * (int64_t)sound_volume() / 100;
    bool muted = sound_muted();
    fill((struct rect){track.x, track.y, filled, track.height},
         muted ? 100 : 110, muted ? 110 : 160, muted ? 130 : 255);
    fill((struct rect){slider.x + filled - 4, slider.y, 8, slider.height},
         muted ? 150 : 230, muted ? 160 : 238, muted ? 180 : 255);
    draw_button(volume_mute_rect(), muted ? "UNMUTE" : "MUTE", muted);
}

/* A press inside the open panel. */
static void volume_panel_press(int32_t x, int32_t y, bool *drag_slider) {
    *drag_slider = false;
    struct rect slider = volume_slider_rect();
    if (rect_contains((struct rect){slider.x - 8, slider.y,
                                    slider.width + 16, slider.height},
                      x, y)) {
        (void)volume_slider_set(x);
        *drag_slider = true;
    } else if (rect_contains(volume_mute_rect(), x, y)) {
        sound_set_muted(!sound_muted());
        if (!sound_muted()) {
            system_sound_play(SYSTEM_SOUND_VOLUME);
        }
    }
}

/* The wheel over the speaker icon or the open panel: one step a notch. */
static bool volume_wheel(int32_t x, int32_t y, int32_t notches) {
    if (!taskbar_shown() || !speaker_icon_visible()
        || !(rect_contains(speaker_icon_rect(), x, y)
             || (volume_panel_open
                 && rect_contains(volume_panel_rect(), x, y)))) {
        return false;
    }
    int32_t steps = notches < 0 ? -notches : notches;
    for (int32_t i = 0; i < steps && i < 20; i++) {
        volume_step(notches > 0 ? 1 : -1);
    }
    if (!volume_panel_open) {
        volume_popup_until = timer_ticks() + VOLUME_POPUP_TICKS;
    }
    return true;
}

/* ---------------------------------------------------------------- toasts */

/*
 * New notifications (notify.c) show as toasts by the clock for 5 s, at
 * most TOAST_MAX at a time, newest nearest the taskbar. Clicking one marks
 * it read and hides it; its close box dismisses the notification. While
 * DO NOT DISTURB is on they skip the toast and sound and stay unread.
 */
#define TOAST_MAX 3u
#define TOAST_TICKS 500u
#define TOAST_COLUMNS 44
#define TOAST_GAP 6
struct toast {
    uint32_t id;
    uint64_t until;
};
static struct toast toasts[TOAST_MAX];
static size_t toast_count;

static void toast_remove(size_t index) {
    for (size_t i = index; i + 1 < toast_count; i++) {
        toasts[i] = toasts[i + 1];
    }
    toast_count--;
}

static void toasts_reset(void) {
    toast_count = 0;
}

/* The front window is a program's that set DESKTOP_APP_QUIET
   (defined with the program windows). */
static bool front_window_quiet(void);

/* Log out: no panel, no toasts. */
static void notifications_session_end(void) {
    toast_count = 0;
    center_open = false;
}

/* True when the toasts changed. */
static bool toasts_poll(void) {
    bool changed = false;
    uint64_t now = timer_ticks();
    for (size_t i = toast_count; i-- > 0;) {
        if (now >= toasts[i].until || !notify_find(toasts[i].id, NULL)) {
            toast_remove(i);
            changed = true;
        }
    }
    static uint32_t seen_generation;
    if (notify_generation() != seen_generation) {
        seen_generation = notify_generation();
        changed = true;
    }
    /* New ones wait while a prompt or the login screen is up. */
    if (login_active || protected_active) {
        return changed;
    }
    bool quiet = appearance_do_not_disturb() || front_window_quiet();
    if (center_open) {
        struct notification fresh;
        bool any = false;
        while (notify_take_toast(&fresh)) {
            any = true;
        }
        if (any && !quiet) {
            system_sound_play(SYSTEM_SOUND_NOTIFICATION);
        }
        return changed;
    }
    bool chimed = false;
    struct notification entry;
    while (toast_count < TOAST_MAX && notify_take_toast(&entry)) {
        if (quiet) {
            continue;
        }
        toasts[toast_count++] = (struct toast){entry.id, now + TOAST_TICKS};
        if (!chimed) {
            system_sound_play(SYSTEM_SOUND_NOTIFICATION);
            chimed = true;
        }
        changed = true;
    }
    return changed;
}

static int64_t toast_height(void) {
    return 4 * CHAR_HEIGHT + 34;
}

/* Toast index (0 = oldest); the newest sits by the clock. */
static struct rect toast_rect(size_t index) {
    struct rect clock = clock_rect();
    int64_t width = TOAST_COLUMNS * CHAR_WIDTH + 24;
    if (width > screen_width() - 8) {
        width = screen_width() - 8;
    }
    int64_t height = toast_height();
    struct rect first = taskbar_popup_rect(clock.x + clock.width - width,
                                           clock.y, width, height);
    if (volume_popup_until != 0) {
        /* Above (or below) the volume popup. */
        struct rect volume = volume_popup_rect();
        first.y += first.y > screen_height() / 2
                 ? -(volume.height + TOAST_GAP) : volume.height + TOAST_GAP;
    }
    int64_t step = (int64_t)(toast_count - 1 - index) * (height + TOAST_GAP);
    first.y += first.y > screen_height() / 2 ? -step : step;
    return first;
}

static struct rect toast_close_rect(struct rect toast) {
    return (struct rect){toast.x + toast.width - CHAR_WIDTH - 16, toast.y + 4,
                         CHAR_WIDTH + 12, CHAR_HEIGHT + 8};
}

/* Splits text at a space so each line fits columns; returns the length
   of the first line and sets *next to where the rest starts. */
static size_t wrap_line(const char *text, size_t columns, size_t *next) {
    size_t length = text_length(text);
    if (length <= columns) {
        *next = length;
        return length;
    }
    size_t cut = columns;
    while (cut > 0 && text[cut] != ' ') {
        cut--;
    }
    if (cut == 0) {
        cut = columns;
    }
    *next = cut;
    while (text[*next] == ' ') {
        (*next)++;
    }
    return cut;
}

static void draw_notification_text(struct rect area,
                                   const struct notification *entry) {
    char header[NOTIFY_SOURCE_MAX + 16];
    size_t length = append_text(header, sizeof(header), 0, entry->source);
    if (entry->has_time) {
        length = append_text(header, sizeof(header), length, "  ");
        length = append_hour(header, sizeof(header), length,
                             entry->time.hour);
        length = append_text(header, sizeof(header), length, ":");
        length = append_two_digits(header, sizeof(header), length,
                                   entry->time.minute);
    }
    int64_t x = area.x + 12;
    int64_t width = area.width - 24 - CHAR_WIDTH - 12;
    draw_text_clipped(x, area.y + 8, width, header, 140, 160, 200);
    draw_text_clipped(x, area.y + 14 + CHAR_HEIGHT, area.width - 24,
                      entry->title, 240, 244, 255);
    size_t columns = (size_t)((area.width - 24) / CHAR_WIDTH);
    const char *rest = entry->body;
    for (int line = 0; line < 2 && *rest != '\0'; line++) {
        size_t next;
        size_t cut = wrap_line(rest, columns, &next);
        char text[NOTIFY_BODY_MAX];
        size_t copy = cut < sizeof(text) - 1 ? cut : sizeof(text) - 1;
        for (size_t i = 0; i < copy; i++) {
            text[i] = rest[i];
        }
        text[copy] = '\0';
        if (line == 1 && rest[next] != '\0' && copy >= 3) {
            text[copy - 3] = text[copy - 2] = text[copy - 1] = '.';
        }
        draw_text_clipped(x, area.y + 20 + (2 + line) * CHAR_HEIGHT,
                          area.width - 24, text, 200, 210, 230);
        rest += next;
    }
}

static void draw_toasts(void) {
    for (size_t i = 0; i < toast_count; i++) {
        struct notification entry;
        if (!notify_find(toasts[i].id, &entry)) {
            continue;
        }
        struct rect toast = toast_rect(i);
        fill(toast, 110, 160, 255);
        fill((struct rect){toast.x + 2, toast.y + 2, toast.width - 4,
                           toast.height - 4}, 26, 34, 54);
        draw_notification_text(toast, &entry);
        struct rect close = toast_close_rect(toast);
        draw_text_clipped(close.x + 6, close.y + 4, CHAR_WIDTH, "X",
                          200, 210, 230);
    }
}

/* A click on a toast; true when it was on one. */
static bool toasts_press(int32_t x, int32_t y) {
    for (size_t i = toast_count; i-- > 0;) {
        struct rect toast = toast_rect(i);
        if (!rect_contains(toast, x, y)) {
            continue;
        }
        uint32_t id = toasts[i].id;
        struct notification entry;
        if (rect_contains(toast_close_rect(toast), x, y)) {
            (void)notify_dismiss(id);
            toast_remove(i);
        } else if (notify_find(id, &entry)
                   && text_equals(entry.source, text_length(entry.source),
                                  "OPOS UPDATES")) {
            /* "OPOS X IS AVAILABLE": go where it can be installed. */
            notify_mark_read(id);
            toast_remove(i);
            settings_open_updates();
        } else {
            center_show(true);
        }
        return true;
    }
    return false;
}

/* --------------------------------------------------- notification center */

/*
 * A panel by the clock listing the session's notifications, newest first.
 * The bell on the taskbar, a click on a toast, or Super+N opens it.
 * Notifications count as read once the panel closes. Up/Down pick one,
 * Delete dismisses it, Escape closes; the mouse uses the X boxes, CLEAR ALL
 * and the DO NOT DISTURB button.
 */
#define CENTER_GAP 4
static size_t center_scroll;
static size_t center_selected;

static int64_t center_header_height(void) {
    return CHAR_HEIGHT + 22;
}

static size_t center_fit_rows(void) {
    int64_t room = screen_height() - TASKBAR_HEIGHT - 40
                 - center_header_height();
    int64_t rows = room / (toast_height() + CENTER_GAP);
    return rows < 1 ? 1 : (size_t)rows;
}

static size_t center_rows(void) {
    size_t count = notify_count();
    size_t fit = center_fit_rows();
    return count == 0 ? 1 : count < fit ? count : fit;
}

static struct rect center_rect(void) {
    struct rect clock = clock_rect();
    int64_t width = TOAST_COLUMNS * CHAR_WIDTH + 24;
    if (width > screen_width() - 8) {
        width = screen_width() - 8;
    }
    int64_t height = center_header_height()
                   + (int64_t)center_rows() * (toast_height() + CENTER_GAP)
                   + 8;
    return taskbar_popup_rect(clock.x + clock.width - width, clock.y, width,
                              height);
}

static struct rect center_entry_rect(struct rect panel, size_t row) {
    return (struct rect){panel.x + 6,
                         panel.y + center_header_height()
                             + (int64_t)row * (toast_height() + CENTER_GAP),
                         panel.width - 12, toast_height()};
}

static struct rect center_clear_rect(struct rect panel) {
    int64_t width = 9 * CHAR_WIDTH + 24;
    return (struct rect){panel.x + panel.width - width - 8, panel.y + 7,
                         width, CHAR_HEIGHT + 8};
}

static struct rect center_dnd_rect(struct rect panel) {
    struct rect clear = center_clear_rect(panel);
    int64_t width = 7 * CHAR_WIDTH + 24;
    return (struct rect){clear.x - width - 8, clear.y, width, clear.height};
}

static void center_clamp(void) {
    size_t count = notify_count();
    size_t rows = center_fit_rows();
    if (count == 0) {
        center_selected = 0;
        center_scroll = 0;
        return;
    }
    if (center_selected >= count) {
        center_selected = count - 1;
    }
    if (center_scroll + rows > count) {
        center_scroll = count > rows ? count - rows : 0;
    }
    if (center_selected < center_scroll) {
        center_scroll = center_selected;
    } else if (center_selected >= center_scroll + rows) {
        center_scroll = center_selected + 1 - rows;
    }
}

static void center_show(bool open) {
    if (open == center_open) {
        return;
    }
    if (!open) {
        notify_mark_all_read();
    } else {
        start_menu_open = false;
        taskbar_menu_open = false;
        net_popup_open = false;
        volume_panel_open = false;
        toasts_reset();
        center_selected = 0;
        center_scroll = 0;
    }
    center_open = open;
}

static void draw_center(void) {
    if (!center_open) {
        return;
    }
    center_clamp();
    struct rect panel = center_rect();
    fill(panel, 110, 160, 255);
    fill((struct rect){panel.x + 2, panel.y + 2, panel.width - 4,
                       panel.height - 4}, 20, 26, 40);
    char title[32];
    size_t length = append_text(title, sizeof(title), 0, "NOTIFICATIONS");
    if (notify_count() != 0) {
        length = append_text(title, sizeof(title), length, " (");
        length = append_decimal(title, sizeof(title), length, notify_count());
        append_text(title, sizeof(title), length, ")");
    }
    struct rect dnd = center_dnd_rect(panel);
    draw_text_clipped(panel.x + 12, panel.y + 11, dnd.x - panel.x - 20,
                      title, 230, 238, 255);
    draw_button(dnd, appearance_do_not_disturb() ? "DND ON" : "DND OFF",
                appearance_do_not_disturb());
    draw_button(center_clear_rect(panel), "CLEAR ALL", false);
    if (notify_count() == 0) {
        struct rect entry = center_entry_rect(panel, 0);
        draw_text_clipped(entry.x + 6,
                          entry.y + (entry.height - CHAR_HEIGHT) / 2,
                          entry.width - 12, "NO NOTIFICATIONS", 140, 160, 200);
        return;
    }
    size_t rows = center_rows();
    for (size_t row = 0; row < rows; row++) {
        struct notification item;
        if (!notify_at(center_scroll + row, &item)) {
            break;
        }
        struct rect entry = center_entry_rect(panel, row);
        bool selected = center_scroll + row == center_selected;
        /* The selected entry gets a thicker, brighter border. */
        int64_t border = selected ? 2 : 1;
        if (selected) {
            fill(entry, 110, 160, 255);
        } else {
            fill(entry, 60, 70, 95);
        }
        fill((struct rect){entry.x + border, entry.y + border,
                           entry.width - 2 * border,
                           entry.height - 2 * border}, 26, 34, 54);
        if (!item.read) {
            fill((struct rect){entry.x + border, entry.y + border, 4,
                               entry.height - 2 * border}, 255, 200, 90);
        }
        draw_notification_text(entry, &item);
        struct rect close = toast_close_rect(entry);
        draw_text_clipped(close.x + 6, close.y + 4, CHAR_WIDTH, "X",
                          200, 210, 230);
    }
    if (notify_count() > rows) {
        char more[24];
        size_t used = append_decimal(more, sizeof(more), 0,
                                     center_scroll + 1);
        used = append_text(more, sizeof(more), used, "-");
        used = append_decimal(more, sizeof(more), used,
                              center_scroll + rows);
        used = append_text(more, sizeof(more), used, " OF ");
        append_decimal(more, sizeof(more), used, notify_count());
        struct rect title_area = {panel.x + 12, panel.y + 11,
                                  dnd.x - panel.x - 20, CHAR_HEIGHT};
        int64_t title_width = (int64_t)text_length(title) * CHAR_WIDTH;
        draw_text_clipped(title_area.x + title_width + CHAR_WIDTH,
                          title_area.y,
                          title_area.width - title_width - CHAR_WIDTH, more,
                          140, 160, 200);
    }
}

/* Keys while the panel is open; it takes every key. */
static void center_key(char character) {
    size_t count = notify_count();
    if (character == KEY_ESCAPE) {
        center_show(false);
    } else if (character == KEY_UP && center_selected > 0) {
        center_selected--;
    } else if (character == KEY_DOWN && center_selected + 1 < count) {
        center_selected++;
    } else if (character == KEY_DELETE && count != 0) {
        struct notification item;
        if (notify_at(center_selected, &item)) {
            (void)notify_dismiss(item.id);
        }
    }
    center_clamp();
}

/* A click while the panel is open; false when it was outside (the panel
   then closes and the click goes on). */
static bool center_press(int32_t x, int32_t y) {
    struct rect panel = center_rect();
    if (!rect_contains(panel, x, y)) {
        center_show(false);
        return false;
    }
    if (rect_contains(center_clear_rect(panel), x, y)) {
        notify_clear();
        center_clamp();
        return true;
    }
    if (rect_contains(center_dnd_rect(panel), x, y)) {
        appearance_set_do_not_disturb(!appearance_do_not_disturb());
        return true;
    }
    size_t rows = center_rows();
    for (size_t row = 0; row < rows && row < notify_count(); row++) {
        struct rect entry = center_entry_rect(panel, row);
        if (!rect_contains(entry, x, y)) {
            continue;
        }
        center_selected = center_scroll + row;
        if (rect_contains(toast_close_rect(entry), x, y)) {
            struct notification item;
            if (notify_at(center_selected, &item)) {
                (void)notify_dismiss(item.id);
            }
        }
        break;
    }
    center_clamp();
    return true;
}

static bool center_wheel(int32_t x, int32_t y, int32_t notches) {
    if (!center_open || !rect_contains(center_rect(), x, y)) {
        return false;
    }
    size_t count = notify_count();
    if (notches > 0) {
        center_scroll = center_scroll > (size_t)notches
                      ? center_scroll - (size_t)notches : 0;
    } else {
        center_scroll += (size_t)-notches;
    }
    size_t rows = center_fit_rows();
    if (count <= rows) {
        center_scroll = 0;
    } else if (center_scroll > count - rows) {
        center_scroll = count - rows;
    }
    if (center_selected < center_scroll) {
        center_selected = center_scroll;
    } else if (center_selected >= center_scroll + rows) {
        center_selected = center_scroll + rows - 1;
    }
    return true;
}

static void draw_taskbar_menu(void) {
    if (!taskbar_menu_open) {
        return;
    }
    struct rect menu = taskbar_menu_rect();
    fill(menu, 110, 160, 255);
    fill((struct rect){menu.x + 2, menu.y + 2, menu.width - 4,
                       menu.height - 4}, 26, 34, 54);
    for (size_t i = 0; i < TASKBAR_MENU_COUNT; i++) {
        struct rect item = taskbar_menu_item_rect(i);
        if (i == TASKBAR_MENU_BOTTOM || i == TASKBAR_MENU_TASKS) {
            fill((struct rect){item.x, item.y, item.width, 1}, 58, 66, 88);
        }
        if (i == taskbar_menu_selection) {
            fill((struct rect){item.x, item.y + 2, item.width, item.height - 3},
                 70, 100, 160);
        }
        char label[32] = "";
        taskbar_menu_label(i, label, sizeof(label));
        draw_text_clipped(item.x + 10, item.y + 7, item.width - 20, label,
                          230, 238, 255);
    }
}

/* The categories of store/catalog.txt (tools/mkindex.py), used by the
   OPOS Store window and Start > PROGRAMS. */
#define STORE_CATEGORIES 8
static const char *const store_category_ids[STORE_CATEGORIES] = {
    "games", "internet", "office", "graphics", "sound-video",
    "programming", "system", "accessories",
};
static const char *const store_category_names[STORE_CATEGORIES] = {
    "GAMES", "INTERNET", "OFFICE", "GRAPHICS", "SOUND AND VIDEO",
    "PROGRAMMING", "SYSTEM TOOLS", "ACCESSORIES",
};

/* The index of a category id, or STORE_CATEGORIES for none or an unknown
   one ("other"). */
static size_t store_category_index(const char *id, size_t length) {
    for (size_t i = 0; i < STORE_CATEGORIES; i++) {
        if (text_equals(id, length, store_category_ids[i])) {
            return i;
        }
    }
    return STORE_CATEGORIES;
}

/*
 * Start > PROGRAMS: built-in /bin and installed /disk/Programs files in a
 * submenu beside Start, then the start entries of installed packages
 * (package.h): the account's own and everyone's. Built-in names take
 * precedence over disk names and package labels, so a package cannot pass
 * for a built-in. Terminal-only tools stay in /bin but are omitted from the
 * menu, including disk files with those names. The list is read each time
 * it opens.
 *
 * The submenu lists the categories that have programs, in the Store's
 * category order with OTHER last. Each category opens a further submenu
 * (the "group" menu) with its programs sorted by name; when that list is
 * taller than the screen it scrolls. Built-in programs have fixed
 * categories. Packages take theirs from PROGRAMS_CATEGORY_FILE, which is
 * written from the signed index when the OPOS Store window lists the Store
 * (store_save_categories) and after each install from the Store
 * (package_install), so it holds only Store packages; loose disk files and
 * sideloaded packages are OTHER.
 */
#define PROGRAMS_MAX 128
#define PROGRAMS_NAME_CAPACITY 32
#define PROGRAMS_DIRECTORY "/bin"
#define PROGRAMS_DISK_DIRECTORY "/disk/Programs"
#define PROGRAMS_CATEGORY_FILE PACKAGE_CATEGORY_FILE
#define PROGRAMS_CATEGORY_FILE_MAX PACKAGE_CATEGORY_FILE_MAX
#define PROGRAMS_WIDTH (20 * CHAR_WIDTH + 24)
#define PROGRAMS_GROUPS (STORE_CATEGORIES + 1) /* the categories and OTHER */
#define PROGRAMS_WHEEL_ROWS 3

static char programs_names[PROGRAMS_MAX][PROGRAMS_NAME_CAPACITY];
static char programs_paths[PROGRAMS_MAX][256];
static uint8_t programs_categories[PROGRAMS_MAX]; /* store_category_index */
static struct package_start_entry programs_packages[PROGRAMS_MAX];
static char programs_category_text[PROGRAMS_CATEGORY_FILE_MAX];
static size_t programs_category_length;
static size_t programs_count;
/* The categories that have programs, in menu order: each one's category
   index, first program and number of programs (programs_group). */
static uint8_t programs_group_category[PROGRAMS_GROUPS];
static size_t programs_group_first[PROGRAMS_GROUPS];
static size_t programs_group_size[PROGRAMS_GROUPS];
static size_t programs_group_count;
static bool programs_focus;  /* the keyboard is in the submenus */
static size_t programs_selection; /* a category row */
/* The open category submenu; it is shown only while programs_open. */
static bool group_open;
static bool group_focus;     /* the keyboard is in the category submenu */
static size_t group_shown;   /* the category row it lists */
static size_t group_selection; /* a program, counted within the category */
static size_t group_scroll;  /* the first program row shown */
static int32_t menu_hover_x = -1;
static int32_t menu_hover_y = -1;
/* Leaving PROGRAMS closes the submenu only after a short delay, so the
   pointer can cross other items on its way there; 0: no close pending. */
#define PROGRAMS_CLOSE_TICKS 40
static uint64_t programs_close_at;
/* Resting on another category row switches the category submenu after
   the same delay, so the pointer can cross rows on its way into the open
   one; 0: no switch pending. */
static uint64_t group_switch_at;

static char ascii_upper(char character) {
    return character >= 'a' && character <= 'z' ? (char)(character - 32)
                                                : character;
}

static bool programs_name_equal(const char *a, const char *b) {
    size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (ascii_upper(a[i]) != ascii_upper(b[i])) {
            return false;
        }
        i++;
    }
    return a[i] == b[i];
}

static bool programs_terminal_only(const char *name) {
    return programs_name_equal(name, "fetch")
        || programs_name_equal(name, "update")
        || programs_name_equal(name, "pkg");
}

/* Built-in test programs that Start > Programs leaves out; the Terminal
   still runs them. */
static bool programs_test_only(const char *name) {
    return programs_name_equal(name, "play")
        || programs_name_equal(name, "notify");
}

/* The categories of the built-in programs in /bin. */
static const struct {
    const char *name;
    const char *category;
} programs_builtin_categories[] = {
    {"browser", "internet"},
    {"notepad", "accessories"},
};

static size_t programs_builtin_category(const char *name) {
    for (size_t i = 0; i < sizeof(programs_builtin_categories)
                               / sizeof(programs_builtin_categories[0]);
         i++) {
        if (programs_name_equal(name, programs_builtin_categories[i].name)) {
            const char *id = programs_builtin_categories[i].category;
            return store_category_index(id, text_length(id));
        }
    }
    return STORE_CATEGORIES;
}

/* The category of package id in PROGRAMS_CATEGORY_FILE, read by
   programs_load: lines of "ID CATEGORY". */
static size_t programs_package_category(const char *id) {
    size_t line = 0;
    while (line < programs_category_length) {
        size_t end = line;
        while (end < programs_category_length
               && programs_category_text[end] != '\n') {
            end++;
        }
        size_t space = line;
        while (space < end && programs_category_text[space] != ' ') {
            space++;
        }
        if (space < end
            && text_equals(programs_category_text + line, space - line, id)) {
            return store_category_index(programs_category_text + space + 1,
                                        end - space - 1);
        }
        line = end + 1;
    }
    return STORE_CATEGORIES;
}

/* Adds name (length bytes) with its path and category, sorted by category
   and then name, unless a program of that name is listed already. */
static void programs_add(const char *name, size_t name_length,
                         const char *path, size_t category) {
    if (programs_count == PROGRAMS_MAX
        || name_length >= PROGRAMS_NAME_CAPACITY) {
        return;
    }
    char copy[PROGRAMS_NAME_CAPACITY];
    for (size_t j = 0; j < name_length; j++) {
        copy[j] = name[j];
    }
    copy[name_length] = '\0';
    for (size_t j = 0; j < programs_count; j++) {
        if (programs_name_equal(copy, programs_names[j])) {
            return;
        }
    }
    /* Sorted by category, then by name with case ignored. */
    size_t at = programs_count++;
    while (at > 0) {
        const char *other = programs_names[at - 1];
        size_t other_category = programs_categories[at - 1];
        if (category != other_category) {
            if (category > other_category) {
                break;
            }
        } else {
            size_t j = 0;
            while (j < name_length && other[j] != '\0'
                   && ascii_upper(name[j]) == ascii_upper(other[j])) {
                j++;
            }
            char mine = j < name_length ? ascii_upper(name[j]) : 0;
            if (mine >= ascii_upper(other[j])) {
                break;
            }
        }
        text_copy(programs_names[at], PROGRAMS_NAME_CAPACITY, other);
        text_copy(programs_paths[at], sizeof(programs_paths[at]),
                  programs_paths[at - 1]);
        programs_categories[at] = (uint8_t)other_category;
        at--;
    }
    text_copy(programs_names[at], PROGRAMS_NAME_CAPACITY, copy);
    text_copy(programs_paths[at], sizeof(programs_paths[at]), path);
    programs_categories[at] = (uint8_t)category;
}

/* Splits the sorted programs into one group per category. */
static void programs_group(void) {
    programs_group_count = 0;
    for (size_t i = 0; i < programs_count; i++) {
        if (i == 0 || programs_categories[i] != programs_categories[i - 1]) {
            size_t group = programs_group_count++;
            programs_group_category[group] = programs_categories[i];
            programs_group_first[group] = i;
            programs_group_size[group] = 0;
        }
        programs_group_size[programs_group_count - 1]++;
    }
}

static const char *programs_group_name(size_t group) {
    size_t category = programs_group_category[group];
    return category < STORE_CATEGORIES ? store_category_names[category]
                                       : "OTHER";
}

static void programs_load_directory(const char *directory, bool disk) {
    size_t directory_length = text_length(directory);
    size_t count;
    if (!vfs_directory_count(directory, directory_length, &count)) {
        return;
    }
    for (size_t i = 0; i < count && programs_count < PROGRAMS_MAX; i++) {
        struct vfs_directory_entry entry;
        if (!vfs_directory_entry_at(directory, directory_length, i,
                                    &entry)) {
            break;
        }
        if (entry.type != VFS_NODE_FILE
            || entry.name_length >= PROGRAMS_NAME_CAPACITY
            || programs_terminal_only(entry.name)
            || (!disk && programs_test_only(entry.name))) {
            continue;
        }
        char path[64];
        size_t path_length = append_text(path, sizeof(path), 0, directory);
        path_length = append_text(path, sizeof(path), path_length, "/");
        path_length = append_text(path, sizeof(path), path_length,
                                  entry.name);
        if (disk) {
            uint8_t magic[4];
            size_t bytes = 0;
            if (!vfs_read_at(path, path_length, 0, magic,
                                sizeof(magic), &bytes)
                || bytes != sizeof(magic) || magic[0] != 0x7f
                || magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F') {
                continue;
            }
        }
        programs_add(entry.name, entry.name_length, path,
                     disk ? STORE_CATEGORIES
                          : programs_builtin_category(entry.name));
    }
}

static void programs_load(void) {
    static const char disk_directory[] = PROGRAMS_DISK_DIRECTORY;
    static const char category_file[] = PROGRAMS_CATEGORY_FILE;
    struct vfs_metadata metadata;
    programs_count = 0;
    programs_category_length = 0;
    if (!vfs_read_file(category_file, sizeof(category_file) - 1,
                       (uint8_t *)programs_category_text,
                       sizeof(programs_category_text),
                       &programs_category_length)
        || programs_category_length > sizeof(programs_category_text)) {
        programs_category_length = 0;
    }
    programs_load_directory(PROGRAMS_DIRECTORY, false);
    if (!vfs_stat(disk_directory, sizeof(disk_directory) - 1, &metadata)) {
        (void)vfs_create_directory(disk_directory,
                                   sizeof(disk_directory) - 1);
    }
    programs_load_directory(disk_directory, true);
    size_t account = accounts_current();
    size_t count = package_start_entries(
        account == ACCOUNT_NONE ? PERMISSION_NO_ACCOUNT : account,
        programs_packages, PROGRAMS_MAX);
    for (size_t i = 0; i < count; i++) {
        programs_add(programs_packages[i].label,
                     text_length(programs_packages[i].label),
                     programs_packages[i].path,
                     programs_package_category(programs_packages[i].id));
    }
    programs_group();
}

static void programs_show(bool focus) {
    if (!programs_open) {
        programs_load();
        programs_selection = 0;
        group_open = false;
        group_focus = false;
        group_switch_at = 0;
    }
    programs_open = true;
    programs_focus = focus;
    programs_close_at = 0;
}

/* Opens the submenu of category row group; focus gives it the keyboard. */
static void group_show(size_t group, bool focus) {
    if (group >= programs_group_count) {
        return;
    }
    if (!group_open || group_shown != group) {
        group_shown = group;
        group_selection = 0;
        group_scroll = 0;
    }
    group_open = true;
    group_focus = focus;
    group_switch_at = 0;
    programs_selection = group;
}

/* Runs the delayed close and category switch; true when either ran. */
static bool programs_close_check(void) {
    bool changed = false;
    if (group_switch_at != 0 && timer_ticks() >= group_switch_at) {
        group_switch_at = 0;
        if (programs_open) {
            group_show(programs_selection, false);
            changed = true;
        }
    }
    if (programs_close_at == 0 || timer_ticks() < programs_close_at) {
        return changed;
    }
    programs_close_at = 0;
    if (!programs_open || programs_focus) {
        return changed;
    }
    programs_open = false;
    return true;
}

static size_t menu_index_of(enum menu_action action) {
    for (size_t i = 0; i < menu_visible_count(); i++) {
        if (menu_action_at(i) == action) {
            return i;
        }
    }
    return 0;
}

static struct rect programs_rect(void) {
    struct rect menu = menu_rect();
    struct rect item = menu_item_rect(menu_index_of(MENU_PROGRAMS));
    size_t rows = programs_group_count == 0 ? 1 : programs_group_count;
    int64_t height = (int64_t)rows * MENU_ITEM_HEIGHT + 12;
    int64_t x = menu.x + menu.width - 2;
    if (x + PROGRAMS_WIDTH > screen_width()) {
        x = menu.x - PROGRAMS_WIDTH + 2; /* no room on the right */
    }
    int64_t y = item.y - 6;
    if (y + height > screen_height()) {
        y = screen_height() - height;
    }
    return (struct rect){x, y < 0 ? 0 : y, PROGRAMS_WIDTH, height};
}

static struct rect programs_item_rect(size_t index) {
    struct rect box = programs_rect();
    return (struct rect){box.x + 6,
                         box.y + 6 + (int64_t)index * MENU_ITEM_HEIGHT,
                         box.width - 12, MENU_ITEM_HEIGHT};
}

/* Program rows of the category submenu: all of them, or as many as fit
   on the screen, when it scrolls. */
static size_t group_rows(void) {
    int64_t fit = (screen_height() - 12) / MENU_ITEM_HEIGHT;
    size_t visible = fit < 1 ? 1 : (size_t)fit;
    size_t size = programs_group_size[group_shown];
    return size < visible ? size : visible;
}

static bool group_scrolls(void) {
    return programs_group_size[group_shown] > group_rows();
}

/* Beside the PROGRAMS submenu, on the side away from the Start menu,
   level with its category row. */
static struct rect group_rect(void) {
    struct rect parent = programs_rect();
    struct rect row = programs_item_rect(group_shown);
    int64_t height = (int64_t)group_rows() * MENU_ITEM_HEIGHT + 12;
    int64_t x = parent.x + parent.width - 2;
    if (parent.x < menu_rect().x || x + PROGRAMS_WIDTH > screen_width()) {
        x = parent.x - PROGRAMS_WIDTH + 2;
    }
    int64_t y = row.y - 6;
    if (y + height > screen_height()) {
        y = screen_height() - height;
    }
    return (struct rect){x, y < 0 ? 0 : y, PROGRAMS_WIDTH, height};
}

/* The row-th visible program row of the category submenu. */
static struct rect group_item_rect(size_t row) {
    struct rect box = group_rect();
    int64_t bar = group_scrolls() ? 8 : 0;
    return (struct rect){box.x + 6,
                         box.y + 6 + (int64_t)row * MENU_ITEM_HEIGHT,
                         box.width - 12 - bar, MENU_ITEM_HEIGHT};
}

/* Scrolls so the selected program is visible. */
static void group_follow_selection(void) {
    size_t rows = group_rows();
    if (group_selection < group_scroll) {
        group_scroll = group_selection;
    } else if (group_selection >= group_scroll + rows) {
        group_scroll = group_selection - rows + 1;
    }
}

/* The wheel over the category submenu scrolls it (positive notches
   scroll up); the selection stays on a visible row. */
static bool group_wheel(int32_t x, int32_t y, int32_t notches) {
    if (!programs_open || !group_open || !rect_contains(group_rect(), x, y)
        || !group_scrolls()) {
        return false;
    }
    size_t rows = group_rows();
    int64_t last = (int64_t)(programs_group_size[group_shown] - rows);
    int64_t next = (int64_t)group_scroll
                 - (int64_t)notches * PROGRAMS_WHEEL_ROWS;
    group_scroll = next < 0 ? 0 : next > last ? (size_t)last : (size_t)next;
    if (group_selection < group_scroll) {
        group_selection = group_scroll;
    } else if (group_selection >= group_scroll + rows) {
        group_selection = group_scroll + rows - 1;
    }
    return true;
}

static void programs_launch(size_t index) {
    if (index >= programs_count) {
        return;
    }
    start_menu_open = false;
    programs_open = false;
    files_run_program(programs_paths[index],
                      text_length(programs_paths[index]));
}

static void draw_programs_menu(void) {
    if (!programs_open) {
        return;
    }
    struct rect box = programs_rect();
    fill(box, 110, 160, 255);
    fill((struct rect){box.x + 2, box.y + 2, box.width - 4, box.height - 4},
         26, 34, 54);
    if (programs_group_count == 0) {
        struct rect item = programs_item_rect(0);
        draw_text_clipped(item.x + 10, item.y + 7, item.width - 20,
                          "(NO PROGRAMS)", 120, 130, 150);
        return;
    }
    for (size_t i = 0; i < programs_group_count; i++) {
        struct rect item = programs_item_rect(i);
        if (i == programs_selection) {
            fill((struct rect){item.x, item.y + 2, item.width, item.height - 3},
                 70, 100, 160);
        } else if (group_open && i == group_shown) {
            fill((struct rect){item.x, item.y + 2, item.width, item.height - 3},
                 48, 64, 100);
        }
        draw_text_clipped(item.x + 10, item.y + 7,
                          item.width - 30 - CHAR_WIDTH,
                          programs_group_name(i), 230, 238, 255);
        draw_text_clipped(item.x + item.width - 10 - CHAR_WIDTH, item.y + 7,
                          CHAR_WIDTH, ">", 230, 238, 255);
    }
    if (!group_open) {
        return;
    }
    box = group_rect();
    fill(box, 110, 160, 255);
    fill((struct rect){box.x + 2, box.y + 2, box.width - 4, box.height - 4},
         26, 34, 54);
    size_t first = programs_group_first[group_shown];
    size_t size = programs_group_size[group_shown];
    size_t rows = group_rows();
    for (size_t row = 0; row < rows && group_scroll + row < size; row++) {
        struct rect item = group_item_rect(row);
        size_t index = group_scroll + row;
        if (index == group_selection) {
            fill((struct rect){item.x, item.y + 2, item.width, item.height - 3},
                 70, 100, 160);
        }
        draw_text_clipped(item.x + 10, item.y + 7, item.width - 20,
                          programs_names[first + index], 230, 238, 255);
    }
    if (size > rows) {
        /* Scroll bar: the thumb's share and place match the rows shown. */
        int64_t track_y = box.y + 6;
        int64_t track_height = (int64_t)rows * MENU_ITEM_HEIGHT;
        int64_t thumb = track_height * (int64_t)rows / (int64_t)size;
        if (thumb < 16) {
            thumb = 16;
        }
        int64_t thumb_y = track_y + (track_height - thumb)
                        * (int64_t)group_scroll / (int64_t)(size - rows);
        int64_t bar_x = box.x + box.width - 11;
        fill((struct rect){bar_x, track_y, 4, track_height}, 40, 50, 74);
        fill((struct rect){bar_x, thumb_y, 4, thumb}, 110, 160, 255);
    }
}

/* Pointer moves while the Start menu is open: the item under it is
   chosen, and resting on PROGRAMS opens its submenu. */
static bool start_menu_hover(int32_t x, int32_t y) {
    if (!start_menu_open || (x == menu_hover_x && y == menu_hover_y)) {
        return false;
    }
    menu_hover_x = x;
    menu_hover_y = y;
    if (programs_open && group_open && rect_contains(group_rect(), x, y)) {
        programs_close_at = 0;
        group_switch_at = 0;
        programs_selection = group_shown;
        for (size_t row = 0; row < group_rows(); row++) {
            if (rect_contains(group_item_rect(row), x, y)) {
                group_selection = group_scroll + row;
            }
        }
        return true;
    }
    if (programs_open && rect_contains(programs_rect(), x, y)) {
        programs_close_at = 0;
        for (size_t i = 0; i < programs_group_count; i++) {
            if (!rect_contains(programs_item_rect(i), x, y)) {
                continue;
            }
            programs_selection = i;
            if (!group_open) {
                group_show(i, false);
            } else if (i == group_shown) {
                group_switch_at = 0;
            } else if (group_switch_at == 0) {
                group_switch_at = timer_ticks() + PROGRAMS_CLOSE_TICKS;
            }
        }
        return true;
    }
    for (size_t i = 0; i < menu_visible_count(); i++) {
        if (rect_contains(menu_item_rect(i), x, y)) {
            menu_selection = i;
            if (menu_action_at(i) == MENU_PROGRAMS) {
                programs_show(false);
            } else if (programs_open && programs_close_at == 0) {
                programs_close_at = timer_ticks() + PROGRAMS_CLOSE_TICKS;
            }
            return true;
        }
    }
    return false;
}

/* Keys for the submenu; false when it does not have the keyboard. */
static bool programs_key(char character) {
    if (!programs_open || !programs_focus) {
        return false;
    }
    if (group_open && group_focus) {
        size_t size = programs_group_size[group_shown];
        if (character == KEY_UP) {
            group_selection = (group_selection + size - 1) % size;
            group_follow_selection();
        } else if (character == KEY_DOWN) {
            group_selection = (group_selection + 1) % size;
            group_follow_selection();
        } else if (character == '\n' || character == KEY_RIGHT) {
            programs_launch(programs_group_first[group_shown]
                            + group_selection);
        } else if (character == KEY_LEFT || character == KEY_ESCAPE) {
            group_open = false;
            group_focus = false;
        }
        return true;
    }
    size_t count = programs_group_count == 0 ? 1 : programs_group_count;
    if (character == KEY_UP) {
        programs_selection = (programs_selection + count - 1) % count;
        group_open = false;
        group_switch_at = 0;
    } else if (character == KEY_DOWN) {
        programs_selection = (programs_selection + 1) % count;
        group_open = false;
        group_switch_at = 0;
    } else if (character == '\n' || character == KEY_RIGHT) {
        group_show(programs_selection, true);
    } else if (character == KEY_LEFT || character == KEY_ESCAPE) {
        programs_open = false;
        programs_focus = false;
    }
    return true;
}

static void draw_start_menu(void) {
    struct rect menu = menu_rect();
    fill(menu, 110, 160, 255);
    fill((struct rect){menu.x + 2, menu.y + 2, menu.width - 4,
                       menu.height - 4}, 26, 34, 54);
    size_t me = accounts_current();
    if (me != ACCOUNT_NONE) {
        draw_avatar(menu.x + 12, menu.y + 10, 40, me, 26, 34, 54);
        draw_text_clipped(menu.x + 62, menu.y + 10 + (40 - CHAR_HEIGHT) / 2,
                          menu.width - 74, accounts_name(me), 240, 245, 255);
        fill((struct rect){menu.x + 12, menu.y + MENU_HEADER_HEIGHT + 2,
                           menu.width - 24, 1}, 58, 66, 88);
    }
    for (size_t i = 0; i < menu_visible_count(); i++) {
        struct rect item = menu_item_rect(i);
        enum menu_action action = menu_action_at(i);
        if (action == MENU_SETTINGS || action == MENU_REBOOT) {
            fill((struct rect){item.x, item.y, item.width, 1}, 58, 66, 88);
        }
        if (i == menu_selection) {
            fill((struct rect){item.x, item.y + 2, item.width, item.height - 3},
                 70, 100, 160);
        }
        draw_text_clipped(item.x + 10, item.y + 7, item.width - 20,
                          menu_labels[action], 230, 238, 255);
        if (action == MENU_PROGRAMS) {
            draw_text_clipped(item.x + item.width - 10 - CHAR_WIDTH,
                              item.y + 7, CHAR_WIDTH, ">", 230, 238, 255);
        }
    }
    draw_programs_menu();
}

static void draw_wallpaper(void) {
    int64_t height = screen_height();
    const uint32_t *picture = appearance_wallpaper_pixels(
        (uint32_t)screen_width(), (uint32_t)screen_height());
    if (picture != NULL) {
        console_draw_pixels(0, 0, (uint64_t)screen_width(),
                            (uint64_t)screen_height(), picture,
                            (uint64_t)screen_width());
        return;
    }
    const int64_t band = 8;
    for (int64_t y = 0; y < height; y += band) {
        uint64_t shade = (uint64_t)(y * 64 / (height == 0 ? 1 : height));
        fill((struct rect){0, y, screen_width(), band},
             (uint8_t)(14 + shade / 4), (uint8_t)(20 + shade / 3),
             (uint8_t)(38 + shade / 2));
    }
    if (z_count == 0 && !login_active) {
        struct rect area = desktop_area();
        int64_t center_x = area.x + area.width / 2;
        int64_t center_y = area.y + area.height / 2;
        draw_text_clipped(center_x - 6 * CHAR_WIDTH, center_y - 20,
                          18 * CHAR_WIDTH, "OPOS DESKTOP", 151, 190, 235);
        draw_text_clipped(center_x - 13 * CHAR_WIDTH, center_y + 14,
                          32 * CHAR_WIDTH, "CLICK START TO OPEN AN APP",
                          110, 140, 180);
    }
}

/*
 * The status message: in a top or bottom taskbar after the window buttons
 * when it fits there, otherwise in a box at the edge of the desktop next
 * to the taskbar.
 */
static void draw_status(void) {
    if (status_text[0] != '\0' && timer_ticks() - status_tick > STATUS_TICKS) {
        status_text[0] = '\0';
    }
    if (status_text[0] == '\0') {
        return;
    }
    int64_t text_width = (int64_t)text_length(status_text) * CHAR_WIDTH;
    if (!taskbar_vertical() && taskbar_shown()) {
        size_t shown = 0;
        while (shown < bar_count && task_button_fits(task_button_rect(shown))) {
            shown++;
        }
        int64_t x = task_button_rect(shown).x;
        int64_t width = clock_rect().x - 10 - x;
        if (width >= text_width) {
            struct rect bar = taskbar_rect();
            draw_text_clipped(x, bar.y + (bar.height - CHAR_HEIGHT) / 2,
                              width, status_text, 240, 205, 120);
            return;
        }
    }
    struct rect area = desktop_area();
    int64_t width = text_width + 24 < area.width - 2 * GAP
                  ? text_width + 24 : area.width - 2 * GAP;
    int64_t height = CHAR_HEIGHT + 16;
    int64_t y = appearance_taskbar() == TASKBAR_TOP
              ? area.y + GAP : area.y + area.height - height - GAP;
    struct rect box = {area.x + (area.width - width) / 2, y, width, height};
    fill(box, 110, 160, 255);
    fill((struct rect){box.x + 1, box.y + 1, box.width - 2, box.height - 2},
         20, 26, 40);
    draw_text_clipped(box.x + 12, box.y + 8, box.width - 24, status_text,
                      240, 205, 120);
}

static void draw_scene(void) {
    bool buffered = console_frame_begin();
    if (recovery_active) {
        fill((struct rect){0, 0, screen_width(), screen_height()},
             18, 22, 34);
    } else {
        draw_wallpaper();
    }
    if (login_active) {
        /* No taskbar on the login screen; the background fills the whole
           screen. */
        draw_login();
        if (buffered) {
            console_frame_present();
        } else {
            console_cursor_refresh();
        }
        return;
    }
    for (size_t i = 0; i < z_count; i++) {
        draw_window(z_order[i]);
    }
    draw_files_menu();
    draw_files_drag();
    if (taskbar_shown()) {
        draw_taskbar();
    }
    draw_status();
    if (start_menu_open) {
        draw_start_menu();
    }
    draw_taskbar_menu();
    draw_net_popup();
    draw_volume_panel();
    draw_volume_popup();
    draw_center();
    draw_toasts();
    draw_protected_confirmation();
    if (buffered) {
        console_frame_present();
    } else {
        console_cursor_refresh();
    }
}

/* --------------------------------------------------------------- events */

enum desktop_result {
    DESKTOP_CONTINUE,
    DESKTOP_EXIT
};

/* Tiling is a personal setting, saved for the logged-in account. */
static void layout_toggle(void) {
    tiled_layout = !tiled_layout;
    settings_set(SETTING_FLOATING_LAYOUT, !tiled_layout);
}

static void layout_load(void) {
    tiled_layout = !settings_get(SETTING_FLOATING_LAYOUT);
}

/* The taskbar position is personal too (DESKTOP.CFG). Floating windows
   are pulled out from under the taskbar's new place. */
static void taskbar_move(enum taskbar_position position) {
    appearance_set_taskbar(position);
    windows_fit_screen();
}

static void taskbar_set_autohide(bool hide) {
    appearance_set_taskbar_autohide(hide);
    taskbar_pointer_reveal = false;
    windows_fit_screen();
}

static void settings_open_category(enum settings_category category) {
    window_open(WINDOW_SETTINGS);
    settings_home = false;
    settings_show_category(category);
    settings_in_sidebar = false;
}

static void settings_open_updates(void) {
    settings_open_category(CATEGORY_UPDATES);
}

/* Start > Settings and Super+I: a newly opened Settings starts at home. */
static void settings_open(void) {
    if (!windows[WINDOW_SETTINGS].open) {
        settings_home = true;
        settings_home_focus = 0;
        settings_home_scroll = 0;
        settings_search_ready();
        field_set(&settings_search, "");
    }
    window_open(WINDOW_SETTINGS);
}

static void taskbar_menu_activate(size_t item) {
    taskbar_menu_open = false;
    switch (item) {
    case TASKBAR_MENU_LAYOUT:
        layout_toggle();
        break;
    case TASKBAR_MENU_BOTTOM:
    case TASKBAR_MENU_TOP:
    case TASKBAR_MENU_LEFT:
    case TASKBAR_MENU_RIGHT:
        taskbar_move((enum taskbar_position)(item - TASKBAR_MENU_BOTTOM));
        break;
    case TASKBAR_MENU_AUTOHIDE:
        taskbar_set_autohide(!appearance_taskbar_autohide());
        break;
    case TASKBAR_MENU_TASKS:
        tasks_open();
        break;
    case TASKBAR_MENU_SETTINGS:
        settings_open_category(CATEGORY_DESKTOP);
        break;
    default:
        break;
    }
}

/* Up/Down/Home/End move, Enter picks, Esc closes. */
static void taskbar_menu_key(char character) {
    if (character == KEY_UP) {
        taskbar_menu_selection = (taskbar_menu_selection + TASKBAR_MENU_COUNT
                                  - 1) % TASKBAR_MENU_COUNT;
    } else if (character == KEY_DOWN) {
        taskbar_menu_selection = (taskbar_menu_selection + 1)
                               % TASKBAR_MENU_COUNT;
    } else if (character == KEY_HOME) {
        taskbar_menu_selection = 0;
    } else if (character == KEY_END) {
        taskbar_menu_selection = TASKBAR_MENU_COUNT - 1;
    } else if (character == '\n' || character == ' ') {
        taskbar_menu_activate(taskbar_menu_selection);
    } else if (character == KEY_ESCAPE) {
        taskbar_menu_open = false;
    }
}

/* Welcome opens only the first time each account (or the machine, without
   accounts) reaches the desktop. The Start menu does not list it. */
static void welcome_open_first_time(void) {
    if (!settings_get(SETTING_WELCOME_SEEN)) {
        window_open(WINDOW_WELCOME);
        settings_set(SETTING_WELCOME_SEEN, true);
    }
}

static enum desktop_result menu_activate(enum menu_action action) {
    start_menu_open = false;
    switch (action) {
    case MENU_TERMINAL:
        window_open(WINDOW_TERMINAL);
        break;
    case MENU_FILES:
        window_open(WINDOW_FILES);
        break;
    case MENU_TEXT_EDITOR:
        if (!notepad_launch(NULL, 0)) {
            editor_new();
        }
        break;
    case MENU_TASK_MANAGER:
        tasks_open();
        break;
    case MENU_SECURITY:
        security_open();
        break;
    case MENU_STORE:
        store_open();
        break;
    case MENU_SETTINGS:
        settings_open();
        break;
    case MENU_INSTALL:
        installer_open();
        break;
    case MENU_LOG_OUT:
        desktop_session_end();
        break;
    case MENU_REBOOT:
        /* Ctrl+Reboot boots into the shell once instead of the desktop. */
        if (keyboard_ctrl_held()) {
            settings_set(SETTING_BOOT_SHELL_ONCE, true);
        }
        desktop_power_off(true);
        break;
    case MENU_SHUTDOWN:
        if (!desktop_power_off(false)) {
            set_status("ACPI SHUTDOWN UNAVAILABLE");
        }
        break;
    default:
        break;
    }
    return DESKTOP_CONTINUE;
}

/* Returns true when the press may start dragging the selection. */
static bool files_click(struct rect area, int32_t x, int32_t y) {
    struct rect list = files_list_area(area);
    if (list.x != area.x && x < list.x) {
        size_t slot = 0;
        for (size_t i = 0; i < files_place_count; i++) {
            if (!files_place_visible(i)) {
                continue;
            }
            if (rect_contains(files_place_rect(area, slot++), x, y)) {
                const char *path = files_places[i].path;
                (void)files_visit(path, text_length(path));
                return false;
            }
        }
        return false;
    }
    for (size_t i = 0; i < FILES_NAV_BUTTONS; i++) {
        if (rect_contains(files_nav_rect(list, i), x, y)) {
            files_address_editing = false;
            if (i == 2) {
                files_go_up();
            } else {
                files_history_step(i == 1);
            }
            return false;
        }
    }
    if (rect_contains(files_address_rect(list), x, y)) {
        if (!files_address_editing) {
            files_address_start();
        }
        return false;
    }
    files_address_editing = false;
    files_clamp(list);
    size_t rows = files_row_count();
    size_t visible = files_visible_rows(list);
    for (size_t row = files_scroll; row < rows
         && row < files_scroll + visible; row++) {
        if (!rect_contains(files_line_rect(list, row - files_scroll), x, y)) {
            continue;
        }
        /* Ctrl+click adds or removes a row, Shift+click selects from the
           anchor to here. */
        if (keyboard_shift_held()) {
            files_mark_range(row);
            files_last_click_row = (size_t)-1;
            return false;
        }
        if (keyboard_ctrl_held()) {
            files_mark_toggle(row);
            files_last_click_row = (size_t)-1;
            return false;
        }
        uint64_t now = timer_ticks();
        bool double_click = row == files_last_click_row
            && now - files_last_click_tick <= FILES_DOUBLE_CLICK_TICKS;
        /* A plain click on a selected row keeps the selection, so it can
           be dragged; releasing without dragging narrows it to the row. */
        if (!files_row_selected(row)) {
            files_marks_clear();
        }
        files_selection = row;
        files_anchor = row;
        files_last_click_row = double_click ? (size_t)-1 : row;
        files_last_click_tick = now;
        size_t clicked;
        if (files_saving() && files_row_entry(row, &clicked)
            && !files_entries[clicked].directory) {
            files_save_name_set(files_entries[clicked].name);
        }
        if (double_click) {
            files_marks_clear();
            files_open_row(row);
            return false;
        }
        size_t index;
        return files_row_entry(row, &index);
    }
    return false;
}

static void files_key_navigate(char character) {
    size_t count = files_row_count();
    if (character == '\b' || character == KEY_LEFT) {
        files_go_up();
    } else if (count == 0) {
        return;
    } else if (character == KEY_UP || character == KEY_DOWN) {
        size_t row = character == KEY_UP
                   ? (files_selection + count - 1) % count
                   : (files_selection + 1) % count;
        if (keyboard_last_shift()) {
            /* Shift+arrows extend the selection and stop at the ends. */
            bool wrapped = character == KEY_UP ? files_selection == 0
                                               : row == 0;
            files_mark_range(wrapped ? files_selection : row);
        } else {
            files_marks_clear();
            files_selection = row;
            files_anchor = row;
        }
    } else if (character == '\n' || character == KEY_RIGHT) {
        files_marks_clear();
        files_open_row(files_selection < count ? files_selection : 0);
    }
}

/* Ctrl+A: every entry (not ".."). */
static void files_select_all(void) {
    if (files_in_drives()) {
        return;
    }
    files_marks_clear();
    for (size_t i = 0; i < files_count; i++) {
        files_marked[i] = true;
    }
    files_marked_count = files_count;
}

/* ------------------------------------------- Files: rename, delete, new */

enum files_action {
    FILES_ACTION_OPEN,
    FILES_ACTION_RENAME,
    FILES_ACTION_DELETE,
    FILES_ACTION_NEW_FOLDER,
    FILES_ACTION_NEW_FILE,
    FILES_ACTION_SET_BACKGROUND,
    FILES_ACTION_SET_PICTURE,
};
#define FILES_MENU_MAX 7

static const char *const files_action_labels[] = {
    "OPEN", "RENAME", "DELETE", "NEW FOLDER", "NEW FILE",
    "SET AS BACKGROUND", "SET AS ACCOUNT PICTURE",
};

#define FILES_MENU_WIDTH (23 * CHAR_WIDTH + 24)
#define FILES_DELETE_DEPTH 8

static bool files_location_read_only(void) {
    return files_in_drives()
        || vfs_path_read_only(files_path, files_path_length)
        || !permission_ui_allows(files_path, files_path_length,
                                 PERMISSION_WRITE);
}

/* Entry index of the selected row, or false for ".." / nothing. */
static bool files_selected_entry(size_t *index) {
    size_t row = files_selection;
    if (!files_at_root()) {
        if (row == 0) {
            return false;
        }
        row--;
    }
    if (row >= files_count) {
        return false;
    }
    *index = row;
    return true;
}

static void files_select_name(const char *name, size_t length) {
    for (size_t i = 0; i < files_count; i++) {
        const char *entry = files_entries[i].name;
        if (text_length(entry) != length) {
            continue;
        }
        /* Case-insensitive: FAT may store the name in upper case. */
        bool same = true;
        for (size_t j = 0; j < length; j++) {
            char a = entry[j];
            char b = name[j];
            if (a >= 'a' && a <= 'z') {
                a = (char)(a - 32);
            }
            if (b >= 'a' && b <= 'z') {
                b = (char)(b - 32);
            }
            same = same && a == b;
        }
        if (same) {
            files_selection = i + (files_at_root() ? 0 : 1);
            return;
        }
    }
}

static void files_start_prompt(enum files_prompt_kind kind) {
    files_menu_open = false;
    size_t index = 0;
    bool has_entry = files_selected_entry(&index);
    if (kind == FILES_PROMPT_DELETE && files_marked_count != 0) {
        has_entry = true; /* the marked entries go */
    }
    if ((kind == FILES_PROMPT_RENAME || kind == FILES_PROMPT_DELETE)
        && !has_entry) {
        set_status("SELECT A FILE OR FOLDER FIRST");
        return;
    }
    if (files_location_read_only()) {
        set_status("THIS LOCATION IS READ-ONLY - CHOOSE A WRITABLE FOLDER");
        return;
    }
    files_prompt_kind = kind;
    files_prompt_target = index;
    files_prompt_length = 0;
    files_prompt[0] = '\0';
    if (kind == FILES_PROMPT_RENAME) {
        files_prompt_length = append_text(files_prompt, sizeof(files_prompt),
                                          0, files_entries[index].name);
    }
}

/* Builds files_path + "/" + name into path; false if too long. */
static bool files_child_path(const char *name, size_t name_length,
                             char *path, size_t *length) {
    if (files_path_length + 1 + name_length >= FILES_PATH_CAPACITY) {
        return false;
    }
    size_t used = 0;
    for (size_t i = 0; i < files_path_length; i++) {
        path[used++] = files_path[i];
    }
    if (!files_at_root()) {
        path[used++] = '/';
    }
    for (size_t i = 0; i < name_length; i++) {
        path[used++] = name[i];
    }
    path[used] = '\0';
    *length = used;
    return true;
}

/* Deletes a file, or a folder with everything in it. path is modified
   temporarily and must have room for FILES_PATH_CAPACITY bytes. */
static bool files_delete_tree(char *path, size_t length, size_t depth) {
    struct vfs_metadata metadata;
    bool not_empty;
    if (!vfs_stat(path, length, &metadata)) {
        return false;
    }
    if (metadata.type != VFS_NODE_DIRECTORY) {
        return vfs_remove(path, length, false, &not_empty);
    }
    if (depth >= FILES_DELETE_DEPTH) {
        return false;
    }
    for (;;) {
        size_t count;
        if (!vfs_directory_count(path, length, &count)) {
            return false;
        }
        if (count == 0) {
            break;
        }
        struct vfs_directory_entry entry;
        if (!vfs_directory_entry_at(path, length, 0, &entry)
            || length + 1 + entry.name_length >= FILES_PATH_CAPACITY) {
            return false;
        }
        path[length] = '/';
        for (size_t i = 0; i < entry.name_length; i++) {
            path[length + 1 + i] = entry.name[i];
        }
        size_t child_length = length + 1 + entry.name_length;
        path[child_length] = '\0';
        bool removed = files_delete_tree(path, child_length, depth + 1);
        path[length] = '\0';
        if (!removed) {
            return false;
        }
    }
    return vfs_remove(path, length, true, &not_empty);
}

/* ---------------------------------------------- Files: move and copy */

/* Copies a file, or a folder with everything in it, to a path that does
   not exist yet. Both path buffers need FILES_PATH_CAPACITY bytes. */
static bool files_copy_tree(char *source, size_t source_length,
                            char *target, size_t target_length,
                            size_t depth) {
    static uint8_t buffer[32 * 1024];
    struct vfs_metadata metadata;
    if (!vfs_stat(source, source_length, &metadata)) {
        return false;
    }
    if (metadata.type != VFS_NODE_DIRECTORY) {
        if (!vfs_create_file(target, target_length, true)) {
            return false;
        }
        size_t offset = 0;
        while (offset < metadata.size) {
            size_t chunk = metadata.size - offset < sizeof(buffer)
                         ? metadata.size - offset : sizeof(buffer);
            size_t done = 0;
            if (!vfs_read_at(source, source_length, offset, buffer, chunk,
                             &done) || done == 0) {
                return false;
            }
            size_t written = 0;
            if (!vfs_write_at(target, target_length, offset, buffer, done,
                              &written) || written != done) {
                return false;
            }
            offset += done;
        }
        return true;
    }
    if (depth >= FILES_DELETE_DEPTH
        || !vfs_create_directory(target, target_length)) {
        return false;
    }
    size_t count;
    if (!vfs_directory_count(source, source_length, &count)) {
        return false;
    }
    bool copied = true;
    for (size_t i = 0; i < count; i++) {
        struct vfs_directory_entry entry;
        if (!vfs_directory_entry_at(source, source_length, i, &entry)) {
            return false;
        }
        if (source_length + 1 + entry.name_length >= FILES_PATH_CAPACITY
            || target_length + 1 + entry.name_length >= FILES_PATH_CAPACITY) {
            copied = false;
            continue;
        }
        source[source_length] = '/';
        target[target_length] = '/';
        for (size_t j = 0; j < entry.name_length; j++) {
            source[source_length + 1 + j] = entry.name[j];
            target[target_length + 1 + j] = entry.name[j];
        }
        size_t child_source = source_length + 1 + entry.name_length;
        size_t child_target = target_length + 1 + entry.name_length;
        source[child_source] = '\0';
        target[child_target] = '\0';
        copied = files_copy_tree(source, child_source, target, child_target,
                                 depth + 1) && copied;
        source[source_length] = '\0';
        target[target_length] = '\0';
    }
    return copied;
}

/* True when path is base or lies inside it. */
static bool files_path_within(const char *path, size_t length,
                              const char *base, size_t base_length) {
    if (length < base_length) {
        return false;
    }
    for (size_t i = 0; i < base_length; i++) {
        if (path[i] != base[i]) {
            return false;
        }
    }
    return length == base_length || path[base_length] == '/'
        || (base_length == 1 && base[0] == '/');
}

/* An editor showing a moved file (or a file inside a moved folder)
   follows it. */
static void files_editor_follow(const char *old_path, size_t old_length,
                                const char *new_path, size_t new_length) {
    if (editor_path_length == 0
        || !files_path_within(editor_path, editor_path_length, old_path,
                              old_length)) {
        return;
    }
    char moved[FILES_PATH_CAPACITY];
    size_t rest = editor_path_length - old_length;
    if (new_length + rest >= sizeof(moved)) {
        return;
    }
    for (size_t i = 0; i < new_length; i++) {
        moved[i] = new_path[i];
    }
    for (size_t i = 0; i < rest; i++) {
        moved[new_length + i] = editor_path[old_length + i];
    }
    moved[new_length + rest] = '\0';
    editor_set_path(moved, new_length + rest);
}

/*
 * Moves the selection into the folder target. Within one volume this is
 * a rename; across volumes the items are copied and then deleted. From a
 * read-only place (the system root, a CD) they are copied.
 */
static bool files_move_is_protected(const char *target, size_t target_length,
                                    const size_t *indices, size_t count,
                                    bool copy_only) {
    for (size_t i = 0; i < count; i++) {
        const struct files_entry *entry = &files_entries[indices[i]];
        size_t name_length = text_length(entry->name);
        char source[FILES_PATH_CAPACITY];
        size_t source_length;
        char destination[FILES_PATH_CAPACITY];
        if (!files_child_path(entry->name, name_length, source,
                              &source_length)
            || target_length + 1 + name_length >= sizeof(destination)) {
            continue;
        }
        size_t destination_length = append_text(destination,
                                                 sizeof(destination), 0,
                                                 target);
        if (destination_length != 1) {
            destination[destination_length++] = '/';
        }
        for (size_t j = 0; j < name_length; j++) {
            destination[destination_length++] = entry->name[j];
        }
        destination[destination_length] = '\0';
        if (permission_ui_requires_confirmation(
                destination, destination_length, PERMISSION_WRITE)
            || (!copy_only && permission_ui_requires_confirmation(
                source, source_length, PERMISSION_REMOVE))) {
            return true;
        }
    }
    return false;
}

static void files_move_selection(const char *target, size_t target_length) {
    static size_t indices[FILES_ENTRY_CAPACITY];
    size_t count = files_selected_entries(indices);
    if (count == 0) {
        return;
    }
    if (files_path_is(target, target_length)) {
        set_status("ALREADY IN THIS FOLDER");
        return;
    }
    if (vfs_path_read_only(target, target_length)) {
        set_status("THE TARGET FOLDER IS READ-ONLY");
        return;
    }
    if (!permission_ui_allows(target, target_length, PERMISSION_WRITE)) {
        set_status("ACCESS DENIED");
        return;
    }
    bool copy_only = vfs_path_read_only(files_path, files_path_length);
    if (files_move_is_protected(target, target_length, indices, count,
                                copy_only)
        && !protected_take(PROTECTED_ACTION_FILES_MOVE)) {
        protected_request(PROTECTED_ACTION_FILES_MOVE, target, target_length,
                          "MOVE ITEMS TO OR FROM PROTECTED SYSTEM FILES?");
        return;
    }
    set_status(copy_only ? "COPYING..." : "MOVING...");
    draw_scene();
    size_t done = 0;
    const char *failure = NULL;
    for (size_t i = 0; i < count; i++) {
        const struct files_entry *entry = &files_entries[indices[i]];
        size_t name_length = text_length(entry->name);
        char source[FILES_PATH_CAPACITY];
        size_t source_length;
        char destination[FILES_PATH_CAPACITY];
        if (!files_child_path(entry->name, name_length, source,
                              &source_length)
            || target_length + 1 + name_length >= FILES_PATH_CAPACITY) {
            failure = "PATH TOO LONG";
            continue;
        }
        size_t destination_length = append_text(destination,
                                                 sizeof(destination), 0,
                                                 target);
        if (destination_length != 1) {
            destination[destination_length++] = '/';
        }
        for (size_t j = 0; j < name_length; j++) {
            destination[destination_length++] = entry->name[j];
        }
        destination[destination_length] = '\0';
        if (files_path_within(target, target_length, source, source_length)) {
            failure = "A FOLDER CANNOT GO INTO ITSELF";
            continue;
        }
        struct vfs_metadata metadata;
        if (vfs_stat(destination, destination_length, &metadata)) {
            failure = "NAME ALREADY EXISTS THERE";
            continue;
        }
        if (!copy_only && !permission_ui_allows(source, source_length,
                                                PERMISSION_REMOVE)) {
            failure = "ACCESS DENIED";
            continue;
        }
        enum vfs_rename_result result = copy_only ? VFS_RENAME_CROSS_VOLUME
            : vfs_rename(source, source_length, destination,
                         destination_length);
        if (result == VFS_RENAME_CROSS_VOLUME) {
            if (!files_copy_tree(source, source_length, destination,
                                 destination_length, 0)) {
                /* Leave no half copy behind; the source is untouched. */
                (void)files_delete_tree(destination, destination_length, 0);
                failure = "COULD NOT COPY - DISK FULL?";
                continue;
            }
            if (!copy_only
                && !files_delete_tree(source, source_length, 0)) {
                failure = "COPIED, BUT THE ORIGINAL COULD NOT BE DELETED";
                continue;
            }
        } else if (result != VFS_RENAME_OK) {
            failure = result == VFS_RENAME_READ_ONLY ? "READ-ONLY"
                                                     : "COULD NOT MOVE";
            continue;
        }
        if (!copy_only) {
            files_editor_follow(source, source_length, destination,
                                destination_length);
        }
        done++;
    }
    files_refresh();
    if (failure != NULL) {
        set_status(failure);
    } else {
        char message[48];
        size_t used = append_text(message, sizeof(message), 0,
                                  copy_only ? "COPIED " : "MOVED ");
        used = append_decimal(message, sizeof(message), used, done);
        append_text(message, sizeof(message), used,
                    done == 1 ? " ITEM" : " ITEMS");
        set_status(message);
    }
}

/* The folder under (x, y) that the selection could be dropped into:
   a folder row (not one being dragged), "..", or a sidebar place. */
static bool files_drop_target(int32_t x, int32_t y, char *path,
                              size_t *length, size_t *place, size_t *row) {
    *place = (size_t)-1;
    *row = (size_t)-1;
    if (!windows[WINDOW_FILES].open || window_at(x, y) != WINDOW_FILES
        || files_in_drives()) {
        return false;
    }
    struct rect area = content_rect(window_rect(WINDOW_FILES));
    struct rect list = files_list_area(area);
    if (!rect_contains(area, x, y)) {
        return false;
    }
    if (list.x != area.x && x < list.x) {
        size_t slot = 0;
        for (size_t i = 0; i < files_place_count; i++) {
            if (!files_place_visible(i)) {
                continue;
            }
            if (rect_contains(files_place_rect(area, slot++), x, y)) {
                const char *target = files_places[i].path;
                if (target[0] != '/') {
                    return false; /* THIS PC */
                }
                *length = append_text(path, FILES_PATH_CAPACITY, 0, target);
                *place = i;
                return true;
            }
        }
        return false;
    }
    size_t rows = files_row_count();
    size_t visible = files_visible_rows(list);
    for (size_t r = files_scroll; r < rows && r < files_scroll + visible;
         r++) {
        if (!rect_contains(files_line_rect(list, r - files_scroll), x, y)) {
            continue;
        }
        size_t index;
        if (!files_row_entry(r, &index)) {
            /* "..": the parent folder. */
            size_t parent = files_path_length;
            while (parent > 1 && files_path[parent - 1] != '/') {
                parent--;
            }
            if (parent > 1) {
                parent--;
            }
            for (size_t i = 0; i < parent; i++) {
                path[i] = files_path[i];
            }
            path[parent] = '\0';
            *length = parent;
            *row = r;
            return true;
        }
        if (!files_entries[index].directory || files_row_selected(r)) {
            return false;
        }
        *length = files_entry_path(index, path, FILES_PATH_CAPACITY);
        *row = r;
        return true;
    }
    return false;
}

/* Pointer moves while the button is held after files_click armed a drag. */
static bool files_drag_motion(int32_t x, int32_t y) {
    if (!files_drag_armed) {
        return false;
    }
    if (!files_dragging) {
        int32_t dx = x - files_drag_start_x;
        int32_t dy = y - files_drag_start_y;
        if (dx * dx + dy * dy < FILES_DRAG_THRESHOLD * FILES_DRAG_THRESHOLD) {
            return false;
        }
        files_dragging = true;
        files_last_click_row = (size_t)-1; /* no double click after this */
    }
    files_drag_x = x;
    files_drag_y = y;
    char path[FILES_PATH_CAPACITY];
    size_t length;
    (void)files_drop_target(x, y, path, &length, &files_drop_place,
                            &files_drop_row);
    return true;
}

static void files_drag_start(int32_t x, int32_t y) {
    files_drag_armed = true;
    files_dragging = false;
    files_drag_start_x = x;
    files_drag_start_y = y;
}

/* Button released: drop onto the target, or (no drag) narrow the
   selection to the clicked row. */
static void files_drag_end(int32_t x, int32_t y) {
    if (!files_drag_armed) {
        return;
    }
    bool dragged = files_dragging;
    files_drag_armed = false;
    files_dragging = false;
    files_drop_place = (size_t)-1;
    files_drop_row = (size_t)-1;
    if (!dragged) {
        files_marks_clear();
        files_anchor = files_selection;
        return;
    }
    char path[FILES_PATH_CAPACITY];
    size_t length;
    size_t place;
    size_t row;
    if (files_drop_target(x, y, path, &length, &place, &row)) {
        files_move_selection(path, length);
    }
}

/* The dragged items, next to the pointer. */
static void draw_files_drag(void) {
    if (!files_dragging) {
        return;
    }
    static size_t indices[FILES_ENTRY_CAPACITY];
    size_t count = files_selected_entries(indices);
    if (count == 0) {
        return;
    }
    char label[FILES_NAME_CAPACITY + 16];
    if (count == 1) {
        text_copy(label, sizeof(label), files_entries[indices[0]].name);
    } else {
        size_t used = append_decimal(label, sizeof(label), 0, count);
        append_text(label, sizeof(label), used, " ITEMS");
    }
    int64_t width = (int64_t)text_length(label) * CHAR_WIDTH + 16;
    if (width > 320) {
        width = 320;
    }
    struct rect box = {files_drag_x + 14, files_drag_y + 14, width,
                       CHAR_HEIGHT + 8};
    fill(box, 110, 160, 255);
    fill((struct rect){box.x + 1, box.y + 1, box.width - 2, box.height - 2},
         36, 52, 86);
    draw_text_clipped(box.x + 8, box.y + 4, box.width - 16, label,
                      240, 245, 255);
}

static bool files_name_valid(const char *name, size_t length) {
    if (length == 0) {
        set_status("ENTER A NAME");
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/'
            || c == '\\' || c == '|' || c == '?' || c == '*') {
            set_status("NAMES CANNOT CONTAIN < > : \" / \\ | ? *");
            return false;
        }
    }
    if ((length == 1 && name[0] == '.')
        || (length == 2 && name[0] == '.' && name[1] == '.')) {
        set_status("THAT NAME IS RESERVED");
        return false;
    }
    if (name[length - 1] == ' ' || name[length - 1] == '.') {
        set_status("NAMES CANNOT END WITH A SPACE OR DOT");
        return false;
    }
    if (length > FAT16_LONG_NAME_MAX) {
        set_status("NAME IS TOO LONG");
        return false;
    }
    return true;
}

/* Runs the confirmed prompt. */
static void files_prompt_commit(void) {
    enum files_prompt_kind kind = files_prompt_kind;
    files_prompt_kind = FILES_PROMPT_NONE;
    char path[FILES_PATH_CAPACITY];
    size_t length;
    if (kind == FILES_PROMPT_DELETE) {
        static size_t indices[FILES_ENTRY_CAPACITY];
        size_t count = files_selected_entries(indices);
        if (files_marked_count == 0 && files_prompt_target < files_count) {
            indices[0] = files_prompt_target;
            count = 1;
        }
        bool protected_needed = false;
        char protected_target[FILES_PATH_CAPACITY];
        size_t protected_length = 0;
        for (size_t i = 0; i < count; i++) {
            const struct files_entry *entry = &files_entries[indices[i]];
            if (files_child_path(entry->name, text_length(entry->name), path,
                                 &length)
                && permission_ui_allows(path, length, PERMISSION_REMOVE)
                && permission_ui_requires_confirmation(
                    path, length, PERMISSION_REMOVE)) {
                protected_needed = true;
                if (protected_length == 0) {
                    protected_length = append_text(
                        protected_target, sizeof(protected_target), 0, path);
                }
            }
        }
        if (protected_needed
            && !protected_take(PROTECTED_ACTION_FILES_PROMPT)) {
            files_prompt_kind = kind;
            protected_request(PROTECTED_ACTION_FILES_PROMPT,
                              protected_target, protected_length,
                              count == 1
                                  ? "DELETE THIS PROTECTED SYSTEM ITEM?"
                                  : "DELETE PROTECTED SYSTEM ITEMS?");
            return;
        }
        bool removed = true;
        bool denied = false;
        for (size_t i = 0; i < count; i++) {
            const struct files_entry *entry = &files_entries[indices[i]];
            if (!files_child_path(entry->name, text_length(entry->name), path,
                                  &length)) {
                removed = false;
                continue;
            }
            if (!permission_ui_allows(path, length, PERMISSION_REMOVE)) {
                denied = true;
                continue;
            }
            removed = files_delete_tree(path, length, 0) && removed;
        }
        size_t selection = files_selection;
        files_refresh();
        files_selection = selection;
        set_status(denied ? "ACCESS DENIED"
                   : removed ? "DELETED" : "COULD NOT DELETE EVERYTHING");
        return;
    }

    if (!files_name_valid(files_prompt, files_prompt_length)
        || !files_child_path(files_prompt, files_prompt_length, path,
                             &length)) {
        if (files_prompt_length != 0) {
            files_prompt_kind = kind; /* let the user fix the name */
        }
        return;
    }
    struct vfs_metadata metadata;
    bool exists = vfs_stat(path, length, &metadata);
    const char *failure = NULL;
    if (!permission_ui_allows(path, length, kind == FILES_PROMPT_RENAME
                              ? PERMISSION_REMOVE : PERMISSION_WRITE)) {
        set_status("ACCESS DENIED");
        return;
    }
    char old_path[FILES_PATH_CAPACITY];
    size_t old_length = 0;
    if (kind == FILES_PROMPT_RENAME) {
        if (files_prompt_target >= files_count) {
            return;
        }
        const struct files_entry *entry = &files_entries[files_prompt_target];
        if (!files_child_path(entry->name, text_length(entry->name),
                              old_path, &old_length)) {
            return;
        }
        if (!permission_ui_allows(old_path, old_length, PERMISSION_REMOVE)) {
            set_status("ACCESS DENIED");
            return;
        }
    }
    enum permission_access target_access = kind == FILES_PROMPT_RENAME
        ? PERMISSION_REMOVE : PERMISSION_WRITE;
    bool protected_needed = permission_ui_requires_confirmation(
        path, length, target_access)
        || (kind == FILES_PROMPT_RENAME
            && permission_ui_requires_confirmation(
                old_path, old_length, PERMISSION_REMOVE));
    if (protected_needed && !protected_take(PROTECTED_ACTION_FILES_PROMPT)) {
        const char *protected_target = kind == FILES_PROMPT_RENAME
            && permission_ui_requires_confirmation(
                old_path, old_length, PERMISSION_REMOVE) ? old_path : path;
        size_t protected_length = protected_target == old_path
            ? old_length : length;
        files_prompt_kind = kind;
        protected_request(PROTECTED_ACTION_FILES_PROMPT,
                          protected_target, protected_length,
                          kind == FILES_PROMPT_RENAME
                              ? "RENAME THIS PROTECTED SYSTEM ITEM?"
                              : "CREATE AN ITEM IN PROTECTED SYSTEM FILES?");
        return;
    }
    if (kind == FILES_PROMPT_RENAME) {
        enum vfs_rename_result result =
            vfs_rename(old_path, old_length, path, length);
        if (result == VFS_RENAME_OK) {
            /* Keep an open editor pointing at the file. */
            if (editor_path_length == old_length) {
                bool same = true;
                for (size_t i = 0; i < old_length; i++) {
                    same = same && editor_path[i] == old_path[i];
                }
                if (same) {
                    editor_set_path(path, length);
                }
            }
        } else if (result == VFS_RENAME_NAME_TOO_LONG
                   || result == VFS_RENAME_INVALID) {
            failure = "INVALID NAME";
        } else if (exists) {
            failure = "NAME ALREADY EXISTS";
        } else {
            failure = "COULD NOT RENAME";
        }
    } else if (exists) {
        failure = "NAME ALREADY EXISTS";
    } else if (kind == FILES_PROMPT_NEW_FOLDER) {
        if (!vfs_create_directory(path, length)) {
            failure = "COULD NOT CREATE - DISK FULL OR FOLDER FULL";
        }
    } else if (!vfs_create_file(path, length, false)) {
        failure = "COULD NOT CREATE - DISK FULL OR FOLDER FULL";
    }
    if (failure != NULL) {
        set_status(failure);
        files_prompt_kind = kind;
        return;
    }
    files_refresh();
    files_select_name(files_prompt, files_prompt_length);
}

static void files_prompt_key(char character) {
    if (character == KEY_ESCAPE) {
        files_prompt_kind = FILES_PROMPT_NONE;
    } else if (character == '\n') {
        files_prompt_commit();
    } else if (files_prompt_kind == FILES_PROMPT_DELETE) {
        if (keyboard_last_ctrl()) {
            return;
        }
        if (character == 'y' || character == 'Y') {
            files_prompt_commit();
        } else if (character == 'n' || character == 'N') {
            files_prompt_kind = FILES_PROMPT_NONE;
        }
    } else if (line_ctrl_key(files_prompt, &files_prompt_length,
                             sizeof(files_prompt) - 1, false, character)) {
        return;
    } else if (character == '\b') {
        if (files_prompt_length > 0) {
            files_prompt[--files_prompt_length] = '\0';
        }
    } else if (character >= ' ' && character <= '~'
               && files_prompt_length + 1 < sizeof(files_prompt)) {
        files_prompt[files_prompt_length++] = character;
        files_prompt[files_prompt_length] = '\0';
    }
}

static void files_draw_prompt(struct rect list) {
    struct rect line = {list.x + 6, list.y + list.height - LINE_HEIGHT - 1,
                        list.width - 12, LINE_HEIGHT};
    fill(line, 46, 62, 96);
    char text[FILES_NAME_CAPACITY + 64];
    size_t length = 0;
    switch (files_prompt_kind) {
    case FILES_PROMPT_RENAME:
        length = append_text(text, sizeof(text), 0, "RENAME TO: ");
        break;
    case FILES_PROMPT_NEW_FOLDER:
        length = append_text(text, sizeof(text), 0, "NEW FOLDER: ");
        break;
    case FILES_PROMPT_NEW_FILE:
        length = append_text(text, sizeof(text), 0, "NEW FILE: ");
        break;
    default: {
        if (files_marked_count > 1) {
            length = append_text(text, sizeof(text), 0, "DELETE ");
            length = append_decimal(text, sizeof(text), length,
                                    files_marked_count);
            append_text(text, sizeof(text), length,
                        " ITEMS AND EVERYTHING IN THEM? (Y/N)");
            draw_text_clipped(line.x + 6, line.y + 3, line.width - 12, text,
                              255, 190, 150);
            return;
        }
        const struct files_entry *entry = &files_entries[files_prompt_target];
        length = append_text(text, sizeof(text), 0, "DELETE ");
        length = append_text(text, sizeof(text), length, entry->name);
        append_text(text, sizeof(text), length, entry->directory
                    ? " AND EVERYTHING IN IT? (Y/N)" : "? (Y/N)");
        draw_text_clipped(line.x + 6, line.y + 3, line.width - 12, text,
                          255, 190, 150);
        return;
    }
    }
    length = append_text(text, sizeof(text), length, files_prompt);
    append_text(text, sizeof(text), length, "_");
    draw_text_clipped(line.x + 6, line.y + 3, line.width - 12, text,
                      230, 238, 255);
}

/* Menu items for the current menu, in display order. */
static size_t files_menu_items(enum files_action *items) {
    size_t count = 0;
    if (files_menu_on_item && files_marked_count > 1) {
        items[count++] = FILES_ACTION_DELETE;
    } else if (files_menu_on_item) {
        items[count++] = FILES_ACTION_OPEN;
        size_t index;
        if (!files_in_drives() && files_selected_entry(&index)
            && !files_entries[index].directory
            && appearance_is_image_name(files_entries[index].name,
                                        text_length(files_entries[index].name))) {
            items[count++] = FILES_ACTION_SET_BACKGROUND;
            if (accounts_current() != ACCOUNT_NONE) {
                items[count++] = FILES_ACTION_SET_PICTURE;
            }
        }
        items[count++] = FILES_ACTION_RENAME;
        items[count++] = FILES_ACTION_DELETE;
    }
    items[count++] = FILES_ACTION_NEW_FOLDER;
    items[count++] = FILES_ACTION_NEW_FILE;
    return count;
}

static struct rect files_menu_rect(void) {
    enum files_action items[FILES_MENU_MAX];
    size_t count = files_menu_items(items);
    int64_t height = (int64_t)count * LINE_HEIGHT + 8;
    int64_t x = files_menu_x;
    int64_t y = files_menu_y;
    struct rect area = desktop_area();
    if (x + FILES_MENU_WIDTH > area.x + area.width) {
        x = area.x + area.width - FILES_MENU_WIDTH;
    }
    if (y + height > area.y + area.height) {
        y = area.y + area.height - height;
    }
    return (struct rect){x, y, FILES_MENU_WIDTH, height};
}

static struct rect files_menu_item_rect(struct rect menu, size_t index) {
    return (struct rect){menu.x + 4, menu.y + 4 + (int64_t)index * LINE_HEIGHT,
                         menu.width - 8, LINE_HEIGHT};
}

static bool files_action_enabled(enum files_action action) {
    return action == FILES_ACTION_OPEN
        || action == FILES_ACTION_SET_BACKGROUND
        || action == FILES_ACTION_SET_PICTURE
        || !files_location_read_only();
}

/* SET AS BACKGROUND / SET AS ACCOUNT PICTURE on the selected file. */
static void files_use_picture(bool account_picture) {
    size_t index;
    if (!files_selected_entry(&index)) {
        return;
    }
    char path[FILES_PATH_CAPACITY];
    size_t length = files_entry_path(index, path, sizeof(path));
    set_status("LOADING PICTURE...");
    draw_scene();
    enum image_result result = account_picture
        ? appearance_set_account_picture(path, length)
        : appearance_set_wallpaper(path, length);
    if (result != IMAGE_OK) {
        set_status(image_result_text(result));
    } else {
        set_status(account_picture ? "ACCOUNT PICTURE CHANGED"
                                   : "BACKGROUND CHANGED");
    }
}

/* Opens the right-click menu for the Files content area at (x, y). */
static void files_context(struct rect area, int32_t x, int32_t y) {
    if (files_picker.owner != 0 && files_picker.result == 0) {
        return;
    }
    files_prompt_kind = FILES_PROMPT_NONE;
    struct rect list = files_list_area(area);
    if (x < list.x) {
        files_menu_open = false;
        return;
    }
    files_clamp(list);
    files_menu_on_item = false;
    size_t rows = files_row_count();
    size_t visible = files_visible_rows(list);
    for (size_t row = files_scroll; row < rows
         && row < files_scroll + visible; row++) {
        if (rect_contains(files_line_rect(list, row - files_scroll), x, y)) {
            /* Right-clicking outside the selection selects just that row. */
            if (!files_row_selected(row)) {
                files_marks_clear();
            }
            files_selection = row;
            files_anchor = row;
            files_menu_on_item = files_at_root() || row != 0;
            break;
        }
    }
    files_menu_x = x;
    files_menu_y = y;
    files_menu_index = -1;
    files_menu_open = true;
}

static void files_menu_activate(enum files_action action);

/*
 * Menu key / Shift+F10: opens the same menu for the selected row, just
 * below it, with its first item chosen. Without a visible selection it
 * opens the folder menu (NEW FOLDER, NEW FILE) at the top of the list.
 */
static void files_context_from_keyboard(void) {
    struct rect content = content_rect(window_rect(WINDOW_FILES));
    struct rect list = files_list_area(content);
    files_prompt_kind = FILES_PROMPT_NONE;
    files_clamp(list);
    size_t rows = files_row_count();
    size_t visible = files_visible_rows(list);
    files_menu_on_item = false;
    files_menu_x = list.x + 24;
    files_menu_y = list.y + FILES_LIST_TOP;
    if (files_selection < rows && files_selection >= files_scroll
        && files_selection < files_scroll + visible) {
        struct rect line = files_line_rect(list, files_selection - files_scroll);
        files_menu_on_item = files_at_root() || files_selection != 0;
        files_menu_y = line.y + line.height;
    }
    files_menu_index = 0;
    files_menu_open = true;
}

/* Keys while the menu is open: Up/Down choose, Enter runs, Esc closes.
   Any other key closes the menu and returns false so it is handled. */
static bool files_menu_key(char character) {
    enum files_action items[FILES_MENU_MAX];
    int count = (int)files_menu_items(items);
    if (character == KEY_UP || character == KEY_DOWN) {
        int step = character == KEY_DOWN ? 1 : -1;
        files_menu_index = files_menu_index < 0
            ? (step > 0 ? 0 : count - 1)
            : (files_menu_index + step + count) % count;
        return true;
    }
    if (character == KEY_HOME || character == KEY_END) {
        files_menu_index = character == KEY_HOME ? 0 : count - 1;
        return true;
    }
    if (character == '\n') {
        int index = files_menu_index;
        files_menu_open = false;
        if (index >= 0 && index < count) {
            files_menu_activate(items[index]);
        }
        return true;
    }
    files_menu_open = false;
    return character == KEY_ESCAPE || character == KEY_MENU;
}

static void files_menu_activate(enum files_action action) {
    files_menu_open = false;
    if (!files_action_enabled(action)) {
        set_status("THIS LOCATION IS READ-ONLY - USE THE DISK");
        return;
    }
    switch (action) {
    case FILES_ACTION_OPEN:
        files_open_row(files_selection);
        break;
    case FILES_ACTION_SET_BACKGROUND:
        files_use_picture(false);
        break;
    case FILES_ACTION_SET_PICTURE:
        files_use_picture(true);
        break;
    case FILES_ACTION_RENAME:
        files_start_prompt(FILES_PROMPT_RENAME);
        break;
    case FILES_ACTION_DELETE:
        files_start_prompt(FILES_PROMPT_DELETE);
        break;
    case FILES_ACTION_NEW_FOLDER:
        files_start_prompt(FILES_PROMPT_NEW_FOLDER);
        break;
    case FILES_ACTION_NEW_FILE:
        files_start_prompt(FILES_PROMPT_NEW_FILE);
        break;
    }
}

/* Left click while the menu is open: true if the click was consumed. */
static bool files_menu_press(int32_t x, int32_t y) {
    if (!files_menu_open) {
        return false;
    }
    files_menu_open = false;
    if (!windows[WINDOW_FILES].open) {
        return false;
    }
    struct rect menu = files_menu_rect();
    enum files_action items[FILES_MENU_MAX];
    size_t count = files_menu_items(items);
    for (size_t i = 0; i < count; i++) {
        if (rect_contains(files_menu_item_rect(menu, i), x, y)) {
            files_menu_activate(items[i]);
            return true;
        }
    }
    return rect_contains(menu, x, y);
}

static void draw_files_menu(void) {
    if (!files_menu_open || !windows[WINDOW_FILES].open) {
        return;
    }
    struct rect menu = files_menu_rect();
    fill(menu, 70, 90, 130);
    fill((struct rect){menu.x + 1, menu.y + 1, menu.width - 2,
                       menu.height - 2}, 28, 35, 54);
    enum files_action items[FILES_MENU_MAX];
    size_t count = files_menu_items(items);
    for (size_t i = 0; i < count; i++) {
        struct rect line = files_menu_item_rect(menu, i);
        bool enabled = files_action_enabled(items[i]);
        if ((int)i == files_menu_index) {
            fill(line, 58, 82, 130);
        }
        draw_text_clipped(line.x + 8, line.y + 3, line.width - 16,
                          files_action_labels[items[i]],
                          enabled ? 230 : 100, enabled ? 238 : 110,
                          enabled ? 255 : 130);
    }
}

static void files_key(char character) {
    if (files_saving() && !files_address_editing) {
        /* Typing edits the name; arrows choose folders and files. */
        if (character == KEY_ESCAPE && files_picker.replace_asked) {
            files_picker.replace_asked = false;
        } else if (character == KEY_ESCAPE) {
            files_picker_cancel();
        } else if (keyboard_last_ctrl()
                   && (character == 'l' || character == 'L')) {
            files_address_start();
        } else if (character == '\n' && files_picker.save_length == 0) {
            /* No name yet: Enter opens the chosen folder (or file). */
            files_key_navigate('\n');
        } else if (character == '\n') {
            files_save_confirm();
        } else if (character == '\b') {
            if (files_picker.save_length != 0) {
                files_picker.save_name[--files_picker.save_length] = '\0';
            }
            files_picker.replace_asked = false;
        } else if (character >= ' ' && character <= '~'
                   && !keyboard_last_ctrl()) {
            if (files_picker.save_length < FILES_SAVE_NAME_MAX) {
                files_picker.save_name[files_picker.save_length++] =
                    character;
                files_picker.save_name[files_picker.save_length] = '\0';
            }
            files_picker.replace_asked = false;
        } else if (character == KEY_UP || character == KEY_DOWN
                   || character == KEY_LEFT || character == KEY_RIGHT) {
            files_picker.replace_asked = false;
            files_key_navigate(character == KEY_LEFT ? '\b'
                               : character == KEY_RIGHT ? KEY_RIGHT
                               : character);
            /* Choosing a file with the arrows takes its name, as a
               click does, so Enter replaces it (after asking). */
            size_t chosen;
            if ((character == KEY_UP || character == KEY_DOWN)
                && files_row_entry(files_selection, &chosen)
                && !files_entries[chosen].directory) {
                files_save_name_set(files_entries[chosen].name);
            }
        }
        return;
    }
    if (files_picker.owner != 0 && files_picker.result == 0) {
        if (character == KEY_ESCAPE) {
            files_picker_cancel();
        } else if (files_address_editing) {
            files_address_key(character);
        } else if (keyboard_last_ctrl()
                   && (character == 'l' || character == 'L')) {
            files_address_start();
        } else if (!keyboard_last_ctrl()) {
            files_key_navigate(character);
        }
        return;
    }
    if (files_menu_open && files_menu_key(character)) {
        return;
    }
    if (files_address_editing) {
        files_address_key(character);
        return;
    }
    if (files_prompt_kind != FILES_PROMPT_NONE) {
        files_prompt_key(character);
        return;
    }
    if (character == KEY_MENU) {
        files_context_from_keyboard();
        return;
    }
    if (keyboard_last_ctrl()) {
        if (character == 'l' || character == 'L') {
            files_address_start();
        } else if (character == 'a' || character == 'A') {
            files_select_all();
        } else if (character == 'r' || character == 'R') {
            files_start_prompt(FILES_PROMPT_RENAME);
        } else if (character == 'N') {
            /* Ctrl+Shift+N, as in Windows Explorer. */
            files_start_prompt(FILES_PROMPT_NEW_FOLDER);
        } else if (character == 'n') {
            files_start_prompt(FILES_PROMPT_NEW_FILE);
        }
        return;
    }
    if (character == KEY_DELETE) {
        files_start_prompt(FILES_PROMPT_DELETE);
        return;
    }
    files_key_navigate(character);
}

enum drag_mode {
    DRAG_MOVE,
    DRAG_RESIZE,
    DRAG_SPLIT,
    DRAG_FILES, /* the Files selection (files_drag_*) */
    DRAG_TASKBAR, /* a taskbar button (taskbar_drag_motion) */
    DRAG_TERMINAL, /* a text selection in the Terminal */
    DRAG_VOLUME /* the volume panel's slider */
};

/* A second title bar click this soon (in ticks) toggles maximize. */
#define TITLE_DOUBLE_CLICK_TICKS 50
static enum window_kind title_last_kind = WINDOW_COUNT;
static uint64_t title_last_tick;
/* Pixels a maximized window's title must be dragged before it restores. */
#define MAXIMIZED_DRAG_START 6

#define EDGE_LEFT 1
#define EDGE_RIGHT 2
#define EDGE_TOP 4
#define EDGE_BOTTOM 8
/* Grab band around a floating window: outside the frame plus the border. */
#define RESIZE_OUTSIDE 6
#define RESIZE_INSIDE (BORDER + 2)
/* Near a corner both edges are grabbed, over this length. */
#define RESIZE_CORNER 18

struct drag_state {
    bool active;
    enum drag_mode mode;
    enum window_kind kind;
    int32_t offset_x;
    int32_t offset_y;
    unsigned edges;
    struct rect start;
    int32_t start_x;
    int32_t start_y;
    /* DRAG_SPLIT: split index and the area it divides. */
    size_t split;
    struct rect split_area;
    bool split_vertical;
};

/* Edges of a floating window's frame under the pointer, or 0. */
static unsigned resize_edges(struct rect frame, int32_t x, int32_t y) {
    int64_t left = frame.x;
    int64_t top = frame.y;
    int64_t right = frame.x + frame.width;
    int64_t bottom = frame.y + frame.height;
    if (x < left - RESIZE_OUTSIDE || x >= right + RESIZE_OUTSIDE
        || y < top - RESIZE_OUTSIDE || y >= bottom + RESIZE_OUTSIDE) {
        return 0;
    }
    bool near_left = x < left + RESIZE_INSIDE;
    bool near_right = x >= right - RESIZE_INSIDE;
    /* The top edge stays thin so the title bar and close button work. */
    bool near_top = y < top + BORDER;
    bool near_bottom = y >= bottom - RESIZE_INSIDE;
    unsigned edges = 0;
    if (near_left || near_right) {
        edges |= near_left ? EDGE_LEFT : EDGE_RIGHT;
        if (y < top + RESIZE_CORNER) {
            edges |= EDGE_TOP;
        } else if (y >= bottom - RESIZE_CORNER) {
            edges |= EDGE_BOTTOM;
        }
    }
    if (near_top || near_bottom) {
        edges |= near_top ? EDGE_TOP : EDGE_BOTTOM;
        if (x < left + RESIZE_CORNER) {
            edges |= EDGE_LEFT;
        } else if (x >= right - RESIZE_CORNER) {
            edges |= EDGE_RIGHT;
        }
    }
    return edges;
}

/*
 * Starts resizing the topmost floating window whose edge is under the
 * pointer. A window covering the point with its inner area wins instead.
 */
static bool resize_start(int32_t x, int32_t y, struct drag_state *drag) {
    if (tiled_layout) {
        return false;
    }
    for (size_t i = z_count; i != 0; i--) {
        enum window_kind kind = z_order[i - 1];
        if (windows[kind].maximized || windows[kind].fullscreen) {
            if (rect_contains(window_rect(kind), x, y)) {
                return false;
            }
            continue;
        }
        struct rect frame = windows[kind].floating;
        unsigned edges = resize_edges(frame, x, y);
        if (edges != 0) {
            window_raise(kind);
            drag->active = true;
            drag->mode = DRAG_RESIZE;
            drag->kind = kind;
            drag->edges = edges;
            drag->start = frame;
            drag->start_x = x;
            drag->start_y = y;
            return true;
        }
        if (rect_contains(frame, x, y)) {
            return false;
        }
    }
    return false;
}

static bool handle_resize(const struct drag_state *drag, int32_t x, int32_t y) {
    struct rect frame = drag->start;
    int64_t dx = x - drag->start_x;
    int64_t dy = y - drag->start_y;
    int64_t right = frame.x + frame.width;
    int64_t bottom = frame.y + frame.height;
    struct rect area = desktop_area();
    int64_t max_bottom = area.y + area.height;
    if (drag->edges & EDGE_LEFT) {
        int64_t left = frame.x + dx;
        if (left > right - MIN_WINDOW_WIDTH) {
            left = right - MIN_WINDOW_WIDTH;
        }
        if (left < area.x) {
            left = area.x;
        }
        frame.x = left;
        frame.width = right - left;
    }
    if (drag->edges & EDGE_RIGHT) {
        int64_t new_right = right + dx;
        if (new_right < frame.x + MIN_WINDOW_WIDTH) {
            new_right = frame.x + MIN_WINDOW_WIDTH;
        }
        if (new_right > area.x + area.width) {
            new_right = area.x + area.width;
        }
        frame.width = new_right - frame.x;
    }
    if (drag->edges & EDGE_TOP) {
        int64_t top = frame.y + dy;
        if (top > bottom - MIN_WINDOW_HEIGHT) {
            top = bottom - MIN_WINDOW_HEIGHT;
        }
        if (top < area.y) {
            top = area.y;
        }
        frame.y = top;
        frame.height = bottom - top;
    }
    if (drag->edges & EDGE_BOTTOM) {
        int64_t new_bottom = bottom + dy;
        if (new_bottom < frame.y + MIN_WINDOW_HEIGHT) {
            new_bottom = frame.y + MIN_WINDOW_HEIGHT;
        }
        if (new_bottom > max_bottom) {
            new_bottom = max_bottom;
        }
        frame.height = new_bottom - frame.y;
    }
    struct rect *current = &windows[drag->kind].floating;
    if (current->x == frame.x && current->y == frame.y
        && current->width == frame.width && current->height == frame.height) {
        return false;
    }
    *current = frame;
    return true;
}

/*
 * Tiled layout: pressing in the gap between two windows grabs the dwindle
 * split there, so dragging moves the boundary.
 */
static bool split_start(int32_t x, int32_t y, struct drag_state *drag) {
    if (!tiled_layout || tile_count < 2) {
        return false;
    }
    /* The gaps are covered while a maximized window is on top. */
    enum window_kind top = window_at(x, y);
    if (top != WINDOW_COUNT && (windows[top].maximized
                              || windows[top].fullscreen)) {
        return false;
    }
    struct rect area = workspace_area();
    for (size_t i = 0; i + 1 < tile_count; i++) {
        if (tile_hidden(i) || tile_last(i)) {
            continue;
        }
        bool vertical = area.width >= area.height;
        struct rect gap;
        struct rect next = area;
        if (vertical) {
            int64_t first = (area.width - GAP) * split_ratio[i] / 1000;
            gap = (struct rect){area.x + first, area.y, GAP, area.height};
            next.x += first + GAP;
            next.width -= first + GAP;
        } else {
            int64_t first = (area.height - GAP) * split_ratio[i] / 1000;
            gap = (struct rect){area.x, area.y + first, area.width, GAP};
            next.y += first + GAP;
            next.height -= first + GAP;
        }
        if (rect_contains(gap, x, y)) {
            drag->active = true;
            drag->mode = DRAG_SPLIT;
            drag->split = i;
            drag->split_area = area;
            drag->split_vertical = vertical;
            return true;
        }
        area = next;
    }
    return false;
}

static bool handle_split(const struct drag_state *drag, int32_t x, int32_t y) {
    struct rect area = drag->split_area;
    int64_t span = drag->split_vertical ? area.width : area.height;
    int64_t offset = drag->split_vertical ? x - area.x : y - area.y;
    if (span <= GAP) {
        return false;
    }
    int64_t ratio = (offset - GAP / 2) * 1000 / (span - GAP);
    if (ratio < SPLIT_MIN) {
        ratio = SPLIT_MIN;
    }
    if (ratio > SPLIT_MAX) {
        ratio = SPLIT_MAX;
    }
    if (split_ratio[drag->split] == ratio) {
        return false;
    }
    split_ratio[drag->split] = (uint16_t)ratio;
    return true;
}

/*
 * A taskbar button being dragged takes the place of the button under the
 * pointer; only the coordinate along the bar counts, so the pointer may
 * stray off the bar sideways.
 */
static bool taskbar_drag_motion(const struct drag_state *drag, int32_t x,
                                int32_t y) {
    size_t from = 0;
    while (from < bar_count && bar_order[from] != drag->kind) {
        from++;
    }
    if (from == bar_count) {
        return false;
    }
    for (size_t to = 0; to < bar_count; to++) {
        struct rect button = task_button_rect(to);
        if (!task_button_fits(button)) {
            break;
        }
        bool under = taskbar_vertical()
                         ? y >= button.y && y < button.y + button.height
                         : x >= button.x && x < button.x + button.width;
        if (!under || to == from) {
            continue;
        }
        enum window_kind moving = bar_order[from];
        if (to < from) {
            for (size_t i = from; i > to; i--) {
                bar_order[i] = bar_order[i - 1];
            }
        } else {
            for (size_t i = from; i < to; i++) {
                bar_order[i] = bar_order[i + 1];
            }
        }
        bar_order[to] = moving;
        return true;
    }
    return false;
}

static enum desktop_result handle_press(int32_t x, int32_t y,
                                        struct drag_state *drag) {
    if (protected_active) {
        protected_press(x, y);
        return DESKTOP_CONTINUE;
    }
    if (login_active) {
        login_press(x, y);
        return DESKTOP_CONTINUE;
    }
    if (toasts_press(x, y)) {
        return DESKTOP_CONTINUE;
    }
    if (taskbar_shown() && rect_contains(bell_icon_rect(), x, y)) {
        center_show(!center_open);
        return DESKTOP_CONTINUE;
    }
    if (center_open && center_press(x, y)) {
        return DESKTOP_CONTINUE;
    }
    if (files_menu_press(x, y)) {
        return DESKTOP_CONTINUE;
    }
    bool net_popup_was_open = net_popup_open;
    net_popup_open = false;
    if (net_popup_was_open && rect_contains(net_popup_rect(), x, y)) {
        net_popup_open = true;
        return DESKTOP_CONTINUE;
    }
    bool volume_panel_was_open = volume_panel_open;
    volume_panel_open = false;
    if (volume_panel_was_open && speaker_icon_visible()
        && rect_contains(volume_panel_rect(), x, y)) {
        volume_panel_open = true;
        bool drag_slider;
        volume_panel_press(x, y, &drag_slider);
        if (drag_slider) {
            drag->active = true;
            drag->mode = DRAG_VOLUME;
        }
        return DESKTOP_CONTINUE;
    }
    if (taskbar_menu_open) {
        taskbar_menu_open = false;
        for (size_t i = 0; i < TASKBAR_MENU_COUNT; i++) {
            if (rect_contains(taskbar_menu_item_rect(i), x, y)) {
                taskbar_menu_activate(i);
                return DESKTOP_CONTINUE;
            }
        }
        if (rect_contains(taskbar_menu_rect(), x, y)) {
            return DESKTOP_CONTINUE;
        }
    }
    if (start_menu_open) {
        if (programs_open && group_open
            && rect_contains(group_rect(), x, y)) {
            for (size_t row = 0; row < group_rows(); row++) {
                if (rect_contains(group_item_rect(row), x, y)) {
                    programs_launch(programs_group_first[group_shown]
                                    + group_scroll + row);
                    break;
                }
            }
            return DESKTOP_CONTINUE;
        }
        if (programs_open && rect_contains(programs_rect(), x, y)) {
            for (size_t i = 0; i < programs_group_count; i++) {
                if (rect_contains(programs_item_rect(i), x, y)) {
                    group_show(i, false);
                }
            }
            return DESKTOP_CONTINUE;
        }
        for (size_t i = 0; i < menu_visible_count(); i++) {
            if (rect_contains(menu_item_rect(i), x, y)) {
                if (menu_action_at(i) == MENU_PROGRAMS) {
                    menu_selection = i;
                    programs_show(false);
                    return DESKTOP_CONTINUE;
                }
                return menu_activate(menu_action_at(i));
            }
        }
        start_menu_open = false;
        /* The header (picture and name) opens Settings > ACCOUNTS. */
        struct rect menu = menu_rect();
        if (menu_header_height() != 0
            && rect_contains((struct rect){menu.x, menu.y, menu.width,
                                           menu_header_height()}, x, y)) {
            settings_open_category(CATEGORY_ACCOUNTS);
            return DESKTOP_CONTINUE;
        }
        if (rect_contains(menu_rect(), x, y)
            || rect_contains(start_button_rect(), x, y)) {
            return DESKTOP_CONTINUE;
        }
    }

    if (taskbar_shown() && rect_contains(taskbar_rect(), x, y)) {
        if (net_icon_visible() && rect_contains(net_icon_rect(), x, y)) {
            net_popup_open = !net_popup_was_open;
            start_menu_open = false;
            return DESKTOP_CONTINUE;
        }
        if (speaker_icon_visible()
            && rect_contains(speaker_icon_rect(), x, y)) {
            volume_panel_open = !volume_panel_was_open;
            volume_popup_until = 0;
            start_menu_open = false;
            return DESKTOP_CONTINUE;
        }
        if (rect_contains(start_button_rect(), x, y)) {
            start_menu_open = true;
            menu_selection = 0;
            programs_open = false;
        } else {
            for (size_t i = 0; i < bar_count; i++) {
                if (task_button_fits(task_button_rect(i))
                    && rect_contains(task_button_rect(i), x, y)) {
                    /* The focused window's button minimizes it; any
                       other button brings its window to the front. */
                    if (window_focused(bar_order[i])) {
                        window_minimize(bar_order[i]);
                    } else {
                        window_raise(bar_order[i]);
                    }
                    /* Dragging the button along the bar reorders it. */
                    drag->active = true;
                    drag->mode = DRAG_TASKBAR;
                    drag->kind = bar_order[i];
                    break;
                }
            }
        }
        return DESKTOP_CONTINUE;
    }

    if (resize_start(x, y, drag) || split_start(x, y, drag)) {
        return DESKTOP_CONTINUE;
    }
    enum window_kind kind = window_at(x, y);
    if (kind == WINDOW_COUNT) {
        return DESKTOP_CONTINUE;
    }
    window_raise(kind);
    struct rect frame = window_rect(kind);
    if (rect_contains(close_rect(frame), x, y)) {
        window_close_request(kind);
    } else if (rect_contains(maximize_rect(frame), x, y)) {
        window_toggle_maximize(kind);
    } else if (rect_contains(minimize_rect(frame), x, y)) {
        window_minimize(kind);
    } else if (rect_contains(title_rect(frame), x, y)) {
        uint64_t now = timer_ticks();
        bool double_click = title_last_kind == kind
            && now - title_last_tick <= TITLE_DOUBLE_CLICK_TICKS;
        title_last_kind = double_click ? WINDOW_COUNT : kind;
        title_last_tick = now;
        if (double_click) {
            window_toggle_maximize(kind);
        } else if (!tiled_layout) {
            drag->active = true;
            drag->mode = DRAG_MOVE;
            drag->kind = kind;
            drag->offset_x = x - (int32_t)frame.x;
            drag->offset_y = y - (int32_t)frame.y;
            drag->start_x = x;
            drag->start_y = y;
        }
    } else if (kind == WINDOW_FILES) {
        if (files_click(content_rect(frame), x, y)
            && files_picker.owner == 0) {
            files_drag_start(x, y);
            drag->active = true;
            drag->mode = DRAG_FILES;
        }
    } else if (kind == WINDOW_EDITOR) {
        editor_click(content_rect(frame), x, y);
    } else if (kind == WINDOW_TERMINAL) {
        terminal_click(content_rect(frame), x, y);
        drag->active = true;
        drag->mode = DRAG_TERMINAL;
    } else if (kind == WINDOW_INSTALLER) {
        installer_click(content_rect(frame), x, y);
    } else if (kind == WINDOW_TASKS) {
        tasks_click(content_rect(frame), x, y);
    } else if (kind == WINDOW_SECURITY) {
        security_click(content_rect(frame), x, y);
    } else if (kind == WINDOW_STORE) {
        store_click(content_rect(frame), x, y);
    } else if (kind == WINDOW_IMAGE) {
        viewer_click(content_rect(frame), x, y);
    } else if (window_is_app(kind)) {
        app_mouse_press(kind - WINDOW_APP, x, y, 1);
    } else if (kind == WINDOW_SETTINGS) {
        settings_click(content_rect(frame), x, y);
    }
    return DESKTOP_CONTINUE;
}

static bool handle_drag(struct drag_state *drag, int32_t x, int32_t y) {
    struct rect *frame = &windows[drag->kind].floating;
    bool restored = false;
    if (windows[drag->kind].maximized) {
        /* Dragging a maximized window's title restores it once the
           pointer really moves, keeping the grab point's relative spot. */
        int32_t dx = x - drag->start_x;
        int32_t dy = y - drag->start_y;
        if (dx * dx + dy * dy < MAXIMIZED_DRAG_START * MAXIMIZED_DRAG_START) {
            return false;
        }
        struct rect maximized = window_rect(drag->kind);
        int64_t into = maximized.width > 0
            ? (int64_t)drag->offset_x * frame->width / maximized.width : 0;
        windows[drag->kind].maximized = false;
        restored = true;
        drag->offset_x = (int32_t)into;
    }
    int64_t new_x = x - drag->offset_x;
    int64_t new_y = y - drag->offset_y;
    struct rect area = desktop_area();
    int64_t max_x = area.x + area.width - 60;
    int64_t max_y = area.y + area.height - TITLE_HEIGHT;
    if (new_x < area.x + 60 - frame->width) {
        new_x = area.x + 60 - frame->width;
    }
    if (new_x > max_x) {
        new_x = max_x;
    }
    if (new_y < area.y) {
        new_y = area.y;
    }
    if (new_y > max_y) {
        new_y = max_y;
    }
    if (new_x == frame->x && new_y == frame->y && !restored) {
        return false;
    }
    frame->x = new_x;
    frame->y = new_y;
    return true;
}

static void app_input_push(char character);
static uint64_t terminal_job_process(void);
/* When Ctrl+C last sent SIGINT: a second one soon after ends the program. */
static uint64_t terminal_interrupt_tick;

/*
 * A key for the program running in the Terminal, as a Linux terminal
 * sends it: Enter is CR, Backspace DEL, arrows and the like escape
 * sequences, Ctrl+letter a control character. Ctrl+V pastes.
 */
static void terminal_program_key(char character) {
    static const char *const cursor[4][2] = {
        {"\x1b[A", "\x1bOA"}, {"\x1b[B", "\x1bOB"},
        {"\x1b[D", "\x1bOD"}, {"\x1b[C", "\x1bOC"},
    };
    size_t keys = term.application_keys ? 1 : 0;
    if (keyboard_last_ctrl()) {
        if (character == 'v' || character == 'V') {
            for (size_t i = 0; i < clipboard_length; i++) {
                char c = clipboard[i];
                if (c == '\r' && i + 1 < clipboard_length
                    && clipboard[i + 1] == '\n') {
                    continue;
                }
                app_input_push(c == '\n' ? '\r' : c);
            }
        } else if ((character >= 'a' && character <= 'z')
                   || (character >= 'A' && character <= 'Z')) {
            app_input_push((char)(character & 0x1f));
        } else if (character == ' ' || character == '2') {
            app_input_push('\0');
        }
        return;
    }
    switch (character) {
    case '\n': app_input_push('\r'); return;
    case '\b': app_input_push(0x7f); return;
    case KEY_UP: app_input_push_text(cursor[0][keys]); return;
    case KEY_DOWN: app_input_push_text(cursor[1][keys]); return;
    case KEY_LEFT: app_input_push_text(cursor[2][keys]); return;
    case KEY_RIGHT: app_input_push_text(cursor[3][keys]); return;
    case KEY_HOME: app_input_push_text("\x1b[H"); return;
    case KEY_END: app_input_push_text("\x1b[F"); return;
    case KEY_DELETE: app_input_push_text("\x1b[3~"); return;
    case KEY_PAGE_UP: app_input_push_text("\x1b[5~"); return;
    case KEY_PAGE_DOWN: app_input_push_text("\x1b[6~"); return;
    case KEY_ESCAPE: app_input_push(0x1b); return;
    case '\t': app_input_push('\t'); return;
    default:
        if (character >= ' ' && character <= '~') {
            app_input_push(character);
        }
        return;
    }
}

/* Returns true when the focused terminal consumed the character. */
static bool terminal_key(char character) {
    struct rect terminal_area = content_rect(window_rect(WINDOW_TERMINAL));
    bool program = terminal_program_running();
    /* A full-screen program gets Page Up/Down; else they scroll. */
    if (program && term.alternate && !keyboard_last_ctrl()
        && (character == KEY_PAGE_UP || character == KEY_PAGE_DOWN)) {
        terminal_program_key(character);
        return true;
    }
    if (character == KEY_PAGE_UP || character == KEY_PAGE_DOWN) {
        terminal_scroll_by(terminal_area, character == KEY_PAGE_UP
                           ? (int64_t)terminal_page_rows
                           : -(int64_t)terminal_page_rows);
        return true;
    }
    if (keyboard_last_ctrl() && character == KEY_HOME) {
        terminal_scroll_by(terminal_area, (int64_t)TERMINAL_HISTORY);
        return true;
    }
    if (keyboard_last_ctrl() && character == KEY_END) {
        terminal_scroll = 0;
        return true;
    }
    /* Ctrl+C copies a selection; without one it interrupts as before. */
    if (keyboard_last_ctrl() && (character == 'c' || character == 'C')
        && terminal_copy_selection()) {
        terminal_selecting = false;
        return true;
    }
    if (!keyboard_last_ctrl() && (character == '\n' || character == '\b'
                                  || (character >= ' ' && character <= '~'))) {
        terminal_scroll = 0;
        terminal_selecting = false;
    }
    if (keyboard_last_ctrl() && (character == 'c' || character == 'C')
        && terminal_net_session && net_session_active()) {
        net_session_stop();
        terminal_print("^C");
        return true;
    }
    if (keyboard_last_ctrl() && (character == 'c' || character == 'C')
        && program) {
        uint32_t flags = user_console_local_flags();
        uint64_t process_id = terminal_job_process();
        if ((flags & LINUX_TTY_ISIG) == 0) {
            app_input_push(3); /* raw mode: the program reads ^C itself */
            return true;
        }
        uint64_t now = timer_ticks();
        /* Again within two seconds, or the last SIGINT is still not
           delivered (the program makes no system calls): end it. */
        bool again = (terminal_interrupt_tick != 0
                      && now - terminal_interrupt_tick < 200)
            || (process_id != 0
                && user_process_signal_pending(process_id, 2));
        if (!again && process_id != 0
            && user_process_signal(process_id, 2)) {
            /* SIGINT; a program that ignores it ends on a second Ctrl+C
               within two seconds. */
            terminal_interrupt_tick = now;
            if ((flags & LINUX_TTY_ECHO) != 0) {
                terminal_output_text("^C");
            }
            scheduler_wake_event(&app_input_readers);
            return true;
        }
        terminal_interrupt_tick = 0;
    }
    if (keyboard_last_ctrl() && (character == 'c' || character == 'C')
        && app_kill_terminal_job()) {
        terminal_output_flush();
        terminal_print("^C");
        return true;
    }
    if (program) {
        /* Typing goes to the program (the line discipline echoes). */
        terminal_program_key(character);
        return true;
    }
    if (line_ctrl_key(terminal_line, &terminal_length,
                      sizeof(terminal_line) - 1, false, character)) {
        return true;
    }
    if (character == '\b') {
        if (terminal_length != 0) {
            terminal_line[--terminal_length] = '\0';
        }
    } else if (character == '\n') {
        bool keep_open = terminal_execute();
        terminal_length = 0;
        terminal_line[0] = '\0';
        if (!keep_open) {
            window_close(WINDOW_TERMINAL);
        }
    } else if (character >= ' ' && character <= '~'
               && terminal_length + 1 < sizeof(terminal_line)) {
        terminal_line[terminal_length++] = character;
        terminal_line[terminal_length] = '\0';
    } else {
        return false;
    }
    return true;
}

/* Focuses the nearest window from the focused one in an arrow direction. */
static void focus_direction(char direction) {
    if (z_count < 2) {
        return;
    }
    struct rect from = window_rect(z_order[z_count - 1]);
    int64_t from_x = from.x + from.width / 2;
    int64_t from_y = from.y + from.height / 2;
    enum window_kind best = WINDOW_COUNT;
    int64_t best_score = INT64_MAX;
    for (size_t i = 0; i + 1 < z_count; i++) {
        struct rect to = window_rect(z_order[i]);
        int64_t dx = to.x + to.width / 2 - from_x;
        int64_t dy = to.y + to.height / 2 - from_y;
        int64_t along = direction == KEY_LEFT ? -dx
                      : direction == KEY_RIGHT ? dx
                      : direction == KEY_UP ? -dy : dy;
        int64_t across = direction == KEY_LEFT || direction == KEY_RIGHT
                       ? dy : dx;
        if (along <= 0) {
            continue;
        }
        int64_t score = along + 2 * (across < 0 ? -across : across);
        if (score < best_score) {
            best_score = score;
            best = z_order[i];
        }
    }
    if (best != WINDOW_COUNT) {
        window_raise(best);
    }
}

#define RESIZE_KEY_STEP 40
#define SPLIT_KEY_STEP 50

/*
 * Super+Shift+arrow: Right/Down grow the focused window, Left/Up shrink it.
 * Floating windows change size; tiled ones move their split.
 */
static void resize_focused(char direction) {
    if (z_count == 0) {
        return;
    }
    enum window_kind kind = z_order[z_count - 1];
    bool grow = direction == KEY_RIGHT || direction == KEY_DOWN;
    if (windows[kind].maximized || windows[kind].fullscreen) {
        return;
    }
    if (!tiled_layout) {
        struct drag_state drag = {0};
        drag.kind = kind;
        drag.start = windows[kind].floating;
        int32_t step = grow ? RESIZE_KEY_STEP : -RESIZE_KEY_STEP;
        if (direction == KEY_LEFT || direction == KEY_RIGHT) {
            drag.edges = EDGE_RIGHT;
            (void)handle_resize(&drag, step, 0);
        } else {
            drag.edges = EDGE_BOTTOM;
            (void)handle_resize(&drag, 0, step);
        }
        return;
    }
    size_t index = 0;
    while (index < tile_count && tile_order[index] != kind) {
        index++;
    }
    if (index == tile_count || tile_count < 2) {
        return;
    }
    /* The last shown window has no split; it grows when the shown one
       before it shrinks. Minimized windows have no tile. */
    size_t split = index;
    bool larger = grow;
    if (tile_last(index)) {
        do {
            if (split == 0) {
                return;
            }
            split--;
        } while (tile_hidden(split));
        larger = !grow;
    }
    int ratio = split_ratio[split] + (larger ? SPLIT_KEY_STEP : -SPLIT_KEY_STEP);
    if (ratio < SPLIT_MIN) {
        ratio = SPLIT_MIN;
    }
    if (ratio > SPLIT_MAX) {
        ratio = SPLIT_MAX;
    }
    split_ratio[split] = (uint16_t)ratio;
}

/* Super+key shortcuts, Hyprland style. */
static enum desktop_result handle_super_key(char character) {
    start_menu_open = false;
    taskbar_menu_open = false;
    switch (character) {
    case 'i':
    case 'I':
        settings_open();
        break;
    case 'n':
    case 'N':
        center_show(!center_open);
        break;
    case KEY_LEFT:
    case KEY_RIGHT:
    case KEY_UP:
    case KEY_DOWN:
        if (keyboard_last_shift()) {
            resize_focused(character);
        } else {
            focus_direction(character);
        }
        break;
    case 'q':
    case 'Q':
        if (z_count != 0) {
            window_close_request(z_order[z_count - 1]);
        }
        break;
    case 'f':
    case 'F':
        if (z_count != 0) {
            window_toggle_maximize(z_order[z_count - 1]);
        }
        break;
    case 'm':
    case 'M':
        if (z_count != 0) {
            window_minimize(z_order[z_count - 1]);
        }
        break;
    case '\n':
        window_open(WINDOW_TERMINAL);
        break;
    case 'e':
    case 'E':
        window_open(WINDOW_FILES);
        break;
    case 't':
    case 'T':
    case 'v':
    case 'V':
        layout_toggle();
        break;
    case '\t':
        if (z_count > 1) {
            window_raise(z_order[0]);
        }
        break;
    default:
        break;
    }
    return DESKTOP_CONTINUE;
}

static enum desktop_result handle_key(char character, bool super) {
    if (protected_active) {
        if (!super) {
            protected_key(character);
        }
        return DESKTOP_CONTINUE;
    }
    if (login_active) {
        if (!super) {
            login_key(character);
        }
        return DESKTOP_CONTINUE;
    }
    if (super) {
        return handle_super_key(character);
    }
    if (character == KEY_SUPER) {
        start_menu_open = !start_menu_open;
        menu_selection = 0;
        programs_open = false;
        taskbar_menu_open = false;
        return DESKTOP_CONTINUE;
    }
    if (character == KEY_ESCAPE && keyboard_last_ctrl()
        && keyboard_last_shift()) {
        start_menu_open = false;
        taskbar_menu_open = false;
        tasks_open();
        return DESKTOP_CONTINUE;
    }
    if (taskbar_menu_open) {
        taskbar_menu_key(character);
        return DESKTOP_CONTINUE;
    }
    if (center_open && !start_menu_open) {
        center_key(character);
        return DESKTOP_CONTINUE;
    }
    if (start_menu_open) {
        if (programs_key(character)) {
            return DESKTOP_CONTINUE;
        }
        bool on_programs = menu_action_at(menu_selection) == MENU_PROGRAMS;
        if (character == KEY_UP) {
            programs_open = false;
            menu_selection = (menu_selection + menu_visible_count() - 1)
                           % menu_visible_count();
        } else if (character == KEY_DOWN) {
            programs_open = false;
            menu_selection = (menu_selection + 1) % menu_visible_count();
        } else if (on_programs && (character == '\n'
                                   || character == KEY_RIGHT)) {
            programs_show(true);
        } else if (character == '\n') {
            return menu_activate(menu_action_at(menu_selection));
        } else if (character == KEY_ESCAPE) {
            start_menu_open = false;
        }
        return DESKTOP_CONTINUE;
    }
    if (z_count != 0 && z_order[z_count - 1] == WINDOW_TERMINAL) {
        (void)terminal_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_FILES) {
        files_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_EDITOR) {
        editor_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_INSTALLER) {
        installer_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_TASKS) {
        tasks_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_SECURITY) {
        security_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_STORE) {
        store_key(character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_IMAGE) {
        viewer_key(character);
    } else if (z_count != 0 && window_is_app(z_order[z_count - 1])) {
        app_key(z_order[z_count - 1] - WINDOW_APP, character);
    } else if (z_count != 0 && z_order[z_count - 1] == WINDOW_SETTINGS) {
        settings_key(content_rect(window_rect(WINDOW_SETTINGS)), character);
    }
    return DESKTOP_CONTINUE;
}

/* Right click: raises the window under the pointer; Files gets a menu,
   and so does the taskbar. */
static void handle_right_press(int32_t x, int32_t y) {
    if (protected_active || login_active) {
        return;
    }
    start_menu_open = false;
    files_menu_open = false;
    taskbar_menu_open = false;
    if (taskbar_shown() && rect_contains(taskbar_rect(), x, y)) {
        taskbar_menu_open = true;
        taskbar_menu_selection = 0;
        taskbar_menu_x = x;
        taskbar_menu_y = y;
        return;
    }
    enum window_kind kind = window_at(x, y);
    if (kind == WINDOW_COUNT) {
        return;
    }
    window_raise(kind);
    struct rect frame = window_rect(kind);
    struct rect content = content_rect(frame);
    if (kind == WINDOW_FILES && rect_contains(content, x, y)) {
        files_context(content, x, y);
    } else if (window_is_app(kind)) {
        app_mouse_press(kind - WINDOW_APP, x, y, 2);
    }
}


/* ------------------------------------------------------- program windows */

/*
 * Programs run on scheduler tasks of their own (app jobs, below), next to
 * the desktop and to each other. Their system calls reach the desktop
 * through the desktop_app_* functions and the Terminal's output and input
 * queues, all of which run on the program's task. The desktop task is
 * never preempted in the middle of a pass of its loop (see
 * scheduler_set_kernel_preemption), so those calls only ever find it
 * asleep between two passes. They fill in mailboxes (a window's pixels,
 * its event queue, the Terminal's queues) and wait; the next pass
 * (apps_poll) opens and closes windows and redraws.
 *
 * Each program may have one window, and APP_WINDOW_COUNT can be open at
 * once. A program draws into its own memory and presents it; the kernel
 * copies the pixels into the window's surface, shown at its top left.
 * A surface starts at the screen's size and grows (a new allocation) when
 * a program presents more than that, e.g. after the host enlarged the
 * screen; the contiguous allocator cannot free, so each slot keeps its
 * largest surface for later programs.
 */
#define APP_EVENT_CAPACITY 64
#define APP_EVENT_KEY 1
#define APP_EVENT_MOUSE_DOWN 2
#define APP_EVENT_MOUSE_UP 3
#define APP_EVENT_MOUSE_MOVE 4
#define APP_EVENT_RESIZE 5
#define APP_EVENT_CLOSE 6
#define APP_EVENT_WHEEL 7 /* x, y; key = signed notches, positive = up */
/* Key pressed (button 1) or released (button 0): key = set-1 scan code,
   0x80 added after 0xe0. Only for windows with DESKTOP_APP_KEY_STATE. */
#define APP_EVENT_KEY_STATE 8
/* After its window closes a program has this long to exit (3 s). */
#define APP_CLOSE_GRACE_TICKS 300
/* Waiting programs look at least this often whether they were ended. */
#define APP_WAIT_RECHECK_TICKS 10
/* Widest screen a full-screen picture is scaled up to. */
#define APP_SCALE_MAX_WIDTH 8192

struct app_window {
    uint64_t owner;        /* process ID; 0: the slot is free */
    bool open_pending;     /* created; the desktop opens it next pass */
    bool opened;
    bool closed;           /* the user closed it */
    bool close_sent;       /* the program got its CLOSE event */
    volatile bool owner_exited;
    bool dirty;            /* new pixels to show */
    bool waiting;          /* the program waits for an event */
    uint64_t close_tick;
    bool ask_unread;       /* an ASK_CLOSE request the program has not read */
    uint64_t ask_tick;
    uint32_t requested_width;
    uint32_t requested_height;
    uint32_t *surface;     /* kept for the slot's next program */
    uint32_t surface_width;  /* surface size; also its row stride */
    uint32_t surface_height;
    uint32_t width;        /* presented size */
    uint32_t height;
    char title[32];
    struct desktop_app_event events[APP_EVENT_CAPACITY];
    size_t event_head;
    size_t event_count;
    uint32_t buttons_down;
    int32_t mouse_x;
    int32_t mouse_y;
    int64_t reported_width;
    int64_t reported_height;
    uint32_t options;      /* DESKTOP_APP_* */
    volatile bool resize_pending; /* requested_* changed by the program */
    uint32_t keys_down[8]; /* key-state presses sent, by key number */
};

static struct app_window app_windows[APP_WINDOW_COUNT];

static const char *app_window_title(size_t slot) {
    return app_windows[slot].title[0] != '\0' ? app_windows[slot].title
                                              : "PROGRAM";
}

static bool app_window_live(size_t slot) {
    const struct app_window *window = &app_windows[slot];
    return window->owner != 0 && window->opened && !window->closed
        && !window->owner_exited && windows[WINDOW_APP + slot].open;
}

static struct app_window *app_window_of(uint64_t owner) {
    if (owner == 0) {
        return NULL;
    }
    for (size_t i = 0; i < APP_WINDOW_COUNT; i++) {
        if (app_windows[i].owner == owner && !app_windows[i].owner_exited) {
            return &app_windows[i];
        }
    }
    return NULL;
}

static void app_push(size_t slot, const struct desktop_app_event *event) {
    struct app_window *window = &app_windows[slot];
    if (!app_window_live(slot)) {
        return;
    }
    if (event->type == APP_EVENT_MOUSE_MOVE && window->event_count != 0) {
        struct desktop_app_event *last = &window->events[
            (window->event_head + window->event_count - 1)
            % APP_EVENT_CAPACITY];
        if (last->type == APP_EVENT_MOUSE_MOVE) {
            *last = *event;
            return;
        }
    }
    if (window->event_count == APP_EVENT_CAPACITY) {
        return; /* the program is not keeping up; drop the newest */
    }
    window->events[(window->event_head + window->event_count)
                   % APP_EVENT_CAPACITY] = *event;
    window->event_count++;
    scheduler_wake_event(window);
}

static struct rect app_content(size_t slot) {
    return content_rect(window_rect(WINDOW_APP + slot));
}

/*
 * Where the program's picture appears. Normally at the content's top left
 * at its own size. A full-screen window whose picture is smaller than the
 * screen (a game that keeps its size) shows it scaled up, as large as
 * fits with its shape kept, centred.
 */
static struct rect app_view(size_t slot) {
    const struct app_window *window = &app_windows[slot];
    struct rect area = app_content(slot);
    int64_t width = window->width;
    int64_t height = window->height;
    if (!windows[WINDOW_APP + slot].fullscreen || width == 0 || height == 0
        || (width >= area.width && height >= area.height)) {
        return (struct rect){area.x, area.y, width, height};
    }
    struct rect view = area;
    if (area.width * height <= area.height * width) {
        view.height = height * area.width / width;
    } else {
        view.width = width * area.height / height;
    }
    if (view.width == width && view.height == height) {
        return (struct rect){area.x, area.y, width, height};
    }
    view.x = area.x + (area.width - view.width) / 2;
    view.y = area.y + (area.height - view.height) / 2;
    return view;
}

/* A screen point in the program's pixels (through any scaling). */
static void app_local(size_t slot, int32_t x, int32_t y,
                      int32_t *local_x, int32_t *local_y) {
    const struct app_window *window = &app_windows[slot];
    struct rect view = app_view(slot);
    if ((view.width == (int64_t)window->width
         && view.height == (int64_t)window->height)
        || view.width <= 0 || view.height <= 0) {
        *local_x = x - (int32_t)view.x;
        *local_y = y - (int32_t)view.y;
        return;
    }
    int64_t dx = x - view.x;
    int64_t dy = y - view.y;
    dx = dx < 0 ? 0 : dx >= view.width ? view.width - 1 : dx;
    dy = dy < 0 ? 0 : dy >= view.height ? view.height - 1 : dy;
    *local_x = (int32_t)(dx * (int64_t)window->width / view.width);
    *local_y = (int32_t)(dy * (int64_t)window->height / view.height);
}

static void app_key(size_t slot, char character) {
    /* For keys, buttons holds the modifiers: 1 Ctrl, 2 Shift. */
    struct desktop_app_event event = {
        .type = APP_EVENT_KEY, .key = (uint8_t)character,
        .buttons = (keyboard_last_ctrl() ? 1u : 0u)
                 | (keyboard_last_shift() ? 2u : 0u),
    };
    app_push(slot, &event);
}

/* A press goes to the window in front; a release goes to every window that
   got the press, so no key stays down after the focus moved. */
static void app_key_state(int top_slot, uint8_t key, bool pressed) {
    uint32_t bit = 1u << (key & 31);
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        struct app_window *window = &app_windows[slot];
        if ((window->options & DESKTOP_APP_KEY_STATE) == 0) {
            continue;
        }
        bool held = (window->keys_down[key >> 5] & bit) != 0;
        if (pressed ? (int)slot != top_slot : !held) {
            continue;
        }
        if (pressed) {
            window->keys_down[key >> 5] |= bit;
        } else {
            window->keys_down[key >> 5] &= ~bit;
        }
        struct desktop_app_event event = {
            .type = APP_EVENT_KEY_STATE, .key = key,
            .button = pressed ? 1u : 0u,
            .buttons = (keyboard_ctrl_held() ? 1u : 0u)
                     | (keyboard_shift_held() ? 2u : 0u),
        };
        app_push(slot, &event);
    }
}

static void app_mouse_press(size_t slot, int32_t x, int32_t y,
                            uint32_t button) {
    struct app_window *window = &app_windows[slot];
    struct rect area = app_content(slot);
    if (!app_window_live(slot) || !rect_contains(area, x, y)) {
        return;
    }
    window->buttons_down |= button;
    app_local(slot, x, y, &window->mouse_x, &window->mouse_y);
    struct desktop_app_event event = {
        .type = APP_EVENT_MOUSE_DOWN, .x = window->mouse_x,
        .y = window->mouse_y, .button = button,
        .buttons = window->buttons_down,
    };
    app_push(slot, &event);
}

/* Releases and movement; presses come from handle_press. */
static void app_mouse_update(size_t slot, int32_t x, int32_t y,
                             uint8_t buttons) {
    struct app_window *window = &app_windows[slot];
    if (!app_window_live(slot)) {
        window->buttons_down = 0;
        return;
    }
    struct rect area = app_content(slot);
    int32_t local_x;
    int32_t local_y;
    app_local(slot, x, y, &local_x, &local_y);
    for (uint32_t button = 1; button <= 2; button <<= 1) {
        if ((window->buttons_down & button) != 0 && (buttons & button) == 0) {
            window->buttons_down &= ~button;
            struct desktop_app_event event = {
                .type = APP_EVENT_MOUSE_UP, .x = local_x, .y = local_y,
                .button = button, .buttons = window->buttons_down,
            };
            app_push(slot, &event);
        }
    }
    enum window_kind kind = WINDOW_APP + slot;
    bool hovering = window_focused(kind) && rect_contains(area, x, y)
        && window_at(x, y) == kind;
    if ((window->buttons_down != 0 || hovering)
        && (local_x != window->mouse_x || local_y != window->mouse_y)) {
        window->mouse_x = local_x;
        window->mouse_y = local_y;
        struct desktop_app_event event = {
            .type = APP_EVENT_MOUSE_MOVE, .x = local_x, .y = local_y,
            .buttons = window->buttons_down,
        };
        app_push(slot, &event);
    }
}

static void app_wheel(size_t slot, int32_t x, int32_t y, int32_t notches) {
    struct app_window *window = &app_windows[slot];
    struct rect area = app_content(slot);
    if (!app_window_live(slot) || !rect_contains(area, x, y)) {
        return;
    }
    int32_t local_x;
    int32_t local_y;
    app_local(slot, x, y, &local_x, &local_y);
    struct desktop_app_event event = {
        .type = APP_EVENT_WHEEL, .key = (uint32_t)notches,
        .x = local_x, .y = local_y,
        .buttons = window->buttons_down,
    };
    app_push(slot, &event);
}

static void apps_mouse_update(int32_t x, int32_t y, uint8_t buttons) {
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        app_mouse_update(slot, x, y, buttons);
    }
}

/* Tells a program when its content area changes size. */
static void app_check_resize(size_t slot) {
    struct app_window *window = &app_windows[slot];
    if (!app_window_live(slot) || windows[WINDOW_APP + slot].minimized) {
        return;
    }
    struct rect area = app_content(slot);
    int64_t width = area.width < 0 ? 0 : area.width;
    int64_t height = area.height < 0 ? 0 : area.height;
    if (width != window->reported_width || height != window->reported_height) {
        window->reported_width = width;
        window->reported_height = height;
        struct desktop_app_event event = {
            .type = APP_EVENT_RESIZE,
            .width = (uint32_t)width, .height = (uint32_t)height,
        };
        app_push(slot, &event);
    }
}

/* Applies the programs' full-screen requests (set from their system
   calls) on the desktop's pass. Returns true when one changed. */
static bool apps_sync_fullscreen(void) {
    bool changed = false;
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        struct window *frame = &windows[WINDOW_APP + slot];
        bool wanted = frame->open && app_window_live(slot)
            && (app_windows[slot].options & DESKTOP_APP_FULLSCREEN) != 0;
        if (frame->fullscreen != wanted) {
            frame->fullscreen = wanted;
            changed = true;
            if (wanted) {
                /* Entering full screen brings the game to the front. */
                window_raise(WINDOW_APP + slot);
            }
        }
    }
    return changed;
}

/* Applies the programs' size requests (set from their system calls) on the
   desktop's pass: the floating frame takes the asked content size, as far
   as the work area allows, and stays where it was if it fits. Maximized,
   full-screen and tiled windows keep their place; the floating size is
   used once they are restored. Either way the program hears its real size
   again. Returns true when one changed. */
static bool apps_sync_resize(void) {
    bool changed = false;
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        struct app_window *window = &app_windows[slot];
        if (!window->resize_pending || !window->opened) {
            continue;
        }
        window->resize_pending = false;
        if (!app_window_live(slot)) {
            continue;
        }
        struct window *frame = &windows[WINDOW_APP + slot];
        struct rect area = workspace_area();
        int64_t width = (int64_t)window->requested_width + 2 * BORDER;
        int64_t height = (int64_t)window->requested_height + 2 * BORDER
            + TITLE_HEIGHT;
        if (width > area.width) {
            width = area.width;
        }
        if (height > area.height) {
            height = area.height;
        }
        int64_t x = frame->floating.x;
        int64_t y = frame->floating.y;
        if (x + width > area.x + area.width) {
            x = area.x + area.width - width;
        }
        if (y + height > area.y + area.height) {
            y = area.y + area.height - height;
        }
        if (x < area.x) {
            x = area.x;
        }
        if (y < area.y) {
            y = area.y;
        }
        frame->floating = (struct rect){x, y, width, height};
        /* Report the size even when it did not change, so a program that
           asked for more than fits learns what it got. */
        window->reported_width = -1;
        changed = true;
    }
    return changed;
}

static bool apps_check_resize(void) {
    bool changed = apps_sync_fullscreen();
    changed |= apps_sync_resize();
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        app_check_resize(slot);
    }
    return changed;
}

static void draw_app(size_t slot, struct rect area) {
    const struct app_window *window = &app_windows[slot];
    fill(area, 12, 16, 26);
    if (window->surface == NULL || window->width == 0
        || window->height == 0) {
        return;
    }
    struct rect view = app_view(slot);
    if (view.width != (int64_t)window->width
        || view.height != (int64_t)window->height) {
        /* Full screen, scaled up: nearest pixel, one screen row at a
           time; the bars around it stay black. */
        fill(area, 0, 0, 0);
        static uint32_t scaled_row[APP_SCALE_MAX_WIDTH];
        if (view.width > APP_SCALE_MAX_WIDTH) {
            return;
        }
        int64_t last_source = -1;
        for (int64_t row = 0; row < view.height; row++) {
            int64_t source = row * (int64_t)window->height / view.height;
            if (source != last_source) {
                const uint32_t *line = window->surface
                    + source * window->surface_width;
                for (int64_t column = 0; column < view.width; column++) {
                    scaled_row[column] = line[column
                        * (int64_t)window->width / view.width];
                }
                last_source = source;
            }
            console_draw_pixels((uint64_t)view.x, (uint64_t)(view.y + row),
                                (uint64_t)view.width, 1, scaled_row,
                                (uint64_t)view.width);
        }
        return;
    }
    int64_t skip_x = area.x < 0 ? -area.x : 0;
    int64_t skip_y = area.y < 0 ? -area.y : 0;
    int64_t width = (int64_t)window->width < area.width
        ? (int64_t)window->width : area.width;
    int64_t height = (int64_t)window->height < area.height
        ? (int64_t)window->height : area.height;
    if (width <= skip_x || height <= skip_y) {
        return;
    }
    console_draw_pixels((uint64_t)(area.x + skip_x),
                        (uint64_t)(area.y + skip_y),
                        (uint64_t)(width - skip_x),
                        (uint64_t)(height - skip_y),
                        window->surface + skip_y * window->surface_width
                            + skip_x,
                        window->surface_width);
}

/* The window went away (close button, Super+Q): the program gets CLOSE,
   and is ended if it has not exited after APP_CLOSE_GRACE_TICKS. */
static void app_window_closed(size_t slot) {
    struct app_window *window = &app_windows[slot];
    if (window->owner != 0 && !window->closed) {
        window->closed = true;
        window->close_tick = timer_ticks();
        window->event_count = 0;
        window->buttons_down = 0;
        scheduler_wake_event(window);
    }
}

/* The user asked to close a window (close button, Super+Q). A program
   with DESKTOP_APP_ASK_CLOSE gets a CLOSE event and keeps its window; it
   exits by itself, perhaps after asking about unsaved work. If it has not
   read an earlier request for APP_CLOSE_GRACE_TICKS, it is not
   responding, and the window closes as usual. */
static void window_close_request(enum window_kind kind) {
    if (window_is_app(kind)) {
        size_t slot = kind - WINDOW_APP;
        struct app_window *window = &app_windows[slot];
        if ((window->options & DESKTOP_APP_ASK_CLOSE) != 0
            && app_window_live(slot)) {
            uint64_t now = timer_ticks();
            if (!window->ask_unread) {
                window->ask_unread = true;
                window->ask_tick = now;
                struct desktop_app_event event = {.type = APP_EVENT_CLOSE};
                app_push(slot, &event);
                return;
            }
            if (now - window->ask_tick <= APP_CLOSE_GRACE_TICKS) {
                return; /* asked a moment ago */
            }
        }
    }
    window_close(kind);
}

/* Frees a slot whose program has ended. */
static void app_window_release(size_t slot) {
    struct app_window *window = &app_windows[slot];
    if (windows[WINDOW_APP + slot].open) {
        window_close(WINDOW_APP + slot);
    }
    uint32_t *surface = window->surface;
    uint32_t surface_width = window->surface_width;
    uint32_t surface_height = window->surface_height;
    *window = (struct app_window){0};
    window->surface = surface;
    window->surface_width = surface_width;
    window->surface_height = surface_height;
}

/*
 * Makes the slot's surface at least width x height (never larger than the
 * screen). On failure the old surface stays; false if there is none.
 */
static bool app_surface_fit(struct app_window *window, uint32_t width,
                            uint32_t height) {
    if (width > (uint32_t)screen_width()) {
        width = (uint32_t)screen_width();
    }
    if (height > (uint32_t)screen_height()) {
        height = (uint32_t)screen_height();
    }
    if (window->surface != NULL && width <= window->surface_width
        && height <= window->surface_height) {
        return true;
    }
    if (window->surface != NULL) {
        /* Grow in both directions so one enlargement is enough. */
        if (width < window->surface_width) {
            width = window->surface_width;
        }
        if (height < window->surface_height) {
            height = window->surface_height;
        }
    }
    uint64_t bytes = (uint64_t)width * height * sizeof(uint32_t);
    uint64_t physical = physical_pages_alloc_contiguous((bytes + 4095) / 4096);
    if (physical == 0) {
        return window->surface != NULL;
    }
    uint32_t *surface = physical_page_to_hhdm(physical);
    /* Keep what is shown until the program presents again. */
    for (uint32_t row = 0; row < window->surface_height && row < height;
         row++) {
        for (uint32_t column = 0; column < window->surface_width; column++) {
            surface[(uint64_t)row * width + column] =
                window->surface[(uint64_t)row * window->surface_width
                                + column];
        }
    }
    window->surface = surface;
    window->surface_width = width;
    window->surface_height = height;
    return true;
}

/* The desktop's pass: opens a newly created window. */
static void app_window_open(size_t slot) {
    struct app_window *window = &app_windows[slot];
    enum window_kind kind = WINDOW_APP + slot;
    window->open_pending = false;
    window_open(kind);
    struct rect area = workspace_area();
    int64_t frame_width = (int64_t)window->requested_width + 2 * BORDER;
    int64_t frame_height = (int64_t)window->requested_height + 2 * BORDER
        + TITLE_HEIGHT;
    if (frame_width > area.width) {
        frame_width = area.width;
    }
    if (frame_height > area.height) {
        frame_height = area.height;
    }
    /* Centred, each slot a little further down and right. */
    int64_t offset = 30 * (int64_t)slot;
    int64_t x = area.x + (area.width - frame_width) / 2 + offset;
    int64_t y = area.y + (area.height - frame_height) / 2 + offset;
    if (x + frame_width > area.x + area.width) {
        x = area.x + area.width - frame_width;
    }
    if (y + frame_height > area.y + area.height) {
        y = area.y + area.height - frame_height;
    }
    windows[kind].floating = (struct rect){x, y, frame_width, frame_height};
    window->opened = true;
    app_check_resize(slot);
    scheduler_wake_event(window);
}

int64_t desktop_app_window_create(uint64_t owner, const char *title,
                                  size_t title_length, uint32_t width,
                                  uint32_t height) {
    if (!desktop_active || login_active) {
        return -19; /* ENODEV: no desktop (kernel shell) */
    }
    if (owner == 0 || app_window_of(owner) != NULL) {
        return -16; /* EBUSY: one window per program */
    }
    size_t slot = 0;
    while (slot < APP_WINDOW_COUNT && app_windows[slot].owner != 0) {
        slot++;
    }
    if (slot == APP_WINDOW_COUNT) {
        return -16; /* EBUSY: every window slot is taken */
    }
    struct app_window *window = &app_windows[slot];
    if (!app_surface_fit(window, (uint32_t)screen_width(),
                         (uint32_t)screen_height())) {
        return -12; /* ENOMEM */
    }
    app_job_window_created(owner);
    uint32_t *surface = window->surface;
    uint32_t surface_width = window->surface_width;
    uint32_t surface_height = window->surface_height;
    *window = (struct app_window){
        .owner = owner,
        .surface = surface,
        .surface_width = surface_width,
        .surface_height = surface_height,
        .requested_width = width == 0 ? 320 : width > surface_width
            ? surface_width : width,
        .requested_height = height == 0 ? 240 : height > surface_height
            ? surface_height : height,
        .mouse_x = -1,
        .mouse_y = -1,
        .reported_width = -1,
        .reported_height = -1,
    };
    size_t used = 0;
    for (size_t i = 0; i < title_length && used + 1 < sizeof(window->title);
         i++) {
        char c = title[i];
        if (c >= ' ' && c <= '~') {
            window->title[used++] = c;
        }
    }
    window->title[used] = '\0';
    window->open_pending = true;
    /* The desktop opens it on its next pass. */
    while (!window->opened) {
        if (user_current_killed() || !desktop_active
            || window->owner != owner) {
            return -4; /* EINTR */
        }
        (void)scheduler_block_current_until_locked(
            window, timer_ticks() + APP_WAIT_RECHECK_TICKS);
    }
    return 0;
}

int64_t desktop_app_window_present(uint64_t owner, const uint32_t *pixels,
                                   uint32_t width, uint32_t height,
                                   uint32_t stride) {
    struct app_window *window = app_window_of(owner);
    if (window == NULL) {
        return -9; /* EBADF: no window */
    }
    if (window->closed || window->surface == NULL) {
        return 0;
    }
    (void)app_surface_fit(window, width, height);
    uint32_t copy_width = width > window->surface_width
        ? window->surface_width : width;
    uint32_t copy_height = height > window->surface_height
        ? window->surface_height : height;
    for (uint32_t row = 0; row < copy_height; row++) {
        const uint32_t *source = pixels + (uint64_t)row * stride;
        uint32_t *target = window->surface
            + (uint64_t)row * window->surface_width;
        for (uint32_t column = 0; column < copy_width; column++) {
            target[column] = source[column];
        }
    }
    window->width = copy_width;
    window->height = copy_height;
    window->dirty = true;
    return 0;
}

uint64_t desktop_app_window_size(uint64_t owner) {
    struct app_window *window = app_window_of(owner);
    if (window == NULL || !app_window_live((size_t)(window - app_windows))
        || window->reported_width < 0 || window->reported_height < 0) {
        return 0;
    }
    return (uint64_t)window->reported_width << 32
        | (uint64_t)window->reported_height;
}

uint64_t desktop_screen_size(void) {
    int64_t width = screen_width();
    int64_t height = screen_height();
    if (width <= 0 || height <= 0) {
        return 0;
    }
    return (uint64_t)width << 32 | (uint64_t)height;
}

static bool front_window_quiet(void) {
    if (z_count == 0 || !window_is_app(z_order[z_count - 1])) {
        return false;
    }
    const struct app_window *window =
        &app_windows[z_order[z_count - 1] - WINDOW_APP];
    return window->owner != 0
        && (window->options & DESKTOP_APP_QUIET) != 0;
}

int64_t desktop_app_window_resize(uint64_t owner, uint32_t width,
                                  uint32_t height) {
    struct app_window *window = app_window_of(owner);
    if (window == NULL) {
        return -9;
    }
    if (width == 0 || height == 0 || width > APP_SCALE_MAX_WIDTH
        || height > APP_SCALE_MAX_WIDTH) {
        return -22;
    }
    window->requested_width = width;
    window->requested_height = height;
    window->resize_pending = true;
    return 0;
}

int64_t desktop_app_window_title(uint64_t owner, const char *title,
                                 size_t title_length) {
    struct app_window *window = app_window_of(owner);
    if (window == NULL) {
        return -9;
    }
    /* The desktop may draw the title meanwhile: the last byte stays 0,
       so it always reads a terminated string. */
    size_t used = 0;
    for (size_t i = 0; i < title_length && used + 1 < sizeof(window->title);
         i++) {
        char c = title[i];
        if (c >= ' ' && c <= '~') {
            window->title[used++] = c;
        }
    }
    for (size_t i = used; i < sizeof(window->title); i++) {
        window->title[i] = '\0';
    }
    window->dirty = true; /* the frame and the taskbar show it */
    return 0;
}

int64_t desktop_app_window_options(uint64_t owner, uint32_t options) {
    struct app_window *window = app_window_of(owner);
    if (window == NULL) {
        return -9;
    }
    if ((options & ~(uint32_t)(DESKTOP_APP_KEY_STATE | DESKTOP_APP_QUIET
                               | DESKTOP_APP_FULLSCREEN
                               | DESKTOP_APP_ASK_CLOSE)) != 0) {
        return -22;
    }
    window->options = options;
    if ((options & DESKTOP_APP_KEY_STATE) == 0) {
        for (size_t i = 0; i < 8; i++) {
            window->keys_down[i] = 0;
        }
    }
    return 0;
}

int64_t desktop_app_window_event(uint64_t owner,
                                 struct desktop_app_event *event,
                                 int64_t timeout_ms, bool *terminate) {
    *terminate = false;
    struct app_window *window = app_window_of(owner);
    if (window == NULL) {
        return -9;
    }
    if (window->waiting) {
        return -16; /* another thread of the program is already waiting */
    }
    uint64_t deadline = timeout_ms > 0
        ? timer_ticks() + ((uint64_t)timeout_ms + 9) / 10 : 0;
    window->waiting = true;
    int64_t result = 0;
    for (;;) {
        if (user_current_killed()) {
            break; /* the system call return ends the program */
        }
        if (window->closed) {
            if (window->close_sent) {
                /* Asked to close and still waiting: end it. */
                *terminate = true;
                break;
            }
            window->close_sent = true;
            *event = (struct desktop_app_event){.type = APP_EVENT_CLOSE};
            result = 1;
            break;
        }
        if (window->event_count != 0) {
            window->ask_unread = false; /* it reads its events */
            *event = window->events[window->event_head];
            window->event_head = (window->event_head + 1) % APP_EVENT_CAPACITY;
            window->event_count--;
            result = 1;
            break;
        }
        uint64_t now = timer_ticks();
        if (timeout_ms == 0 || (timeout_ms > 0 && now >= deadline)) {
            break;
        }
        uint64_t wake = now + APP_WAIT_RECHECK_TICKS;
        if (timeout_ms > 0 && deadline < wake) {
            wake = deadline;
        }
        (void)scheduler_block_current_until_locked(window, wake);
    }
    window->waiting = false;
    return result;
}

static int64_t desktop_app_file_request(
    uint64_t owner, const char *name,
    const struct permission_identity *identity, const char *suggested,
    char *path, size_t capacity) {
    if (owner == 0 || name == NULL || identity == NULL || path == NULL) {
        return -22;
    }
    if (!desktop_active || login_active) {
        return -38;
    }
    if (files_picker.owner != 0) {
        return -16;
    }
    files_picker.owner = owner;
    files_picker.result = 0;
    files_picker.open_pending = true;
    files_picker.save = suggested != NULL;
    files_picker.start_folder[0] = '\0';
    if (suggested != NULL) {
        /* "/folder/name" starts in that folder with that name. */
        size_t slash = (size_t)-1;
        for (size_t i = 0; suggested[i] != '\0'; i++) {
            if (suggested[i] == '/') {
                slash = i;
            }
        }
        if (slash != (size_t)-1 && slash != 0 && suggested[0] == '/'
            && slash < sizeof(files_picker.start_folder)) {
            for (size_t i = 0; i < slash; i++) {
                files_picker.start_folder[i] = suggested[i];
            }
            files_picker.start_folder[slash] = '\0';
        }
        files_save_name_set(slash != (size_t)-1 ? suggested + slash + 1
                                                : suggested);
    } else {
        files_save_name_set("");
    }
    files_picker.path[0] = '\0';
    files_picker.identity = *identity;
    text_copy(files_picker.name, sizeof(files_picker.name), name);
    while (files_picker.result == 0) {
        if (user_current_killed() || !desktop_active) {
            files_picker_cancel();
            break;
        }
        (void)scheduler_block_current_until_locked(
            &files_picker, timer_ticks() + APP_WAIT_RECHECK_TICKS);
    }
    int64_t result = -125;
    if (files_picker.result == 1 && !user_current_killed()) {
        size_t length = text_length(files_picker.path);
        if (length + 1 > capacity) {
            result = -36;
        } else {
            for (size_t i = 0; i <= length; i++) {
                path[i] = files_picker.path[i];
            }
            result = (int64_t)length;
        }
    }
    files_picker.finished_owner = files_picker.owner;
    files_picker.owner = 0;
    files_picker.result = 0;
    files_picker.open_pending = false;
    files_picker.save = false;
    files_picker.finished = true;
    return result;
}

int64_t desktop_app_pick_file(uint64_t owner, const char *name,
                              const struct permission_identity *identity,
                              char *path, size_t capacity) {
    return desktop_app_file_request(owner, name, identity, NULL, path,
                                    capacity);
}

int64_t desktop_app_save_file(uint64_t owner, const char *name,
                              const struct permission_identity *identity,
                              const char *suggested, char *path,
                              size_t capacity) {
    if (suggested == NULL) {
        return -22;
    }
    return desktop_app_file_request(owner, name, identity, suggested, path,
                                    capacity);
}

int64_t desktop_app_ask_permission(uint64_t owner, const char *name,
                                   uint32_t capability) {
    if (owner == 0 || name == NULL || capability == 0) {
        return -22;
    }
    if (!desktop_active || login_active) {
        return -38;
    }
    if (app_permission.owner != 0) {
        return -16;
    }
    app_permission.owner = owner;
    app_permission.capability = capability;
    app_permission.result = 0;
    app_permission.open_pending = true;
    text_copy(app_permission.name, sizeof(app_permission.name), name);
    while (app_permission.result == 0 && !user_current_killed()
           && desktop_active) {
        (void)scheduler_block_current_until_locked(
            &app_permission, timer_ticks() + APP_WAIT_RECHECK_TICKS);
    }
    int result = app_permission.result;
    if (result == 0) {
        /* Ending, or the desktop is going away: apps_poll closes the
           panel and frees the slot. Nothing is decided. */
        app_permission.withdrawn = true;
        return user_current_killed() ? -4 : -38;
    }
    app_permission.owner = 0;
    app_permission.open_pending = false;
    return result == 1 ? 1 : 0;
}

void desktop_app_process_exited(uint64_t process_id) {
    for (size_t i = 0; i < APP_WINDOW_COUNT; i++) {
        if (process_id != 0 && app_windows[i].owner == process_id) {
            app_windows[i].owner_exited = true;
        }
    }
}

/*
 * Standard output and error of every program go to the Terminal, through
 * this queue: a program waits while it is full, and the desktop empties it
 * on each pass.
 */
#define APP_OUTPUT_CAPACITY 4096
static char app_output[APP_OUTPUT_CAPACITY];
static size_t app_output_head;
static size_t app_output_count;
/* Output from a program without a window brings up the Terminal, if the
   program was started there (app_job_output). */
static bool app_output_windowless;
/* A program started elsewhere waits for typed input: bring up the
   Terminal with what it wrote so far (app_terminal_show). */
static struct app_job *app_terminal_wanted;
/* The updater run by Settings > UPDATES writes to that page instead. */
#define UPDATES_OUTPUT_CAPACITY 2048
static char updates_output[UPDATES_OUTPUT_CAPACITY];
static size_t updates_output_head;
static size_t updates_output_count;
static bool app_current_is_updater(void);
static bool app_current_has_origin(enum app_origin origin);
static void updates_feed(char character);
static void store_feed(char character);
static void store_finished(bool started, uint64_t exit_status);
/* The same for /bin/pkg run by the OPOS Store window. */
static char store_output[UPDATES_OUTPUT_CAPACITY];
static size_t store_output_head;
static size_t store_output_count;

static void store_output_sink(const char *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        while (store_output_count == UPDATES_OUTPUT_CAPACITY) {
            if (user_current_killed() || !desktop_active) {
                return;
            }
            (void)scheduler_sleep_until(timer_ticks() + 1);
        }
        store_output[(store_output_head + store_output_count)
                     % UPDATES_OUTPUT_CAPACITY] = data[i];
        store_output_count++;
    }
}

static void store_output_drain(void) {
    while (store_output_count != 0) {
        store_feed(store_output[store_output_head]);
        store_output_head = (store_output_head + 1) % UPDATES_OUTPUT_CAPACITY;
        store_output_count--;
    }
}

static void updates_output_sink(const char *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        while (updates_output_count == UPDATES_OUTPUT_CAPACITY) {
            if (user_current_killed() || !desktop_active) {
                return;
            }
            (void)scheduler_sleep_until(timer_ticks() + 1);
        }
        updates_output[(updates_output_head + updates_output_count)
                       % UPDATES_OUTPUT_CAPACITY] = data[i];
        updates_output_count++;
    }
}

static void updates_output_drain(void) {
    while (updates_output_count != 0) {
        updates_feed(updates_output[updates_output_head]);
        updates_output_head = (updates_output_head + 1)
                            % UPDATES_OUTPUT_CAPACITY;
        updates_output_count--;
    }
}

static void app_output_sink(const char *data, size_t length, bool error) {
    (void)error;
    if (app_current_is_updater()) {
        updates_output_sink(data, length);
        return;
    }
    if (app_current_has_origin(APP_FROM_STORE)) {
        store_output_sink(data, length);
        return;
    }
    uint64_t process_id = user_current_process_id();
    int held = app_job_output(process_id, data, length);
    if (held == 0) {
        return; /* kept for when the Terminal opens */
    }
    if (held < 0 && app_window_of(process_id) == NULL) {
        app_output_windowless = true;
    }
    for (size_t i = 0; i < length; i++) {
        while (app_output_count == APP_OUTPUT_CAPACITY) {
            if (user_current_killed() || !desktop_active) {
                return;
            }
            (void)scheduler_sleep_until(timer_ticks() + 1);
        }
        app_output[(app_output_head + app_output_count)
                   % APP_OUTPUT_CAPACITY] = data[i];
        app_output_count++;
    }
}

/*
 * Standard input: while a program reads it, what is typed into the
 * Terminal goes to the program instead of the command line.
 */
#define APP_INPUT_CAPACITY 4096
static char app_input[APP_INPUT_CAPACITY];
static size_t app_input_head;
static size_t app_input_count;
static size_t app_input_readers_drawn;

/* Bytes for the program, as a terminal sends them (any value). */
static void app_input_push(char character) {
    if (app_input_count == APP_INPUT_CAPACITY) {
        return;
    }
    app_input[(app_input_head + app_input_count) % APP_INPUT_CAPACITY] =
        character;
    app_input_count++;
    scheduler_wake_event(&app_input_readers);
}

static void app_input_push_text(const char *text) {
    for (size_t i = 0; text[i] != '\0'; i++) {
        app_input_push(text[i]);
    }
}

static int app_console_input(char *character, uint64_t deadline) {
    for (;;) {
        if (user_current_killed() || user_current_signal_pending()
            || !desktop_active) {
            return -1;
        }
        if (app_input_count != 0) {
            *character = app_input[app_input_head];
            app_input_head = (app_input_head + 1) % APP_INPUT_CAPACITY;
            app_input_count--;
            return 1;
        }
        uint64_t now = timer_ticks();
        if (deadline == 0 || now >= deadline) {
            return 0;
        }
        app_job_waits_for_input(user_current_process_id());
        uint64_t until = now + APP_WAIT_RECHECK_TICKS;
        if (deadline < until) {
            until = deadline;
        }
        app_input_readers++;
        (void)scheduler_block_current_until_locked(&app_input_readers,
                                                   until);
        app_input_readers--;
    }
}

static size_t app_console_pending(void) {
    return app_input_count;
}

/*
 * App jobs: each started program gets a scheduler task that loads it,
 * runs it to the end and records how it went. The desktop's pass reports
 * the result where the program was started from.
 */
#define APP_JOB_CAPACITY 8
#define APP_ARGUMENTS_CAPACITY 512
#define APP_HELD_CAPACITY 2048

struct app_job {
    bool used;
    volatile bool finished;
    enum app_origin origin;
    bool builtin;
    enum user_program program;
    char path[256];
    size_t path_length;
    char arguments[APP_ARGUMENTS_CAPACITY];
    size_t arguments_length;
    /* Files: the file opened; Notepad: the file to edit. */
    char document[FILES_PATH_CAPACITY];
    size_t document_length;
    struct permission_identity identity;
    uint64_t task_id;
    uint64_t process_id;
    uint64_t exit_status;
    enum user_run_result result;
    /* It wrote to standard output or error / opened a window. */
    bool printed;
    bool windowed;
    /* The last of that output, shown if the Terminal comes up for it
       (programs not started from the Terminal; app_job_output). */
    char held[APP_HELD_CAPACITY];
    size_t held_length;
};

static struct app_job app_jobs[APP_JOB_CAPACITY];
/* Set while logging out: ending programs then opens nothing. */
static bool apps_stopping;

static void app_job_worker(void *argument) {
    struct app_job *job = argument;
    uint64_t process_id = 0;
    uint64_t exit_status = 1;
    enum user_run_result result;
    if (job->builtin) {
        result = user_process_run(job->program, &process_id, &exit_status)
            ? USER_RUN_STARTED : USER_RUN_FAILED;
    } else {
        result = user_process_run_file(job->path, job->path_length,
                                       job->arguments, job->arguments_length,
                                       &job->identity, &process_id,
                                       &exit_status);
    }
    job->process_id = process_id;
    job->exit_status = exit_status;
    job->result = result;
    __atomic_store_n(&job->finished, true, __ATOMIC_RELEASE);
}

static struct app_job *app_job_new(enum app_origin origin) {
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        if (!app_jobs[i].used) {
            app_jobs[i] = (struct app_job){0};
            app_jobs[i].used = true;
            app_jobs[i].origin = origin;
            app_jobs[i].identity = permission_session_identity();
            return &app_jobs[i];
        }
    }
    return NULL;
}

static enum run_result app_job_start(struct app_job *job) {
    if (!scheduler_spawn(app_job_worker, job, &job->task_id)) {
        job->used = false;
        return RUN_BUSY;
    }
    return RUN_STARTED;
}

/*
 * Starts an ELF program from the system root (/bin, /lib) or a disk
 * (/disk...) as the logged-in account, after the same permission check
 * Files uses. RUN_STARTED means it is on its way: whether the file was
 * a program at all is known when its job ends.
 */
static enum run_result app_launch(enum app_origin origin, const char *typed,
                                  size_t typed_length, const char *arguments,
                                  size_t arguments_length,
                                  const char *document,
                                  size_t document_length) {
    char path[256];
    size_t length = permission_canonicalize(typed, typed_length, path,
                                            sizeof(path));
    if (length < 2) {
        return RUN_NOT_FOUND;
    }
    if (!permission_ui_allows(path, length, PERMISSION_READ)) {
        return RUN_DENIED;
    }
    if (arguments_length > APP_ARGUMENTS_CAPACITY
        || document_length > FILES_PATH_CAPACITY) {
        return RUN_FAILED;
    }
    struct app_job *job = app_job_new(origin);
    if (job == NULL) {
        return RUN_BUSY;
    }
    for (size_t i = 0; i < length; i++) {
        job->path[i] = path[i];
    }
    job->path_length = length;
    for (size_t i = 0; i < arguments_length; i++) {
        job->arguments[i] = arguments[i];
    }
    job->arguments_length = arguments_length;
    for (size_t i = 0; i < document_length; i++) {
        job->document[i] = document[i];
    }
    job->document_length = document_length;
    return app_job_start(job);
}

/* The Terminal's built-in test programs (elf, demo). */
static enum run_result app_launch_builtin(enum user_program program,
                                          const char *name) {
    struct app_job *job = app_job_new(APP_FROM_TERMINAL);
    if (job == NULL) {
        return RUN_BUSY;
    }
    job->builtin = true;
    job->program = program;
    job->path_length = append_text(job->path, sizeof(job->path), 0, name);
    return app_job_start(job);
}

static uint64_t app_job_process(const struct app_job *job) {
    return job->used && !job->finished ? user_task_process_id(job->task_id)
                                       : 0;
}

static struct app_job *app_job_of(uint64_t process_id) {
    for (size_t i = 0; process_id != 0 && i < APP_JOB_CAPACITY; i++) {
        if (app_job_process(&app_jobs[i]) == process_id) {
            return &app_jobs[i];
        }
    }
    return NULL;
}

/*
 * Programs started from the Start menu, Files or Notepad often write
 * debug text nobody needs, so their output alone does not bring up the
 * Terminal. Each such job keeps the last APP_HELD_CAPACITY bytes it
 * wrote. The Terminal comes up with them when the program waits for
 * typed input without a window of its own (a command-line program such
 * as Lua), or when it ends after writing something and either never had
 * a window or failed (app_job_report). While the Terminal is open their
 * output also shows there at once. A program started from the Terminal
 * shows its output there as before.
 *
 * Returns -1 for a program started from the Terminal (or unknown), 0
 * when the output was only kept, 1 when it should also show now.
 */
static int app_job_output(uint64_t process_id, const char *data,
                          size_t length) {
    struct app_job *job = app_job_of(process_id);
    if (job == NULL || job->origin == APP_FROM_TERMINAL) {
        return -1;
    }
    job->printed = true;
    for (size_t i = 0; i < length; i++) {
        if (job->held_length == APP_HELD_CAPACITY) {
            /* Keep the newer half. */
            size_t keep = APP_HELD_CAPACITY / 2;
            for (size_t j = 0; j < keep; j++) {
                job->held[j] = job->held[APP_HELD_CAPACITY - keep + j];
            }
            job->held_length = keep;
        }
        job->held[job->held_length++] = data[i];
    }
    return windows[WINDOW_TERMINAL].open ? 1 : 0;
}

/* Opens the Terminal for a job started elsewhere and shows what the job
   kept of its output (app_job_output). An open Terminal showed it
   already. */
static void app_terminal_show(struct app_job *job) {
    if (windows[WINDOW_TERMINAL].open || apps_stopping) {
        return;
    }
    window_open(WINDOW_TERMINAL);
    for (size_t i = 0; i < job->held_length; i++) {
        terminal_output_put(job->held[i]);
    }
}

static void app_job_waits_for_input(uint64_t process_id) {
    struct app_job *job = app_job_of(process_id);
    /* The updater and the Store's /bin/pkg show their output on their
       own pages, so a Terminal would open empty and wait for nothing. */
    if (job != NULL && job->origin != APP_FROM_TERMINAL
        && job->origin != APP_FROM_UPDATES && job->origin != APP_FROM_STORE
        && app_window_of(process_id) == NULL
        && !windows[WINDOW_TERMINAL].open) {
        app_terminal_wanted = job;
    }
}

static void app_job_window_created(uint64_t process_id) {
    struct app_job *job = app_job_of(process_id);
    if (job != NULL) {
        job->windowed = true;
    }
}

static bool app_current_has_origin(enum app_origin origin) {
    uint64_t process_id = user_current_process_id();
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        const struct app_job *job = &app_jobs[i];
        if (job->used && job->origin == origin
            && process_id != 0 && app_job_process(job) == process_id) {
            return true;
        }
    }
    return false;
}

static bool app_current_is_updater(void) {
    return app_current_has_origin(APP_FROM_UPDATES);
}

/* The newest program started from the Terminal that still runs and has
   no window of its own: it owns the Terminal's screen and keyboard. A
   program with a window (the browser, Sketch) leaves the prompt free. */
static const struct app_job *terminal_job(void) {
    const struct app_job *newest = NULL;
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        const struct app_job *job = &app_jobs[i];
        if (job->used && !job->finished && job->origin == APP_FROM_TERMINAL
            && app_window_of(app_job_process(job)) == NULL
            && (newest == NULL || job->task_id > newest->task_id)) {
            newest = job;
        }
    }
    return newest;
}

static bool terminal_program_running(void) {
    return terminal_job() != NULL || app_input_readers != 0;
}

static uint64_t terminal_job_process(void) {
    const struct app_job *job = terminal_job();
    return job != NULL ? app_job_process(job) : 0;
}

/* Ctrl+C in the Terminal: ends the newest program started there. */
static bool app_kill_terminal_job(void) {
    const struct app_job *newest = NULL;
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        const struct app_job *job = &app_jobs[i];
        if (job->used && !job->finished && job->origin == APP_FROM_TERMINAL
            && (newest == NULL || job->task_id > newest->task_id)) {
            newest = job;
        }
    }
    return newest != NULL && user_process_kill(app_job_process(newest));
}

/* The Terminal's ps. */
static void apps_list(void) {
    bool any = false;
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        const struct app_job *job = &app_jobs[i];
        if (!job->used || job->finished) {
            continue;
        }
        char line[TERMINAL_COLUMNS] = "PID ";
        uint64_t process_id = app_job_process(job);
        size_t length = process_id != 0
            ? append_decimal(line, sizeof(line), 4, process_id)
            : append_text(line, sizeof(line), 4, "-");
        length = append_text(line, sizeof(line), length, "  ");
        char path[sizeof(job->path) + 1];
        for (size_t j = 0; j < job->path_length; j++) {
            path[j] = job->path[j];
        }
        path[job->path_length] = '\0';
        append_text(line, sizeof(line), length, path);
        terminal_print(line);
        any = true;
    }
    if (!any) {
        terminal_print("NO PROGRAMS RUNNING");
    }
}

static enum run_result app_run_result(enum user_run_result result) {
    switch (result) {
    case USER_RUN_STARTED: return RUN_STARTED;
    case USER_RUN_NOT_FOUND: return RUN_NOT_FOUND;
    case USER_RUN_TOO_LARGE: return RUN_TOO_LARGE;
    case USER_RUN_NOT_PROGRAM: return RUN_NOT_PROGRAM;
    default: return RUN_FAILED;
    }
}

/* A job ended: say so where the program was started. */
/* Exit statuses that mean a crash. A CPU exception ends a program with
   128 + the exception vector (user_exception_dispatch); a fatal Linux
   signal with 128 + the signal number. 134 and 139 can be either. */
static const char *crash_signal_name(uint64_t exit_status) {
    switch (exit_status) {
    case 128 + 0: return "A DIVIDE ERROR";
    case 128 + 4: return "SIGILL";
    case 128 + 6: return "AN INVALID INSTRUCTION OR SIGABRT";
    case 128 + 7: return "SIGBUS";
    case 128 + 8: return "SIGFPE";
    case 128 + 11: return "SIGSEGV";
    case 128 + 12: return "A STACK FAULT";
    case 128 + 13: return "A GENERAL PROTECTION FAULT";
    case 128 + 14: return "A PAGE FAULT";
    case 128 + 17: return "AN ALIGNMENT CHECK";
    case 128 + 19: return "A SIMD FLOATING-POINT ERROR";
    default: return NULL;
    }
}

static void app_notify_crash(const struct app_job *job) {
    const char *signal = crash_signal_name(job->exit_status);
    if (signal == NULL) {
        return;
    }
    size_t start = job->path_length;
    while (start > 0 && job->path[start - 1] != '/') {
        start--;
    }
    char name[NOTIFY_SOURCE_MAX];
    size_t length = 0;
    for (size_t i = start; i < job->path_length && length + 1 < sizeof(name);
         i++) {
        name[length++] = job->path[i];
    }
    name[length] = '\0';
    char title[NOTIFY_TITLE_MAX];
    size_t used = append_text(title, sizeof(title), 0,
                              length != 0 ? name : "A PROGRAM");
    append_text(title, sizeof(title), used, " STOPPED UNEXPECTEDLY");
    char body[NOTIFY_BODY_MAX] = "IT ENDED WITH ";
    append_text(body, sizeof(body), text_length(body), signal);
    notify_post("OPOS", title, body);
}

static void app_job_report(struct app_job *job) {
    enum run_result result = app_run_result(job->result);
    bool started = result == RUN_STARTED;
    if (app_terminal_wanted == job) {
        app_terminal_wanted = NULL; /* the slot is about to be reused */
    }
    if (started && !apps_stopping) {
        app_notify_crash(job);
    }
    switch (job->origin) {
    case APP_FROM_TERMINAL:
        /* Its screen, terminal settings and unread typing end with it. */
        terminal_output_flush();
        user_console_reset();
        app_input_count = 0;
        terminal_interrupt_tick = 0;
        if (started) {
            terminal_report_exit(true, job->exit_status);
        } else {
            terminal_print(run_result_text(result));
        }
        break;
    case APP_FROM_FILES:
        if (result == RUN_NOT_PROGRAM && !apps_stopping) {
            files_open_text(job->document, job->document_length);
        } else if (!started) {
            set_status(run_result_text(result));
        } else {
            set_status(job->exit_status == 0 ? "PROGRAM EXITED WITH STATUS 0"
                       : job->exit_status == 128 + 9 ? "PROGRAM WAS ENDED"
                                                     : "PROGRAM EXITED WITH ERROR");
            /* Show what it wrote: a command-line program's result, or
               why it failed. */
            bool failed = job->exit_status != 0
                && job->exit_status != 128 + 9;
            if (job->printed && (!job->windowed || failed)
                && !windows[WINDOW_TERMINAL].open) {
                app_terminal_show(job);
                terminal_output_flush();
            }
        }
        break;
    case APP_FROM_UPDATES:
        updates_output_drain();
        updates_finished(started, job->exit_status);
        break;
    case APP_FROM_STORE:
        store_output_drain();
        store_finished(started, job->exit_status);
        break;
    case APP_FROM_NOTEPAD:
        if (!started && !apps_stopping) {
            if (job->document_length != 0) {
                (void)editor_open(job->document, job->document_length);
            } else {
                editor_new();
            }
        } else if (started && job->exit_status != 0
                   && job->exit_status != 128 + 9) {
            set_status("NOTEPAD EXITED WITH ERROR");
        }
        break;
    }
    if (windows[WINDOW_FILES].open) {
        files_refresh(); /* the program may have changed files */
    }
}

/*
 * Task Manager: the running programs with their CPU share over the last
 * second, memory and threads. End Program (or Delete) ends the selected
 * one, as the Terminal's kill does.
 */
#define TASKS_CAPACITY SCHEDULER_TASK_CAPACITY
#define TASKS_ROW_HEIGHT 24
#define TASKS_SAMPLE_TICKS 100

struct tasks_row {
    uint64_t id;
    char name[32];
    size_t threads;
    size_t memory_pages;
    uint64_t cpu_ticks;
    uint32_t cpu_percent;
};

static struct tasks_row tasks_rows[TASKS_CAPACITY];
static size_t tasks_row_count;
static uint64_t tasks_selected; /* process ID */
static uint64_t tasks_sample_tick;
static uint64_t tasks_idle_sample;
static uint32_t tasks_busy_percent;
static char tasks_message[48];

static uint32_t tasks_percent(uint64_t part, uint64_t whole) {
    if (whole == 0) {
        return 0;
    }
    uint64_t percent = (part * 100 + whole / 2) / whole;
    return percent > 100 ? 100 : (uint32_t)percent;
}

static void tasks_sample(void) {
    /* Too big for the kernel stack; only the desktop task gets here. */
    static struct user_process_info info[TASKS_CAPACITY];
    size_t count = user_process_list(info, TASKS_CAPACITY);
    uint64_t now = timer_ticks();
    uint64_t idle = scheduler_idle_ticks();
    bool first = tasks_sample_tick == 0;
    uint64_t elapsed = now - tasks_sample_tick;
    static struct tasks_row rows[TASKS_CAPACITY];
    for (size_t i = 0; i < count; i++) {
        rows[i] = (struct tasks_row){
            .id = info[i].id,
            .threads = info[i].threads,
            .memory_pages = info[i].memory_pages,
            .cpu_ticks = info[i].cpu_ticks,
        };
        for (size_t j = 0; j < sizeof(rows[i].name); j++) {
            rows[i].name[j] = info[i].name[j];
        }
        rows[i].name[sizeof(rows[i].name) - 1] = '\0';
        for (size_t j = 0; !first && j < tasks_row_count; j++) {
            if (tasks_rows[j].id == rows[i].id
                && rows[i].cpu_ticks >= tasks_rows[j].cpu_ticks) {
                rows[i].cpu_percent = tasks_percent(
                    rows[i].cpu_ticks - tasks_rows[j].cpu_ticks, elapsed);
            }
        }
    }
    tasks_busy_percent = first ? 0
        : 100 - tasks_percent(idle - tasks_idle_sample, elapsed);
    for (size_t i = 0; i < count; i++) {
        tasks_rows[i] = rows[i];
    }
    tasks_row_count = count;
    tasks_sample_tick = now;
    tasks_idle_sample = idle;
    bool selected = false;
    for (size_t i = 0; i < count; i++) {
        selected |= tasks_rows[i].id == tasks_selected;
    }
    if (!selected) {
        tasks_selected = count != 0 ? tasks_rows[0].id : 0;
    }
}

static void tasks_open(void) {
    window_open(WINDOW_TASKS);
    tasks_sample_tick = 0;
    tasks_row_count = 0;
    tasks_message[0] = '\0';
    tasks_sample();
}

static size_t tasks_selected_index(void) {
    for (size_t i = 0; i < tasks_row_count; i++) {
        if (tasks_rows[i].id == tasks_selected) {
            return i;
        }
    }
    return tasks_row_count;
}

static struct rect tasks_end_button(struct rect area) {
    return (struct rect){area.x + area.width - 16 - 15 * CHAR_WIDTH,
                         area.y + area.height - 40, 15 * CHAR_WIDTH, 28};
}

static struct rect tasks_row_rect(struct rect area, size_t index) {
    return (struct rect){area.x + 8, area.y + 72
                         + (int64_t)index * TASKS_ROW_HEIGHT,
                         area.width - 16, TASKS_ROW_HEIGHT};
}

static void tasks_end_selected(void) {
    size_t index = tasks_selected_index();
    if (index == tasks_row_count) {
        return;
    }
    size_t length = append_text(tasks_message, sizeof(tasks_message), 0,
                                user_process_kill(tasks_rows[index].id)
                                ? "ENDING " : "ALREADY ENDED: ");
    append_text(tasks_message, sizeof(tasks_message), length,
                tasks_rows[index].name);
}

static void draw_tasks(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    int64_t x = area.x + 16;
    int64_t width = area.width - 32;
    uint64_t total = memory_total_pages();
    uint64_t free = memory_free_pages();
    uint64_t used = total > free ? total - free : 0;
    char summary[80] = "CPU ";
    size_t length = append_decimal(summary, sizeof(summary), 4,
                                   tasks_busy_percent);
    length = append_text(summary, sizeof(summary), length, "%   MEMORY ");
    length = append_decimal(summary, sizeof(summary), length,
                            used * 4096 / (1024 * 1024));
    length = append_text(summary, sizeof(summary), length, " OF ");
    length = append_decimal(summary, sizeof(summary), length,
                            total * 4096 / (1024 * 1024));
    append_text(summary, sizeof(summary), length, " MB IN USE");
    draw_text_clipped(x, area.y + 14, width, summary, 151, 190, 255);

    static const char *const headings[] = {
        "PID", "NAME", "CPU", "MEMORY", "THREADS"
    };
    static const int64_t columns[] = {0, 7, 28, 35, 46};
    for (size_t i = 0; i < 5; i++) {
        draw_text_clipped(x + columns[i] * CHAR_WIDTH, area.y + 46,
                          width - columns[i] * CHAR_WIDTH, headings[i],
                          150, 160, 185);
    }
    struct rect button = tasks_end_button(area);
    size_t selected = tasks_selected_index();
    for (size_t i = 0; i < tasks_row_count; i++) {
        struct rect row = tasks_row_rect(area, i);
        if (row.y + row.height > button.y - 8) {
            break;
        }
        const struct tasks_row *task = &tasks_rows[i];
        if (i == selected) {
            fill(row, focused ? 52 : 40, focused ? 82 : 52,
                 focused ? 140 : 80);
        }
        char cells[5][32];
        append_decimal(cells[0], sizeof(cells[0]), 0, task->id);
        text_copy(cells[1], 20, task->name);
        length = append_decimal(cells[2], sizeof(cells[2]), 0,
                                task->cpu_percent);
        append_text(cells[2], sizeof(cells[2]), length, "%");
        uint64_t kib = (uint64_t)task->memory_pages * 4;
        length = kib >= 10240
            ? append_decimal(cells[3], sizeof(cells[3]), 0, kib / 1024)
            : append_decimal(cells[3], sizeof(cells[3]), 0, kib);
        append_text(cells[3], sizeof(cells[3]), length,
                    kib >= 10240 ? " MB" : " KB");
        append_decimal(cells[4], sizeof(cells[4]), 0, task->threads);
        for (size_t c = 0; c < 5; c++) {
            draw_text_clipped(x + columns[c] * CHAR_WIDTH, row.y + 5,
                              width - columns[c] * CHAR_WIDTH, cells[c],
                              230, 238, 255);
        }
    }
    if (tasks_row_count == 0) {
        draw_text_clipped(x, area.y + 77, width, "NO PROGRAMS RUNNING",
                          200, 214, 255);
    }
    draw_text_clipped(x, button.y + 7, button.x - x - 16,
                      tasks_message[0] != '\0' ? tasks_message
                      : "ARROWS: SELECT  DELETE: END PROGRAM",
                      tasks_message[0] != '\0' ? 240 : 150,
                      tasks_message[0] != '\0' ? 205 : 160,
                      tasks_message[0] != '\0' ? 100 : 185);
    bool enabled = selected != tasks_row_count;
    fill(button, enabled ? 150 : 50, enabled ? 60 : 56, enabled ? 70 : 72);
    draw_text_clipped(button.x + 12, button.y + 7, button.width - 24,
                      "END PROGRAM", enabled ? 255 : 130,
                      enabled ? 255 : 136, enabled ? 255 : 150);
}

static void tasks_click(struct rect area, int32_t x, int32_t y) {
    if (rect_contains(tasks_end_button(area), x, y)) {
        tasks_end_selected();
        return;
    }
    for (size_t i = 0; i < tasks_row_count; i++) {
        if (rect_contains(tasks_row_rect(area, i), x, y)) {
            tasks_selected = tasks_rows[i].id;
            tasks_message[0] = '\0';
        }
    }
}

static void tasks_key(char character) {
    size_t index = tasks_selected_index();
    if (character == KEY_UP && index != tasks_row_count && index != 0) {
        tasks_selected = tasks_rows[index - 1].id;
    } else if (character == KEY_DOWN && index + 1 < tasks_row_count) {
        tasks_selected = tasks_rows[index + 1].id;
    } else if (character == KEY_DELETE) {
        tasks_end_selected();
    }
}

/* ------------------------------------------------------ security center */

/*
 * What each disk program of the logged-in account may do
 * (docs/app-sandbox.md): one row per program in Permissions.dat, with
 * Network, Clipboard, Shared files and Notify. Clicking a setting (or 1-4)
 * denies what was allowed and allows what was denied; an undecided one
 * becomes denied. Denying takes effect in running copies at once.
 * Forget (Delete) removes the program's record, so it asks again.
 */
#define SECURITY_ROW_HEIGHT 24
#define SECURITY_COLUMNS 4

static struct permission_grants security_store;
static bool security_store_ok;
static size_t security_selected;
static char security_message[80];
static uint64_t security_loaded_tick;

static const uint32_t security_caps[SECURITY_COLUMNS] = {
    PERMISSION_CAP_NET, PERMISSION_CAP_CLIPBOARD_READ,
    PERMISSION_CAP_FILES_SHARED, PERMISSION_CAP_NOTIFY,
};
/* In characters; fits the half-width tile of a 1920-pixel screen. */
static const int64_t security_column_x[SECURITY_COLUMNS + 2] = {
    0, 18, 28, 38, 51, 61
};
#define SECURITY_CELL_CHARS 10

static void security_reload(void) {
    size_t account = accounts_current();
    security_store_ok = account != ACCOUNT_NONE
        && permission_grants_load(account, &security_store);
    if (!security_store_ok) {
        security_store.count = 0;
    }
    if (security_selected >= security_store.count) {
        security_selected = security_store.count == 0
            ? 0 : security_store.count - 1;
    }
    security_loaded_tick = timer_ticks();
}

static void security_open(void) {
    window_open(WINDOW_SECURITY);
    security_message[0] = '\0';
    security_reload();
}

static struct rect security_row_rect(struct rect area, size_t index) {
    return (struct rect){area.x + 8,
                         area.y + 72 + (int64_t)index * SECURITY_ROW_HEIGHT,
                         area.width - 16, SECURITY_ROW_HEIGHT};
}

static struct rect security_cell_rect(struct rect area, size_t index,
                                      size_t column) {
    struct rect row = security_row_rect(area, index);
    int64_t left = 16 + security_column_x[column + 1] * CHAR_WIDTH;
    return (struct rect){area.x + left, row.y,
                         SECURITY_CELL_CHARS * CHAR_WIDTH, row.height};
}

static struct rect security_forget_button(struct rect area) {
    return (struct rect){area.x + area.width - 16 - 18 * CHAR_WIDTH,
                         area.y + area.height - 40, 18 * CHAR_WIDTH, 28};
}

static void security_say(const char *first, const char *second) {
    size_t used = append_text(security_message, sizeof(security_message), 0,
                              first);
    append_text(security_message, sizeof(security_message), used, second);
}

static void security_toggle(size_t index, size_t column) {
    size_t account = accounts_current();
    if (index >= security_store.count || column >= SECURITY_COLUMNS
        || account == ACCOUNT_NONE) {
        return;
    }
    const struct permission_grant *grant = &security_store.records[index];
    uint32_t capability = security_caps[column];
    bool allow = (grant->denied & capability) != 0;
    uint8_t program[SHA256_DIGEST_SIZE];
    for (size_t i = 0; i < SHA256_DIGEST_SIZE; i++) {
        program[i] = grant->program[i];
    }
    char name[PERMISSION_GRANT_NAME_MAX + 1];
    text_copy(name, sizeof(name), grant->name);
    if (!permission_grants_decide(account, program, NULL, capability, allow,
                                  user_clock_stamp())) {
        security_say("COULD NOT SAVE THE CHANGE FOR ", name);
    } else if (allow) {
        security_say("ALLOWED FROM NEXT START: ", name);
    } else {
        (void)user_revoke_capabilities(account, program, capability);
        security_say("DENIED NOW: ", name);
    }
    security_reload();
}

static void security_forget(void) {
    size_t account = accounts_current();
    if (security_selected >= security_store.count
        || account == ACCOUNT_NONE) {
        return;
    }
    const struct permission_grant *grant =
        &security_store.records[security_selected];
    uint8_t program[SHA256_DIGEST_SIZE];
    for (size_t i = 0; i < SHA256_DIGEST_SIZE; i++) {
        program[i] = grant->program[i];
    }
    char name[PERMISSION_GRANT_NAME_MAX + 1];
    text_copy(name, sizeof(name), grant->name);
    if (permission_grants_forget(account, program)) {
        /* Running copies lose what was granted beyond the defaults. */
        (void)user_revoke_capabilities(
            account, program,
            PERMISSION_CAPS_ALL & ~PERMISSION_CAPS_DISK_DEFAULT);
        security_say("FORGOTTEN; IT WILL ASK AGAIN: ", name);
    } else {
        security_say("COULD NOT FORGET ", name);
    }
    security_reload();
}

/* "2026-11-11" from YYYYMMDDhhmmss, or "-". */
static void security_format_date(uint64_t stamp, char out[11]) {
    if (stamp == 0) {
        text_copy(out, 11, "-");
        return;
    }
    stamp /= 1000000;
    for (int i = 9; i >= 0; i--) {
        if (i == 4 || i == 7) {
            out[i] = '-';
        } else {
            out[i] = (char)('0' + stamp % 10);
            stamp /= 10;
        }
    }
    out[10] = '\0';
}

static void draw_security(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    int64_t x = area.x + 16;
    int64_t width = area.width - 32;
    draw_text_clipped(x, area.y + 14, width,
                      "WHAT YOUR DISK PROGRAMS MAY DO. CLICK A SETTING "
                      "TO CHANGE IT.", 151, 190, 255);
    static const char *const headings[SECURITY_COLUMNS + 2] = {
        "PROGRAM", "NETWORK", "CLIPBOARD", "SHARED FILES", "NOTIFY",
        "CHANGED"
    };
    for (size_t i = 0; i < SECURITY_COLUMNS + 2; i++) {
        draw_text_clipped(x + security_column_x[i] * CHAR_WIDTH,
                          area.y + 46,
                          width - security_column_x[i] * CHAR_WIDTH,
                          headings[i], 150, 160, 185);
    }
    struct rect button = security_forget_button(area);
    for (size_t i = 0; i < security_store.count; i++) {
        struct rect row = security_row_rect(area, i);
        if (row.y + row.height > button.y - 8) {
            break;
        }
        const struct permission_grant *grant = &security_store.records[i];
        if (i == security_selected) {
            fill(row, focused ? 52 : 40, focused ? 82 : 52,
                 focused ? 140 : 80);
        }
        /* The name the program chose, then the start of its hash, so two
           programs with one name can be told apart. */
        static const char hex[] = "0123456789abcdef";
        char label[PERMISSION_GRANT_NAME_MAX + 12];
        size_t used = append_text(label, 16, 0,
                                  grant->name[0] != '\0' ? grant->name
                                                         : "(NO NAME)");
        label[used++] = ' ';
        for (size_t b = 0; b < 2; b++) {
            label[used++] = hex[grant->program[b] >> 4];
            label[used++] = hex[grant->program[b] & 15];
        }
        label[used] = '\0';
        draw_text_clipped(x, row.y + 5, security_column_x[1] * CHAR_WIDTH - 8,
                          label, 230, 238, 255);
        for (size_t c = 0; c < SECURITY_COLUMNS; c++) {
            /* Undecided: whether it may ask depends on the manifest,
               which is in the executable, not here. */
            uint32_t capability = security_caps[c];
            const char *state = "NOT ASKED";
            uint8_t r = 150, g = 160, b = 185;
            if (grant->granted & capability) {
                state = "ALLOWED";
                r = 120, g = 220, b = 140;
            } else if (grant->denied & capability) {
                state = "DENIED";
                r = 255, g = 120, b = 120;
            }
            draw_text_clipped(x + security_column_x[c + 1] * CHAR_WIDTH,
                              row.y + 5, SECURITY_CELL_CHARS * CHAR_WIDTH,
                              state, r, g, b);
        }
        char when[11];
        security_format_date(grant->updated, when);
        draw_text_clipped(x + security_column_x[SECURITY_COLUMNS + 1]
                              * CHAR_WIDTH, row.y + 5,
                          width - security_column_x[SECURITY_COLUMNS + 1]
                              * CHAR_WIDTH, when,
                          200, 205, 220);
    }
    if (security_store.count == 0) {
        draw_text_clipped(x, area.y + 77, width,
                          accounts_current() == ACCOUNT_NONE
                              ? "LOG IN TO SEE YOUR PROGRAMS' PERMISSIONS."
                          : !security_store_ok
                              ? "PERMISSIONS.DAT IS DAMAGED. PROGRAMS ARE "
                                "REFUSED EVERYTHING EXTRA."
                              : "NO PROGRAM HAS ASKED FOR ANYTHING YET.",
                          200, 214, 255);
    }
    draw_text_clipped(x, button.y + 7, button.x - x - 16,
                      security_message[0] != '\0' ? security_message
                      : "1-4: CHANGE  DELETE: FORGET PROGRAM",
                      security_message[0] != '\0' ? 240 : 150,
                      security_message[0] != '\0' ? 205 : 160,
                      security_message[0] != '\0' ? 100 : 185);
    bool enabled = security_selected < security_store.count;
    fill(button, enabled ? 150 : 50, enabled ? 60 : 56, enabled ? 70 : 72);
    draw_text_clipped(button.x + 12, button.y + 7, button.width - 24,
                      "FORGET PROGRAM", enabled ? 255 : 130,
                      enabled ? 255 : 136, enabled ? 255 : 150);
}

static void security_click(struct rect area, int32_t x, int32_t y) {
    if (rect_contains(security_forget_button(area), x, y)) {
        security_forget();
        return;
    }
    for (size_t i = 0; i < security_store.count; i++) {
        if (!rect_contains(security_row_rect(area, i), x, y)) {
            continue;
        }
        security_selected = i;
        security_message[0] = '\0';
        for (size_t c = 0; c < SECURITY_COLUMNS; c++) {
            if (rect_contains(security_cell_rect(area, i, c), x, y)) {
                security_toggle(i, c);
            }
        }
    }
}

static void security_key(char character) {
    if (character == KEY_UP && security_selected > 0) {
        security_selected--;
        security_message[0] = '\0';
    } else if (character == KEY_DOWN
               && security_selected + 1 < security_store.count) {
        security_selected++;
        security_message[0] = '\0';
    } else if (character >= '1' && character <= '0' + SECURITY_COLUMNS) {
        security_toggle(security_selected, (size_t)(character - '1'));
    } else if (character == KEY_DELETE) {
        security_forget();
    }
}

/* ---------------------------------------------------------- OPOS Store */

/*
 * The OPOS Store window (docs/packages.md, "Store window"). Like Settings
 * > UPDATES runs /bin/update, it runs /bin/pkg --gui, whose output comes
 * here (store_feed): @item lines fill the list, @phase and @done the
 * status line, "pkg: " lines are errors. Installing is for the logged-in
 * account; UPDATE ALL also updates programs installed for everyone when
 * the account is an administrator. The kernel checks every package.
 *
 * Three pages: HOME (featured programs and categories), LIST (a category,
 * the installed programs or search results) and ABOUT (one program, with
 * INSTALL and REMOVE). The search field is above every page; typing
 * searches. HOME and ABOUT scroll as a whole, LIST by rows.
 */
#define STORE_ITEMS_MAX 64
#define STORE_TEXT 160
#define STORE_LINE (CHAR_HEIGHT + 6)
#define STORE_ROW_HEIGHT (2 * STORE_LINE + 4)
#define STORE_SEARCH_MAX ACCOUNT_PASSWORD_MAX
#define STORE_FEATURED_MAX 4
#define STORE_ERROR_HEIGHT (2 * STORE_LINE + 12)

struct store_item {
    char id[64];
    char version[16];
    char name[32];
    char publisher[64];
    char state[12]; /* new, installed, update, needsopos */
    char installed[16];
    char needs[16];
    char size[12];
    char asks[64];
    char category[16];
    char license[48];
    char featured[4];
    char requires[16];
    char summary[96];
    char description[1000];
    char official[4]; /* "yes": made by OPOS */
};

enum store_page {
    STORE_PAGE_HOME,
    STORE_PAGE_LIST,
    STORE_PAGE_ABOUT,
};

/* Where Tab moves the keyboard: the page, then the bottom buttons. */
enum store_focus {
    STORE_FOCUS_PAGE,
    STORE_FOCUS_REFRESH,
    STORE_FOCUS_UPDATE_ALL,
    STORE_FOCUS_COUNT,
};

/* Icon colors: one per category, then "other". */
static const uint8_t store_category_colors[STORE_CATEGORIES + 1][3] = {
    {190, 74, 74},  {62, 120, 206}, {66, 150, 98},  {176, 92, 190},
    {206, 134, 50}, {56, 152, 168}, {112, 120, 146}, {146, 136, 78},
    {92, 102, 136},
};

/* The lists LIST shows: a category (0-7), then these. */
enum {
    STORE_LIST_OTHER = STORE_CATEGORIES, /* no category, or an unknown one */
    STORE_LIST_ALL,
    STORE_LIST_INSTALLED,
    STORE_LIST_OFFICIAL, /* made by OPOS (official: yes in the index) */
};
/* HOME's category buttons. OTHER is shown only when it has programs. */
static const size_t store_grid_lists[] = {
    STORE_LIST_ALL, STORE_LIST_INSTALLED, STORE_LIST_OFFICIAL,
    0, 1, 2, 3, 4, 5, 6, 7, STORE_LIST_OTHER,
};
#define STORE_GRID_MAX (sizeof(store_grid_lists) / sizeof(store_grid_lists[0]))
#define STORE_GRID_COLUMNS 3

static struct store_item store_items[STORE_ITEMS_MAX];
static size_t store_item_count;
static enum store_page store_page;
/* The page ABOUT goes back to. */
static enum store_page store_about_from;
static size_t store_list = STORE_LIST_ALL;
static struct text_field store_search;
/* LIST came from typing a search (not from a category): clearing the
   search goes back to HOME. */
static bool store_search_only;
/* What LIST shows, as store_items indexes sorted by name (store_filter). */
static size_t store_shown[STORE_ITEMS_MAX];
static size_t store_shown_count;
static size_t store_selected; /* in store_shown */
static size_t store_first;    /* first LIST row shown */
static char store_about_id[64];
static size_t store_about_button; /* 0: INSTALL or UPDATE, 1: REMOVE */
static int64_t store_about_height;
/* HOME and ABOUT: pixels scrolled. */
static int64_t store_scroll;
/* HOME's keyboard choice: the featured tiles, then the category buttons. */
static size_t store_home_focus;
static bool store_reveal; /* scroll HOME so store_home_focus shows */
static size_t store_focus;
/* After an install, update or removal the list is read again. */
static bool store_refresh_after;
/* The permissions sheet is open (below). */
static bool store_sheet_open;
static bool store_listing;
static char store_phase[STORE_TEXT];
static char store_message[STORE_TEXT];
static bool store_message_error;
/* @progress of the running install or update, or -1 when there is none. */
static int store_progress = -1;
/* The program the running INSTALL, UPDATE or REMOVE is for ("" if none). */
static char store_busy_id[64];
static bool store_busy_remove;
static char store_line[2048];
static size_t store_line_length;

static char store_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
}

/* Case-insensitive: whether text contains needle. */
static bool store_contains(const char *text, const char *needle) {
    if (needle[0] == '\0') {
        return true;
    }
    for (; *text != '\0'; text++) {
        size_t i = 0;
        while (needle[i] != '\0'
               && store_upper(text[i]) == store_upper(needle[i])) {
            i++;
        }
        if (needle[i] == '\0') {
            return true;
        }
    }
    return false;
}

/* Case-insensitive order of two names. */
static int store_compare(const char *a, const char *b) {
    while (*a != '\0' && store_upper(*a) == store_upper(*b)) {
        a++;
        b++;
    }
    return (int)(uint8_t)store_upper(*a) - (int)(uint8_t)store_upper(*b);
}

static bool store_item_is(const struct store_item *item, const char *state) {
    return item != NULL && text_equals(item->state, text_length(item->state),
                                       state);
}

static size_t store_item_category(const struct store_item *item) {
    return store_category_index(item->category, text_length(item->category));
}

static const char *store_list_name(size_t list) {
    if (list < STORE_CATEGORIES) {
        return store_category_names[list];
    }
    return list == STORE_LIST_ALL ? "ALL PROGRAMS"
         : list == STORE_LIST_INSTALLED ? "INSTALLED"
         : list == STORE_LIST_OFFICIAL ? "MADE BY OPOS"
         : "OTHER";
}

static bool store_in_list(const struct store_item *item, size_t list) {
    if (list == STORE_LIST_ALL) {
        return true;
    }
    if (list == STORE_LIST_OFFICIAL) {
        return text_equals(item->official, text_length(item->official),
                           "yes");
    }
    if (list == STORE_LIST_INSTALLED) {
        return store_item_is(item, "installed")
            || store_item_is(item, "update");
    }
    return store_item_category(item) == list;
}

static size_t store_list_count(size_t list) {
    size_t count = 0;
    for (size_t i = 0; i < store_item_count; i++) {
        count += store_in_list(&store_items[i], list);
    }
    return count;
}

/* How well item matches the search: 0 by its name, summary or category,
   1 only by its description, publisher or id, 2 not at all. */
static int store_match(const struct store_item *item, const char *query) {
    if (store_contains(item->name, query)
        || store_contains(item->summary, query)
        || store_contains(store_list_name(store_item_category(item)),
                          query)) {
        return 0;
    }
    if (store_contains(item->description, query)
        || store_contains(item->publisher, query)
        || store_contains(item->id, query)) {
        return 1;
    }
    return 2;
}

/* Fills store_shown: the programs matching the search, best matches
   first, or else those of store_list; each group by name. */
static void store_filter(void) {
    static int ranks[STORE_ITEMS_MAX];
    store_shown_count = 0;
    for (size_t i = 0; i < store_item_count; i++) {
        const struct store_item *item = &store_items[i];
        int rank = store_search.length != 0
            ? store_match(item, store_search.text)
            : store_in_list(item, store_list) ? 0 : 2;
        if (rank == 2) {
            continue;
        }
        size_t at = store_shown_count++;
        while (at > 0
               && (ranks[at - 1] > rank
                   || (ranks[at - 1] == rank
                       && store_compare(store_items[store_shown[at - 1]].name,
                                        item->name) > 0))) {
            store_shown[at] = store_shown[at - 1];
            ranks[at] = ranks[at - 1];
            at--;
        }
        store_shown[at] = i;
        ranks[at] = rank;
    }
    if (store_selected >= store_shown_count) {
        store_selected = store_shown_count == 0 ? 0 : store_shown_count - 1;
    }
}

/* The featured programs by name (at most STORE_FEATURED_MAX). An index
   without featured lines (made before store/catalog.txt) gives the first
   programs by name instead. */
static size_t store_featured(size_t *out) {
    size_t count = 0;
    for (int pass = 0; pass < 2 && count == 0; pass++) {
        for (size_t i = 0; i < store_item_count; i++) {
            const struct store_item *item = &store_items[i];
            if (pass == 0 && !text_equals(item->featured,
                                          text_length(item->featured),
                                          "yes")) {
                continue;
            }
            size_t at = count;
            while (at > 0 && store_compare(store_items[out[at - 1]].name,
                                           item->name) > 0) {
                if (at < STORE_FEATURED_MAX) {
                    out[at] = out[at - 1];
                }
                at--;
            }
            if (at < STORE_FEATURED_MAX) {
                out[at] = i;
                if (count < STORE_FEATURED_MAX) {
                    count++;
                }
            }
        }
    }
    return count;
}

/* How many category buttons HOME shows. */
static size_t store_grid_count(void) {
    return store_list_count(STORE_LIST_OTHER) != 0 ? STORE_GRID_MAX
                                                   : STORE_GRID_MAX - 1;
}

/* Whether a category button leads anywhere: ALL and INSTALLED always do,
   so they can say there is nothing. */
static bool store_grid_enabled(size_t list) {
    return list == STORE_LIST_ALL || list == STORE_LIST_INSTALLED
        || store_list_count(list) != 0;
}

/* The program ABOUT shows, or NULL (not read yet, or gone). */
static const struct store_item *store_about_item(void) {
    for (size_t i = 0; i < store_item_count; i++) {
        if (text_equals(store_items[i].id, text_length(store_items[i].id),
                        store_about_id)) {
            return &store_items[i];
        }
    }
    return NULL;
}

/* Copies the next tab-separated field of value into out. */
static void store_field(const char **value, const char *end, char *out,
                        size_t capacity) {
    const char *start = *value;
    const char *stop = start;
    while (stop < end && *stop != '\t') {
        stop++;
    }
    size_t length = (size_t)(stop - start);
    if (length >= capacity) {
        length = capacity - 1;
    }
    for (size_t i = 0; i < length; i++) {
        out[i] = start[i];
    }
    out[length] = '\0';
    *value = stop < end ? stop + 1 : end;
}

static void store_say(const char *text, size_t length, bool error) {
    if (length >= sizeof(store_message)) {
        length = sizeof(store_message) - 1;
    }
    for (size_t i = 0; i < length; i++) {
        store_message[i] = store_upper(text[i]);
    }
    store_message[length] = '\0';
    store_message_error = error;
}

static void store_line_done(void) {
    const char *line = store_line;
    size_t length = store_line_length;
    store_line_length = 0;
    if (length > 5 && text_equals(line, 5, "pkg: ")) {
        store_say(line + 5, length - 5, true);
        return;
    }
    if (length == 0 || line[0] != '@') {
        return;
    }
    size_t key_end = 1;
    while (key_end < length && line[key_end] != ' ') {
        key_end++;
    }
    const char *value = line + (key_end < length ? key_end + 1 : length);
    const char *end = line + length;
    const char *key = line + 1;
    size_t key_length = key_end - 1;
    if (text_equals(key, key_length, "item")) {
        if (store_item_count == STORE_ITEMS_MAX) {
            return;
        }
        struct store_item *item = &store_items[store_item_count];
        store_field(&value, end, item->id, sizeof(item->id));
        store_field(&value, end, item->version, sizeof(item->version));
        store_field(&value, end, item->name, sizeof(item->name));
        store_field(&value, end, item->publisher, sizeof(item->publisher));
        store_field(&value, end, item->state, sizeof(item->state));
        store_field(&value, end, item->installed, sizeof(item->installed));
        store_field(&value, end, item->needs, sizeof(item->needs));
        store_field(&value, end, item->size, sizeof(item->size));
        store_field(&value, end, item->asks, sizeof(item->asks));
        store_field(&value, end, item->category, sizeof(item->category));
        store_field(&value, end, item->license, sizeof(item->license));
        store_field(&value, end, item->featured, sizeof(item->featured));
        store_field(&value, end, item->requires, sizeof(item->requires));
        store_field(&value, end, item->summary, sizeof(item->summary));
        store_field(&value, end, item->description,
                    sizeof(item->description));
        /* Newer pkg versions add fields at the end; older ones leave
           them empty. */
        store_field(&value, end, item->official, sizeof(item->official));
        store_item_count++;
    } else if (text_equals(key, key_length, "phase")) {
        size_t count = (size_t)(end - value);
        if (count >= sizeof(store_phase)) {
            count = sizeof(store_phase) - 1;
        }
        for (size_t i = 0; i < count; i++) {
            store_phase[i] = value[i];
        }
        store_phase[count] = '\0';
    } else if (text_equals(key, key_length, "progress")) {
        int percent = 0;
        for (const char *c = value; c < end && *c >= '0' && *c <= '9'
                                    && percent < 1000; c++) {
            percent = percent * 10 + (*c - '0');
        }
        store_progress = percent > 100 ? 100 : percent;
    } else if (text_equals(key, key_length, "done")) {
        store_say(value, (size_t)(end - value), false);
        if (!window_focused(WINDOW_STORE)) {
            notify_post("OPOS STORE", store_message, "");
        }
    } else if (text_equals(key, key_length, "updates")) {
        store_update_count = 0;
        for (const char *c = value; c < end && *c >= '0' && *c <= '9'; c++) {
            store_update_count = store_update_count * 10
                               + (size_t)(*c - '0');
        }
        store_loaded = true;
        static size_t notified_updates;
        if (store_update_count != 0 && store_update_count != notified_updates
            && !window_focused(WINDOW_STORE)) {
            char title[NOTIFY_TITLE_MAX] = "";
            size_t length = append_decimal(title, sizeof(title), 0,
                                           store_update_count);
            append_text(title, sizeof(title), length,
                        store_update_count == 1 ? " PACKAGE UPDATE"
                                                : " PACKAGE UPDATES");
            notify_post("OPOS STORE", title,
                        "OPEN THE OPOS STORE TO INSTALL THEM.");
        }
        notified_updates = store_update_count;
    }
}

static void store_feed(char character) {
    if (character == '\n') {
        store_line_done();
    } else if (character != '\r'
               && store_line_length + 1 < sizeof(store_line)) {
        store_line[store_line_length++] = character;
    }
}

/* Runs /bin/pkg --gui COMMAND [ID]. */
static void store_run(const char *command, const char *id) {
    if (store_running) {
        return;
    }
    char arguments[STORE_TEXT];
    size_t used = append_text(arguments, sizeof(arguments), 0, "--gui ");
    used = append_text(arguments, sizeof(arguments), used, command);
    if (id != NULL) {
        used = append_text(arguments, sizeof(arguments), used, " ");
        used = append_text(arguments, sizeof(arguments), used, id);
    }
    store_listing = text_equals(command, text_length(command), "available");
    if (store_listing) {
        store_item_count = 0;
    } else {
        store_message[0] = '\0';
    }
    store_phase[0] = '\0';
    store_progress = -1;
    text_copy(store_busy_id, sizeof(store_busy_id), id != NULL ? id : "");
    store_busy_remove = text_equals(command, text_length(command), "remove");
    store_line_length = 0;
    static const char program[] = "/bin/pkg";
    enum run_result result = app_launch(APP_FROM_STORE, program,
                                        sizeof(program) - 1, arguments,
                                        used, NULL, 0);
    if (result != RUN_STARTED) {
        text_copy(store_message, sizeof(store_message),
                  run_result_text(result));
        store_message_error = true;
        return;
    }
    store_running = true;
}

static void store_open(void) {
    if (store_search.limit == 0) {
        field_reset(&store_search, STORE_SEARCH_MAX, false);
    }
    window_open(WINDOW_STORE);
    store_sheet_open = false;
    if (!store_running) {
        store_message[0] = '\0';
        store_run("available", NULL);
    }
}

/* After a full listing: saves each program's category from the signed
   index for Start > PROGRAMS (PROGRAMS_CATEGORY_FILE), when it changed. */
static void store_save_categories(void) {
    static char text[PROGRAMS_CATEGORY_FILE_MAX];
    static char old[PROGRAMS_CATEGORY_FILE_MAX];
    static const char path[] = PROGRAMS_CATEGORY_FILE;
    if (!fat16_system_mounted()) {
        return;
    }
    size_t used = 0;
    for (size_t i = 0; i < store_item_count; i++) {
        const struct store_item *item = &store_items[i];
        size_t category = store_item_category(item);
        if (category == STORE_CATEGORIES) {
            continue;
        }
        size_t need = text_length(item->id) + 1
                    + text_length(store_category_ids[category]) + 1;
        if (used + need > sizeof(text)) {
            break;
        }
        used = append_text(text, sizeof(text), used, item->id);
        used = append_text(text, sizeof(text), used, " ");
        used = append_text(text, sizeof(text), used,
                           store_category_ids[category]);
        used = append_text(text, sizeof(text), used, "\n");
    }
    size_t old_length = 0;
    if (vfs_read_file(path, sizeof(path) - 1, (uint8_t *)old, sizeof(old),
                      &old_length)
        && old_length == used) {
        bool same = true;
        for (size_t i = 0; i < used && same; i++) {
            same = old[i] == text[i];
        }
        if (same) {
            return;
        }
    }
    (void)vfs_write_file(path, sizeof(path) - 1, (const uint8_t *)text,
                         used);
}

/* ---- The permissions sheet (docs/store-permissions.md)
 *
 * INSTALL and UPDATE on ABOUT first list what the program may ask for
 * (its signed asks: line) and this account has not decided yet. Each
 * row is ALLOW, DENY or ASK WHEN NEEDED (the default: the program asks
 * the first time it needs it, as without the sheet). The choices are
 * saved as the program's grants (store:<id>) once pkg installed it, so a
 * failed install leaves none behind. Without undecided rows the sheet
 * does not open. UPDATE ALL and `pkg` in the Terminal never show it.
 */
#define STORE_SHEET_ROWS 5

enum store_choice {
    STORE_CHOICE_ALLOW,
    STORE_CHOICE_DENY,
    STORE_CHOICE_ASK,
    STORE_CHOICES,
};

static const struct {
    const char *word;
    uint32_t capability;
    const char *label;
    const char *detail;
} store_permissions[] = {
    {"net", PERMISSION_CAP_NET, "NETWORK",
     "CONNECT TO THE INTERNET AND YOUR LOCAL NETWORK."},
    {"clipboard.read", PERMISSION_CAP_CLIPBOARD_READ,
     "READING THE CLIPBOARD", "SEE TEXT YOU COPIED IN OTHER PROGRAMS."},
    {"files.shared", PERMISSION_CAP_FILES_SHARED, "SHARED FILES",
     "READ FILES ON YOUR DISKS AND CDS OUTSIDE ITS OWN FOLDER."},
    {"notifications", PERMISSION_CAP_NOTIFY, "NOTIFICATIONS",
     "SHOW MESSAGES IN THE CORNER OF THE SCREEN."},
};

static bool store_sheet_update;
static char store_sheet_id[64];
static char store_sheet_name[32];
static size_t store_sheet_count;
/* A row's capability, or 0 for "something this OPOS does not know". */
static uint32_t store_sheet_caps[STORE_SHEET_ROWS];
static uint8_t store_sheet_choice[STORE_SHEET_ROWS];
/* A row, then store_sheet_count for INSTALL and one more for CANCEL. */
static size_t store_sheet_focus;

/* Choices waiting for pkg to finish. */
static bool store_decide_pending;
static char store_decide_id[64];
static char store_decide_name[32];
static uint32_t store_decide_allow;
static uint32_t store_decide_deny;

/* Fills the rows: what item asks for that this account has not decided. */
static void store_sheet_fill(const struct store_item *item, bool update) {
    static struct permission_grants grants;
    uint32_t decided = 0;
    size_t account = accounts_current();
    if (account != ACCOUNT_NONE && permission_grants_load(account, &grants)) {
        uint8_t key[SHA256_DIGEST_SIZE];
        permission_store_key(item->id, key);
        const struct permission_grant *grant =
            permission_grants_find(&grants, key);
        if (grant != NULL) {
            decided = grant->granted | grant->denied;
        }
    }
    store_sheet_count = 0;
    bool unknown = false;
    const char *word = item->asks;
    while (*word != '\0') {
        const char *stop = word;
        while (*stop != '\0' && *stop != ' ') {
            stop++;
        }
        size_t length = (size_t)(stop - word);
        bool known = length == 0 || text_equals(word, length, "none");
        for (size_t i = 0; i < sizeof(store_permissions)
                                   / sizeof(store_permissions[0]);
             i++) {
            if (!text_equals(word, length, store_permissions[i].word)) {
                continue;
            }
            known = true;
            uint32_t capability = store_permissions[i].capability;
            bool listed = (decided & capability) != 0;
            for (size_t row = 0; row < store_sheet_count; row++) {
                listed = listed || store_sheet_caps[row] == capability;
            }
            if (!listed && store_sheet_count < STORE_SHEET_ROWS - 1) {
                store_sheet_caps[store_sheet_count] = capability;
                store_sheet_choice[store_sheet_count] = STORE_CHOICE_ASK;
                store_sheet_count++;
            }
        }
        unknown = unknown || !known;
        word = *stop == ' ' ? stop + 1 : stop;
    }
    /* An update says so only next to something new to decide. */
    if (unknown && (!update || store_sheet_count != 0)) {
        store_sheet_caps[store_sheet_count] = 0;
        store_sheet_choice[store_sheet_count] = STORE_CHOICE_DENY;
        store_sheet_count++;
    }
}

/* INSTALL or UPDATE on ABOUT: the sheet, or straight to pkg. */
static void store_sheet_begin(const struct store_item *item, bool update) {
    store_sheet_fill(item, update);
    text_copy(store_sheet_id, sizeof(store_sheet_id), item->id);
    text_copy(store_sheet_name, sizeof(store_sheet_name), item->name);
    store_sheet_update = update;
    if (store_sheet_count == 0) {
        store_refresh_after = true;
        store_run(update ? "update" : "install", store_sheet_id);
        return;
    }
    store_sheet_focus = store_sheet_count; /* INSTALL */
    store_sheet_open = true;
}

static void store_sheet_confirm(void) {
    store_sheet_open = false;
    store_decide_allow = 0;
    store_decide_deny = 0;
    for (size_t row = 0; row < store_sheet_count; row++) {
        if (store_sheet_choice[row] == STORE_CHOICE_ALLOW) {
            store_decide_allow |= store_sheet_caps[row];
        } else if (store_sheet_choice[row] == STORE_CHOICE_DENY) {
            store_decide_deny |= store_sheet_caps[row];
        }
    }
    text_copy(store_decide_id, sizeof(store_decide_id), store_sheet_id);
    text_copy(store_decide_name, sizeof(store_decide_name),
              store_sheet_name);
    store_refresh_after = true;
    store_run(store_sheet_update ? "update" : "install", store_sheet_id);
    store_decide_pending = store_running
        && (store_decide_allow | store_decide_deny) != 0;
}

/* pkg installed the program: saves the sheet's choices. */
static void store_sheet_apply(void) {
    size_t account = accounts_current();
    if (account == ACCOUNT_NONE) {
        return;
    }
    uint8_t key[SHA256_DIGEST_SIZE];
    permission_store_key(store_decide_id, key);
    bool saved = true;
    for (uint32_t bit = 1; bit <= PERMISSION_CAPS_ALL && bit != 0;
         bit <<= 1) {
        bool allow = (store_decide_allow & bit) != 0;
        if (!allow && (store_decide_deny & bit) == 0) {
            continue;
        }
        if (!permission_grants_decide(account, key, store_decide_name, bit,
                                      allow, user_clock_stamp())) {
            saved = false;
        } else if (!allow) {
            /* An updated program may be running already. */
            (void)user_revoke_capabilities(account, key, bit);
        }
    }
    if (!saved) {
        text_copy(store_message, sizeof(store_message),
                  "INSTALLED, BUT YOUR PERMISSION CHOICES COULD NOT BE "
                  "SAVED. SET THEM IN THE SECURITY CENTER.");
        store_message_error = true;
    }
}

/* pkg ended (from app_job_report). */
static void store_finished(bool started, uint64_t exit_status) {
    if (store_line_length != 0) {
        store_line_done();
    }
    store_running = false;
    store_phase[0] = '\0';
    store_progress = -1;
    store_busy_id[0] = '\0';
    if (store_decide_pending) {
        store_decide_pending = false;
        if (started && exit_status == 0) {
            store_sheet_apply();
        }
    }
    if (!started) {
        text_copy(store_message, sizeof(store_message),
                  "/BIN/PKG COULD NOT START");
        store_message_error = true;
    } else if (exit_status != 0 && store_message[0] == '\0') {
        text_copy(store_message, sizeof(store_message),
                  exit_status == 128 + 9 ? "PKG WAS ENDED" : "PKG FAILED");
        store_message_error = true;
    }
    if (started && exit_status == 0 && store_listing
        && store_item_count != 0) {
        store_save_categories();
    }
    store_filter();
    if (store_refresh_after) {
        store_refresh_after = false;
        store_run("available", NULL);
    }
}

/* ---- Moving between pages */

static void store_go(enum store_page page) {
    store_page = page;
    store_scroll = 0;
    store_focus = STORE_FOCUS_PAGE;
    if (!store_running) {
        store_message[0] = '\0';
    }
}

static void store_open_list(size_t list) {
    store_list = list;
    store_selected = 0;
    store_first = 0;
    store_search_only = false;
    field_set(&store_search, "");
    store_go(STORE_PAGE_LIST);
    store_filter();
}

static void store_open_about(size_t index) {
    if (index >= store_item_count) {
        return;
    }
    text_copy(store_about_id, sizeof(store_about_id), store_items[index].id);
    store_about_from = store_page;
    store_about_button = 0;
    store_go(STORE_PAGE_ABOUT);
}

/* BACK and Escape: ABOUT goes back where it came from, LIST to HOME. */
static void store_back(void) {
    if (store_page == STORE_PAGE_ABOUT) {
        store_go(store_about_from);
        store_filter();
        return;
    }
    store_search_only = false;
    field_set(&store_search, "");
    store_go(STORE_PAGE_HOME);
    store_reveal = true;
}

/* The search field changed: typing shows the results on LIST. */
static void store_searched(void) {
    store_selected = 0;
    store_first = 0;
    if (store_search.length != 0 && store_page != STORE_PAGE_LIST) {
        store_search_only = true;
        store_go(STORE_PAGE_LIST);
    } else if (store_search.length == 0 && store_search_only) {
        store_search_only = false;
        store_go(STORE_PAGE_HOME);
    }
    store_filter();
}

/* ---- Buttons */

static const char *store_action_label(const struct store_item *item) {
    if (store_item_is(item, "update")) {
        return "UPDATE";
    }
    if (store_item_is(item, "needsopos")) {
        return "UPDATE OPOS";
    }
    if (store_item_is(item, "installed")) {
        return "INSTALLED";
    }
    return "INSTALL";
}

/* ABOUT's buttons: 0 INSTALL, UPDATE or UPDATE OPOS; 1 REMOVE. */
static bool store_about_enabled(size_t button) {
    const struct store_item *item = store_about_item();
    if (store_running || item == NULL) {
        return false;
    }
    return button == 0 ? !store_item_is(item, "installed")
                       : store_item_is(item, "installed")
                             || store_item_is(item, "update");
}

static void store_about_press(size_t button) {
    if (!store_about_enabled(button)) {
        return;
    }
    const struct store_item *item = store_about_item();
    if (button == 0 && store_item_is(item, "needsopos")) {
        settings_open_category(CATEGORY_UPDATES);
        return;
    }
    if (button == 0) {
        store_sheet_begin(item, store_item_is(item, "update"));
        return;
    }
    char id[64];
    text_copy(id, sizeof(id), item->id);
    store_refresh_after = true;
    store_run("remove", id);
}

static bool store_bar_enabled(size_t focus) {
    return !store_running
        && (focus == STORE_FOCUS_REFRESH || store_update_count != 0);
}

static void store_bar_press(size_t focus) {
    if (focus == STORE_FOCUS_PAGE || !store_bar_enabled(focus)) {
        return;
    }
    store_message[0] = '\0';
    if (focus == STORE_FOCUS_UPDATE_ALL) {
        store_refresh_after = true;
        store_run("update", NULL);
    } else {
        store_run("available", NULL);
    }
}

/* ---- Layout */

static struct rect store_back_rect(struct rect area) {
    return (struct rect){area.x + 16, area.y + 8, 6 * CHAR_WIDTH + 20, 30};
}

static struct rect store_search_rect(struct rect area) {
    struct rect back = store_back_rect(area);
    int64_t left = store_page == STORE_PAGE_HOME ? area.x + 16
                                                 : back.x + back.width + 8;
    return (struct rect){left, area.y + 8, area.x + area.width - 16 - left,
                         30};
}

/* REFRESH and UPDATE ALL, at the bottom right. */
static struct rect store_bar_rect(struct rect area, size_t focus) {
    int64_t update_width = 10 * CHAR_WIDTH + 20;
    int64_t refresh_width = 7 * CHAR_WIDTH + 20;
    int64_t right = area.x + area.width - 16;
    int64_t y = area.y + area.height - 42;
    if (focus == STORE_FOCUS_UPDATE_ALL) {
        return (struct rect){right - update_width, y, update_width, 32};
    }
    return (struct rect){right - update_width - 8 - refresh_width, y,
                         refresh_width, 32};
}

static bool store_error_shown(void) {
    return !store_running && store_message[0] != '\0' && store_message_error;
}

/* Where a page draws: below the search field, above the bottom bar (and
   the error box, when there is one). */
static struct rect store_page_rect(struct rect area) {
    int64_t top = area.y + 50;
    int64_t bottom = area.y + area.height - 52;
    if (store_error_shown()) {
        bottom -= STORE_ERROR_HEIGHT + 8;
    }
    return (struct rect){area.x + 16, top, area.width - 32,
                         bottom > top ? bottom - top : 0};
}

/* Drawing clipped to the page: HOME and ABOUT scroll under its edges. */
static void store_fill(struct rect page, struct rect box, uint8_t red,
                       uint8_t green, uint8_t blue) {
    int64_t top = box.y > page.y ? box.y : page.y;
    int64_t bottom = box.y + box.height < page.y + page.height
        ? box.y + box.height : page.y + page.height;
    if (bottom > top) {
        fill((struct rect){box.x, top, box.width, bottom - top},
             red, green, blue);
    }
}

static void store_text(struct rect page, int64_t x, int64_t y, int64_t width,
                       const char *text, uint8_t red, uint8_t green,
                       uint8_t blue) {
    if (y >= page.y && y + CHAR_HEIGHT <= page.y + page.height) {
        draw_text_clipped(x, y, width, text, red, green, blue);
    }
}

/* Word-wrapped text; returns the y below its last line. */
static int64_t store_wrapped(struct rect page, int64_t x, int64_t y,
                             int64_t width, const char *text, uint8_t red,
                             uint8_t green, uint8_t blue) {
    char piece[160];
    size_t columns = width > CHAR_WIDTH ? (size_t)(width / CHAR_WIDTH) : 1;
    if (columns >= sizeof(piece)) {
        columns = sizeof(piece) - 1;
    }
    size_t length = text_length(text);
    size_t start = 0;
    while (start < length) {
        size_t end = length - start > columns ? start + columns : length;
        if (end < length) {
            size_t space = end;
            while (space > start && text[space] != ' ') {
                space--;
            }
            if (space > start) {
                end = space;
            }
        }
        for (size_t i = start; i < end; i++) {
            piece[i - start] = text[i];
        }
        piece[end - start] = '\0';
        store_text(page, x, y, width, piece, red, green, blue);
        y += STORE_LINE;
        start = end;
        while (start < length && text[start] == ' ') {
            start++;
        }
    }
    return y;
}

/* A program's icon: its category's color and the first letter of its
   name. (Packages carry no icons yet.) */
static void store_icon(struct rect page, struct rect box,
                       const struct store_item *item) {
    const uint8_t *color = store_category_colors[store_item_category(item)];
    store_fill(page, box, color[0], color[1], color[2]);
    char letter[2] = {store_upper(item->name[0]), '\0'};
    store_text(page, box.x + (box.width - CHAR_WIDTH) / 2 + 1,
               box.y + (box.height - CHAR_HEIGHT) / 2, CHAR_WIDTH, letter,
               255, 255, 255);
}

/* The state of item in words ("" for one not installed) and its color. */
static void store_state_text(const struct store_item *item, char *state,
                             size_t capacity, uint8_t color[3]) {
    color[0] = 150, color[1] = 160, color[2] = 185;
    state[0] = '\0';
    if (store_running && store_busy_id[0] != '\0'
        && text_equals(item->id, text_length(item->id), store_busy_id)) {
        /* Being installed, updated or removed: the first word of @phase
           (DOWNLOADING, SAVING, INSTALLING) and the percent. */
        size_t used = 0;
        while (used < 16 && used + 1 < capacity && store_phase[used] >= 'A'
               && store_phase[used] <= 'Z') {
            state[used] = store_phase[used];
            used++;
        }
        state[used] = '\0';
        if (used == 0) {
            used = append_text(state, capacity, 0,
                               store_busy_remove ? "REMOVING" : "WORKING");
        }
        used = append_text(state, capacity, used,
                           store_progress >= 0 ? " " : "...");
        if (store_progress >= 0) {
            used = append_decimal(state, capacity, used,
                                  (uint64_t)store_progress);
            append_text(state, capacity, used, "%");
        }
        color[0] = 151, color[1] = 190, color[2] = 255;
    } else if (store_item_is(item, "update")) {
        size_t used = append_text(state, capacity, 0, "UPDATE FROM ");
        append_text(state, capacity, used, item->installed);
        color[0] = 240, color[1] = 210, color[2] = 120;
    } else if (store_item_is(item, "installed")) {
        text_copy(state, capacity, "INSTALLED");
        color[0] = 120, color[1] = 220, color[2] = 140;
    } else if (store_item_is(item, "needsopos")) {
        size_t used = append_text(state, capacity, 0, "NEEDS OPOS ");
        used = append_text(state, capacity, used, item->needs);
        append_text(state, capacity, used, " OR NEWER");
        color[0] = 255, color[1] = 150, color[2] = 120;
    }
}

/* "NETWORK, SHARED FILES" from the index's asks line. */
static void store_asks_text(const char *asks, char *out, size_t capacity) {
    static const char *const names[][2] = {
        {"net", "NETWORK"},
        {"clipboard.read", "READING THE CLIPBOARD"},
        {"files.shared", "SHARED FILES"},
        {"notifications", "NOTIFICATIONS"},
    };
    size_t used = 0;
    out[0] = '\0';
    bool any = false;
    const char *word = asks;
    while (*word != '\0') {
        const char *stop = word;
        while (*stop != '\0' && *stop != ' ') {
            stop++;
        }
        size_t length = (size_t)(stop - word);
        const char *label = NULL;
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (text_equals(word, length, names[i][0])) {
                label = names[i][1];
            }
        }
        if (label == NULL && !text_equals(word, length, "none")) {
            label = "SOMETHING THIS OPOS DOES NOT KNOW";
        }
        if (label != NULL) {
            used = append_text(out, capacity, used, any ? ", " : "");
            used = append_text(out, capacity, used, label);
            any = true;
        }
        word = *stop == ' ' ? stop + 1 : stop;
    }
    if (!any) {
        append_text(out, capacity, used,
                    asks[0] == '\0' ? "NOT LISTED"
                                    : "NOTHING BEYOND ITS OWN FILES");
    }
}

/* "12 KB", "3.4 MB" from a size in KB. */
static void store_size_text(const char *kb_text, char *out, size_t capacity) {
    uint64_t kb = 0;
    for (const char *c = kb_text; *c >= '0' && *c <= '9'; c++) {
        kb = kb * 10 + (uint64_t)(*c - '0');
    }
    if (kb < 1024) {
        size_t used = append_decimal(out, capacity, 0, kb);
        append_text(out, capacity, used, " KB");
        return;
    }
    uint64_t tenths = (kb * 10 + 512) / 1024;
    size_t used = append_decimal(out, capacity, 0, tenths / 10);
    used = append_text(out, capacity, used, ".");
    used = append_decimal(out, capacity, used, tenths % 10);
    append_text(out, capacity, used, " MB");
}

/* HOME: a banner for the first featured program, the featured tiles,
   then the category buttons. Rects are on screen, scrolled. */
struct store_home {
    size_t featured[STORE_FEATURED_MAX];
    size_t featured_count;
    struct rect banner; /* height 0 without featured programs */
    int64_t featured_heading;
    struct rect tiles[STORE_FEATURED_MAX];
    int64_t grid_heading;
    size_t grid_count;
    struct rect grid[STORE_GRID_MAX];
    int64_t height; /* of everything, unscrolled */
};

static void store_home_layout(struct rect page, struct store_home *home) {
    home->featured_count = store_featured(home->featured);
    int64_t top = page.y - store_scroll;
    int64_t y = top;
    home->banner = (struct rect){page.x, y, page.width, 0};
    if (home->featured_count != 0) {
        home->banner.height = 2 * STORE_LINE + 32;
        y += home->banner.height + 12;
        home->featured_heading = y;
        y += STORE_LINE + 4;
        int64_t width = (page.width - (STORE_FEATURED_MAX - 1) * 8)
                      / STORE_FEATURED_MAX;
        int64_t height = 32 + STORE_LINE + 22;
        for (size_t i = 0; i < home->featured_count; i++) {
            home->tiles[i] = (struct rect){page.x + (int64_t)i * (width + 8),
                                           y, width, height};
        }
        y += height + 14;
    }
    home->grid_heading = y;
    y += STORE_LINE + 4;
    home->grid_count = store_grid_count();
    int64_t width = (page.width - (STORE_GRID_COLUMNS - 1) * 8)
                  / STORE_GRID_COLUMNS;
    for (size_t i = 0; i < home->grid_count; i++) {
        home->grid[i] = (struct rect){
            page.x + (int64_t)(i % STORE_GRID_COLUMNS) * (width + 8),
            y + (int64_t)(i / STORE_GRID_COLUMNS) * 38, width, 32};
    }
    y += (int64_t)((home->grid_count + STORE_GRID_COLUMNS - 1)
                   / STORE_GRID_COLUMNS) * 38;
    home->height = y - top;
}

static struct rect store_home_focus_rect(const struct store_home *home,
                                         size_t focus) {
    return focus < home->featured_count
        ? home->tiles[focus] : home->grid[focus - home->featured_count];
}

/* Lays HOME out with the scroll kept in range (and the keyboard's choice
   in view after a key). */
static void store_home_fit(struct rect page, struct store_home *home) {
    store_home_layout(page, home);
    int64_t limit = home->height - page.height;
    int64_t want = store_scroll;
    size_t count = home->featured_count + home->grid_count;
    if (store_home_focus >= count) {
        store_home_focus = 0;
    }
    if (store_reveal && count != 0) {
        struct rect box = store_home_focus_rect(home, store_home_focus);
        int64_t over = box.y - (STORE_LINE + 4) - page.y; /* its heading */
        int64_t under = box.y + box.height - (page.y + page.height);
        if (store_home_focus == 0 && home->featured_count != 0) {
            over = home->banner.y - page.y; /* the top: show the banner */
        }
        if (over < 0) {
            want += over;
        } else if (under > 0) {
            want += under;
        }
    }
    store_reveal = false;
    if (want > limit) {
        want = limit;
    }
    if (want < 0) {
        want = 0;
    }
    if (want != store_scroll) {
        store_scroll = want;
        store_home_layout(page, home);
    }
}

/* LIST: the heading line, then rows. */
static struct rect store_row_rect(struct rect page, size_t index) {
    return (struct rect){page.x - 8,
                         page.y + STORE_LINE + 6
                             + (int64_t)index * STORE_ROW_HEIGHT,
                         page.width + 16, STORE_ROW_HEIGHT};
}

static size_t store_rows_fit(struct rect page) {
    int64_t room = page.height - STORE_LINE - 6;
    return room > 0 ? (size_t)(room / STORE_ROW_HEIGHT) : 0;
}

/* ABOUT: icon, name, publisher and summary, then its two buttons. */
#define STORE_ABOUT_HEADER (3 * STORE_LINE + 8)

static struct rect store_about_button_rect(struct rect page, size_t button) {
    int64_t y = page.y - store_scroll + STORE_ABOUT_HEADER + 8;
    int64_t action_width = 11 * CHAR_WIDTH + 20;
    return button == 0
        ? (struct rect){page.x, y, action_width, 32}
        : (struct rect){page.x + action_width + 8, y, 6 * CHAR_WIDTH + 20,
                        32};
}

/* ---- Drawing */

static void store_draw_home(struct rect page, bool focused) {
    struct store_home home;
    store_home_fit(page, &home);
    bool keyboard = focused && store_focus == STORE_FOCUS_PAGE;
    if (home.featured_count != 0) {
        const struct store_item *item = &store_items[home.featured[0]];
        const uint8_t *color =
            store_category_colors[store_item_category(item)];
        store_fill(page, home.banner, (uint8_t)(color[0] / 3 + 20),
                   (uint8_t)(color[1] / 3 + 24), (uint8_t)(color[2] / 3 + 36));
        struct rect icon = {home.banner.x + 16,
                            home.banner.y + (home.banner.height - 48) / 2, 48,
                            48};
        store_icon(page, icon, item);
        int64_t text_x = icon.x + icon.width + 16;
        int64_t text_width = home.banner.x + home.banner.width - 16 - text_x;
        store_text(page, text_x, home.banner.y + 16, text_width, item->name,
                   255, 255, 255);
        store_text(page, text_x, home.banner.y + 16 + STORE_LINE, text_width,
                   item->summary[0] != '\0' ? item->summary
                                            : item->description,
                   210, 220, 240);
        store_text(page, page.x, home.featured_heading, page.width,
                   "FEATURED", 151, 190, 255);
        for (size_t i = 0; i < home.featured_count; i++) {
            const struct store_item *tile_item = &store_items[home.featured[i]];
            struct rect tile = home.tiles[i];
            bool chosen = keyboard && store_home_focus == i;
            store_fill(page, tile, chosen ? 52 : 34, chosen ? 82 : 42,
                       chosen ? 140 : 64);
            store_icon(page, (struct rect){tile.x + (tile.width - 32) / 2,
                                           tile.y + 8, 32, 32},
                       tile_item);
            size_t length = text_length(tile_item->name);
            int64_t name_width = (int64_t)length * CHAR_WIDTH;
            if (name_width > tile.width - 12) {
                name_width = tile.width - 12;
            }
            store_text(page, tile.x + (tile.width - name_width) / 2,
                       tile.y + 8 + 32 + 8, tile.width - 12, tile_item->name,
                       230, 238, 255);
        }
    }
    store_text(page, page.x, home.grid_heading, page.width, "CATEGORIES",
               151, 190, 255);
    for (size_t i = 0; i < home.grid_count; i++) {
        size_t list = store_grid_lists[i];
        struct rect button = home.grid[i];
        bool chosen = keyboard
            && store_home_focus == home.featured_count + i;
        bool enabled = store_grid_enabled(list);
        if (!enabled) {
            store_fill(page, button, chosen ? 62 : 43, chosen ? 70 : 48,
                       chosen ? 92 : 60);
        } else {
            store_fill(page, button, chosen ? 70 : 43, chosen ? 100 : 56,
                       chosen ? 160 : 84);
        }
        char label[48];
        size_t used = append_text(label, sizeof(label), 0,
                                  store_list_name(list));
        size_t count = store_list_count(list);
        if (count != 0) {
            used = append_text(label, sizeof(label), used, " (");
            used = append_decimal(label, sizeof(label), used, count);
            append_text(label, sizeof(label), used, ")");
        }
        store_text(page, button.x + 10,
                   button.y + (button.height - CHAR_HEIGHT) / 2,
                   button.width - 20, label, enabled ? 240 : 110,
                   enabled ? 245 : 118, enabled ? 255 : 135);
    }
}

static void store_draw_list(struct rect page, bool focused) {
    store_filter();
    char title[96];
    size_t used;
    if (store_search.length != 0) {
        used = append_text(title, sizeof(title), 0, "RESULTS FOR \"");
        used = append_text(title, sizeof(title), used, store_search.text);
        used = append_text(title, sizeof(title), used, "\"");
    } else {
        used = append_text(title, sizeof(title), 0,
                           store_list_name(store_list));
    }
    used = append_text(title, sizeof(title), used, "  -  ");
    used = append_decimal(title, sizeof(title), used, store_shown_count);
    append_text(title, sizeof(title), used,
                store_shown_count == 1 ? " PROGRAM" : " PROGRAMS");
    store_text(page, page.x, page.y, page.width, title, 151, 190, 255);
    size_t fit = store_rows_fit(page);
    if (store_selected < store_first) {
        store_first = store_selected;
    } else if (fit != 0 && store_selected >= store_first + fit) {
        store_first = store_selected + 1 - fit;
    }
    if (store_first >= store_shown_count) {
        store_first = 0;
    }
    for (size_t i = store_first; i < store_shown_count && i - store_first < fit;
         i++) {
        const struct store_item *item = &store_items[store_shown[i]];
        struct rect row = store_row_rect(page, i - store_first);
        if (i == store_selected) {
            bool keyboard = focused && store_focus == STORE_FOCUS_PAGE;
            fill(row, keyboard ? 52 : 40, keyboard ? 82 : 52,
                 keyboard ? 140 : 80);
        }
        store_icon(page, (struct rect){page.x, row.y + (row.height - 32) / 2,
                                       32, 32},
                   item);
        int64_t text_x = page.x + 44;
        int64_t text_width = page.x + page.width - text_x;
        char state[48];
        uint8_t color[3];
        store_state_text(item, state, sizeof(state), color);
        int64_t state_width = (int64_t)text_length(state) * CHAR_WIDTH;
        if (state_width > text_width / 2) {
            state_width = text_width / 2;
        }
        int64_t name_width = text_width - state_width
                           - (state_width != 0 ? CHAR_WIDTH : 0);
        draw_text_clipped(text_x, row.y + 4, name_width, item->name, 230, 238,
                          255);
        if (state_width != 0) {
            draw_text_clipped(text_x + text_width - state_width, row.y + 4,
                              state_width, state, color[0], color[1],
                              color[2]);
        }
        draw_text_clipped(text_x, row.y + 4 + STORE_LINE, text_width,
                          item->summary[0] != '\0' ? item->summary
                                                   : item->description,
                          160, 170, 195);
    }
    if (store_shown_count == 0 && !store_running) {
        store_wrapped(page, page.x, page.y + STORE_LINE + 12, page.width,
                      store_search.length != 0
                          ? "NO PROGRAM IN THE STORE MATCHES THAT."
                      : store_list == STORE_LIST_INSTALLED
                          ? "YOU HAVE NOTHING FROM THE OPOS STORE YET."
                          : "NOTHING THIS OPOS CAN RUN IS HERE YET.",
                      200, 214, 255);
    }
}

static void store_draw_about(struct rect page, bool focused) {
    const struct store_item *item = store_about_item();
    if (item == NULL) {
        store_about_height = 0;
        store_scroll = 0;
        store_text(page, page.x, page.y, page.width,
                   store_running ? "READING THE STORE..."
                                 : "THIS PROGRAM IS NO LONGER IN THE STORE.",
                   200, 214, 255);
        return;
    }
    int64_t limit = store_about_height - page.height;
    if (store_scroll > limit) {
        store_scroll = limit;
    }
    if (store_scroll < 0) {
        store_scroll = 0;
    }
    int64_t top = page.y - store_scroll;
    store_icon(page, (struct rect){page.x, top + 4, 56, 56}, item);
    int64_t text_x = page.x + 72;
    int64_t text_width = page.x + page.width - text_x;
    store_text(page, text_x, top + 4, text_width, item->name, 255, 255, 255);
    store_text(page, text_x, top + 4 + STORE_LINE, text_width,
               item->publisher, 170, 180, 205);
    store_text(page, text_x, top + 4 + 2 * STORE_LINE, text_width,
               item->summary, 210, 218, 235);
    for (size_t i = 0; i < 2; i++) {
        struct rect button = store_about_button_rect(page, i);
        if (button.y < page.y || button.y + button.height
                                     > page.y + page.height) {
            continue;
        }
        const char *label = i == 0 ? store_action_label(item) : "REMOVE";
        if (!store_about_enabled(i)) {
            draw_text_button(button, label, false);
        } else {
            draw_button(button, label, focused
                        && store_focus == STORE_FOCUS_PAGE
                        && store_about_button == i);
        }
    }
    struct rect remove = store_about_button_rect(page, 1);
    char state[48];
    uint8_t color[3];
    store_state_text(item, state, sizeof(state), color);
    if (store_item_is(item, "installed") && !store_running) {
        /* Its button already says INSTALLED: say which version. */
        size_t used = append_text(state, sizeof(state), 0, "VERSION ");
        append_text(state, sizeof(state), used, item->installed);
    }
    store_text(page, remove.x + remove.width + 16,
               remove.y + (remove.height - CHAR_HEIGHT) / 2,
               page.x + page.width - (remove.x + remove.width + 16), state,
               color[0], color[1], color[2]);
    /* The overview: one line per fact. */
    char size[24];
    store_size_text(item->size, size, sizeof(size));
    char requires[32];
    if (item->requires[0] != '\0') {
        size_t used = append_text(requires, sizeof(requires), 0, "OPOS ");
        used = append_text(requires, sizeof(requires), used, item->requires);
        append_text(requires, sizeof(requires), used, " OR NEWER");
    } else {
        text_copy(requires, sizeof(requires), "ANY OPOS");
    }
    char asks[128];
    store_asks_text(item->asks, asks, sizeof(asks));
    const char *const facts[][2] = {
        {"CATEGORY", store_list_name(store_item_category(item))},
        {"VERSION", item->version},
        {"SIZE", size},
        {"LICENSE", item->license[0] != '\0' ? item->license : "NOT LISTED"},
        {"PUBLISHER", item->publisher},
        {"NEEDS", requires},
        {"MAY ASK FOR", asks},
        {"ID", item->id},
    };
    size_t fact_count = sizeof(facts) / sizeof(facts[0]);
    int64_t y = remove.y + remove.height + 16;
    struct rect box = {page.x, y, page.width,
                       (int64_t)fact_count * STORE_LINE + 16};
    store_fill(page, box, 32, 40, 62);
    int64_t label_width = 12 * CHAR_WIDTH;
    for (size_t i = 0; i < fact_count; i++) {
        int64_t line = box.y + 8 + (int64_t)i * STORE_LINE;
        store_text(page, box.x + 10, line, label_width, facts[i][0], 150, 160,
                   185);
        store_text(page, box.x + 10 + label_width, line,
                   box.width - 20 - label_width, facts[i][1], 225, 232, 248);
    }
    y = box.y + box.height + 16;
    store_text(page, page.x, y, page.width, "ABOUT THIS PROGRAM", 151, 190,
               255);
    y += STORE_LINE + 4;
    y = store_wrapped(page, page.x, y, page.width,
                      item->description[0] != '\0' ? item->description
                      : item->summary[0] != '\0' ? item->summary
                      : "THE STORE HAS NO DESCRIPTION OF THIS PROGRAM.",
                      210, 218, 235);
    store_about_height = y + 8 - top;
}

static void store_draw_sheet(struct rect area, bool focused);

static void draw_store(struct rect area, bool focused) {
    fill(area, 24, 30, 46);
    struct rect page = store_page_rect(area);
    if (store_item_count == 0 && store_page != STORE_PAGE_ABOUT) {
        store_wrapped(page, page.x, page.y, page.width,
                      store_running ? "READING THE STORE..."
                      : store_message_error
                          ? "THE STORE COULD NOT BE READ. REFRESH TO TRY "
                            "AGAIN."
                          : "NOTHING THIS OPOS CAN RUN IS IN THE STORE YET.",
                      200, 214, 255);
    } else if (store_page == STORE_PAGE_HOME) {
        store_draw_home(page, focused);
    } else if (store_page == STORE_PAGE_LIST) {
        store_draw_list(page, focused);
    } else {
        store_draw_about(page, focused);
    }
    /* The search field (and BACK), above the page. */
    if (store_page != STORE_PAGE_HOME) {
        draw_button(store_back_rect(area), "< BACK", false);
    }
    struct rect search = store_search_rect(area);
    bool typing = focused && store_focus == STORE_FOCUS_PAGE
               && store_page != STORE_PAGE_ABOUT;
    draw_field(search, &store_search, typing);
    if (store_search.length == 0) {
        draw_text_clipped(search.x + 8 + (typing ? CHAR_WIDTH : 0),
                          search.y + (search.height - CHAR_HEIGHT) / 2,
                          search.width - 16 - CHAR_WIDTH,
                          "SEARCH THE OPOS STORE", 110, 120, 150);
    }
    /* An error, in full above the bottom bar. */
    struct rect refresh = store_bar_rect(area, STORE_FOCUS_REFRESH);
    if (store_error_shown()) {
        struct rect box = {area.x + 16, refresh.y - 8 - STORE_ERROR_HEIGHT,
                           area.width - 32, STORE_ERROR_HEIGHT};
        fill(box, 62, 32, 40);
        (void)draw_wrapped(box.x + 10, box.y + 6, box.width - 20,
                           box.y + box.height, store_message, 255, 170, 170);
    }
    /* The bottom bar: what is happening, REFRESH and UPDATE ALL. */
    int64_t x = area.x + 16;
    int64_t width = refresh.x - 16 - x;
    int64_t text_y = refresh.y + (refresh.height - CHAR_HEIGHT) / 2;
    char status[STORE_TEXT];
    if (store_running) {
        text_copy(status, sizeof(status),
                  store_phase[0] != '\0' ? store_phase : "WORKING...");
    } else if (store_message[0] != '\0' && !store_message_error) {
        text_copy(status, sizeof(status), store_message);
    } else if (store_update_count != 0) {
        size_t used = append_decimal(status, sizeof(status), 0,
                                     store_update_count);
        append_text(status, sizeof(status), used,
                    store_update_count == 1 ? " UPDATE AVAILABLE"
                                            : " UPDATES AVAILABLE");
    } else {
        text_copy(status, sizeof(status), "INSTALLING IS FOR YOUR ACCOUNT.");
    }
    if (store_running && store_progress >= 0 && width > 12 * CHAR_WIDTH) {
        /* A progress bar and the percent at the right of the status. */
        int64_t bar_width = width / 3 < 200 ? width / 3 : 200;
        struct rect bar = {x + width - bar_width - 5 * CHAR_WIDTH,
                           text_y - 2, bar_width, CHAR_HEIGHT + 4};
        fill(bar, 40, 48, 70);
        fill((struct rect){bar.x, bar.y, bar.width * store_progress / 100,
                           bar.height},
             90, 160, 240);
        char percent[8];
        size_t used = append_decimal(percent, sizeof(percent), 0,
                                     (uint64_t)store_progress);
        append_text(percent, sizeof(percent), used, "%");
        draw_text_clipped(bar.x + bar.width + CHAR_WIDTH, text_y,
                          4 * CHAR_WIDTH, percent, 230, 238, 255);
        width = bar.x - x - CHAR_WIDTH;
    }
    draw_text_clipped(x, text_y, width, status, 151, 190, 255);
    for (size_t focus = STORE_FOCUS_REFRESH; focus < STORE_FOCUS_COUNT;
         focus++) {
        struct rect button = store_bar_rect(area, focus);
        const char *label = focus == STORE_FOCUS_REFRESH ? "REFRESH"
                                                         : "UPDATE ALL";
        if (!store_bar_enabled(focus)) {
            draw_text_button(button, label, false);
        } else {
            draw_button(button, label, focused && store_focus == focus);
        }
    }
    if (store_sheet_open) {
        store_draw_sheet(area, focused);
    }
}

/* ---- Drawing and using the permissions sheet */

#define STORE_SHEET_BUTTON 30

struct store_sheet_layout {
    struct rect box;
    int64_t header_y;
    struct rect rows[STORE_SHEET_ROWS];
    struct rect choices[STORE_SHEET_ROWS][STORE_CHOICES];
    int64_t note_y;
    struct rect install;
    struct rect cancel;
};

static const char *const store_choice_labels[STORE_CHOICES] = {
    "ALLOW", "DENY", "ASK WHEN NEEDED",
};

static void store_sheet_layout(struct rect area,
                               struct store_sheet_layout *layout) {
    int64_t width = area.width - 32 < 820 ? area.width - 32 : 820;
    int64_t choice_widths[STORE_CHOICES];
    int64_t choices_width = 0;
    for (size_t i = 0; i < STORE_CHOICES; i++) {
        choice_widths[i] =
            (int64_t)text_length(store_choice_labels[i]) * CHAR_WIDTH + 20;
        choices_width += choice_widths[i] + (i != 0 ? 6 : 0);
    }
    /* The choices go right of the text when its longest line fits, else
       below it. */
    size_t longest = 0;
    for (size_t i = 0; i < sizeof(store_permissions)
                               / sizeof(store_permissions[0]);
         i++) {
        size_t length = text_length(store_permissions[i].detail);
        longest = length > longest ? length : longest;
    }
    bool beside = width - 60 >= choices_width + (int64_t)longest * CHAR_WIDTH;
    int64_t row_height = beside ? 2 * STORE_LINE + 14
                                : 2 * STORE_LINE + STORE_SHEET_BUTTON + 18;
    int64_t height = 20 + 56 + 16 + (int64_t)store_sheet_count * row_height
                   + 12 + 2 * STORE_LINE + 12 + 32 + 20;
    layout->box = (struct rect){area.x + (area.width - width) / 2,
                                area.y + (area.height - height) / 2, width,
                                height};
    if (layout->box.y < area.y + 8) {
        layout->box.y = area.y + 8;
    }
    struct rect box = layout->box;
    layout->header_y = box.y + 20;
    int64_t y = layout->header_y + 56 + 16;
    for (size_t row = 0; row < store_sheet_count; row++) {
        layout->rows[row] = (struct rect){box.x + 12, y, box.width - 24,
                                          row_height - 4};
        int64_t x = beside ? box.x + box.width - 20 - choices_width
                           : box.x + 20;
        int64_t top = beside
            ? y + (row_height - 4 - STORE_SHEET_BUTTON) / 2
            : y + 2 * STORE_LINE + 8;
        for (size_t i = 0; i < STORE_CHOICES; i++) {
            layout->choices[row][i] = (struct rect){x, top, choice_widths[i],
                                                    STORE_SHEET_BUTTON};
            x += choice_widths[i] + 6;
        }
        y += row_height;
    }
    layout->note_y = y + 12;
    int64_t install_width = 7 * CHAR_WIDTH + 20;
    int64_t cancel_width = 6 * CHAR_WIDTH + 20;
    int64_t button_y = box.y + box.height - 20 - 32;
    layout->cancel = (struct rect){box.x + box.width - 20 - cancel_width,
                                   button_y, cancel_width, 32};
    layout->install = (struct rect){layout->cancel.x - 8 - install_width,
                                    button_y, install_width, 32};
}

static void store_draw_sheet(struct rect area, bool focused) {
    struct store_sheet_layout layout;
    store_sheet_layout(area, &layout);
    struct rect box = layout.box;
    fill(box, 90, 120, 190);
    fill((struct rect){box.x + 2, box.y + 2, box.width - 4, box.height - 4},
         30, 38, 60);
    const struct store_item *item = store_about_item();
    struct rect icon = {box.x + 20, layout.header_y, 56, 56};
    if (item != NULL) {
        store_icon(area, icon, item);
    }
    int64_t text_x = icon.x + icon.width + 16;
    int64_t text_width = box.x + box.width - 20 - text_x;
    draw_text_clipped(text_x, layout.header_y + 6, text_width,
                      store_sheet_name, 255, 255, 255);
    draw_text_clipped(text_x, layout.header_y + 6 + STORE_LINE, text_width,
                      store_sheet_update ? "MAY NOW ASK TO USE:"
                                         : "MAY ASK TO USE:",
                      170, 180, 205);
    for (size_t row = 0; row < store_sheet_count; row++) {
        struct rect line = layout.rows[row];
        bool focus = focused && store_sheet_focus == row;
        fill(line, focus ? 48 : 38, focus ? 60 : 47, focus ? 92 : 72);
        uint32_t capability = store_sheet_caps[row];
        const char *label = "SOMETHING THIS OPOS DOES NOT KNOW";
        const char *detail = "IT CANNOT BE GIVEN; THE PROGRAM MAY NOT WORK "
                             "FULLY.";
        for (size_t i = 0; i < sizeof(store_permissions)
                                   / sizeof(store_permissions[0]);
             i++) {
            if (capability != 0
                && store_permissions[i].capability == capability) {
                label = store_permissions[i].label;
                detail = store_permissions[i].detail;
            }
        }
        int64_t right = capability != 0
                            && layout.choices[row][0].y == line.y
                                   + (line.height - STORE_SHEET_BUTTON) / 2
                        ? layout.choices[row][0].x - 12
                        : line.x + line.width - 8;
        draw_text_clipped(line.x + 8, line.y + 6, right - line.x - 8, label,
                          240, 245, 255);
        draw_text_clipped(line.x + 8, line.y + 6 + STORE_LINE,
                          right - line.x - 8, detail, 170, 180, 205);
        if (capability == 0) {
            continue;
        }
        for (size_t i = 0; i < STORE_CHOICES; i++) {
            struct rect button = layout.choices[row][i];
            if (store_sheet_choice[row] == i) {
                fill(button, 70, 100, 160);
                draw_text_clipped(button.x + 10,
                                  button.y + (button.height - CHAR_HEIGHT) / 2,
                                  button.width - 20, store_choice_labels[i],
                                  255, 255, 255);
            } else {
                fill(button, 43, 52, 78);
                draw_text_clipped(button.x + 10,
                                  button.y + (button.height - CHAR_HEIGHT) / 2,
                                  button.width - 20, store_choice_labels[i],
                                  150, 160, 185);
            }
        }
    }
    (void)draw_wrapped(box.x + 20, layout.note_y, box.width - 40,
                       layout.install.y - 4,
                       "ASK WHEN NEEDED: THE PROGRAM ASKS YOU THE FIRST TIME "
                       "IT NEEDS IT. CHANGE ANY OF THIS LATER IN THE "
                       "SECURITY CENTER.",
                       150, 160, 185);
    draw_button(layout.install, store_sheet_update ? "UPDATE" : "INSTALL",
                focused && store_sheet_focus == store_sheet_count);
    draw_button(layout.cancel, "CANCEL",
                focused && store_sheet_focus == store_sheet_count + 1);
}

static void store_sheet_press(size_t focus) {
    if (focus == store_sheet_count) {
        store_sheet_confirm();
    } else if (focus == store_sheet_count + 1) {
        store_sheet_open = false;
    }
}

static void store_sheet_key(char character) {
    size_t stops = store_sheet_count + 2;
    if (character == KEY_ESCAPE) {
        store_sheet_open = false;
    } else if (character == '\t' || character == KEY_DOWN) {
        store_sheet_focus = (store_sheet_focus + 1) % stops;
    } else if (character == KEY_UP) {
        store_sheet_focus = (store_sheet_focus + stops - 1) % stops;
    } else if (character == KEY_LEFT || character == KEY_RIGHT) {
        if (store_sheet_focus >= store_sheet_count) {
            store_sheet_focus = store_sheet_focus == store_sheet_count
                ? store_sheet_count + 1 : store_sheet_count;
        } else if (store_sheet_caps[store_sheet_focus] != 0) {
            uint8_t *choice = &store_sheet_choice[store_sheet_focus];
            *choice = character == KEY_RIGHT
                ? (uint8_t)((*choice + 1) % STORE_CHOICES)
                : (uint8_t)((*choice + STORE_CHOICES - 1) % STORE_CHOICES);
        }
    } else if (character == '\n' || character == ' ') {
        if (store_sheet_focus >= store_sheet_count) {
            store_sheet_press(store_sheet_focus);
        } else {
            store_sheet_focus++;
        }
    }
}

static void store_sheet_click(struct rect area, int32_t x, int32_t y) {
    struct store_sheet_layout layout;
    store_sheet_layout(area, &layout);
    for (size_t row = 0; row < store_sheet_count; row++) {
        if (store_sheet_caps[row] == 0) {
            continue;
        }
        for (size_t i = 0; i < STORE_CHOICES; i++) {
            if (rect_contains(layout.choices[row][i], x, y)) {
                store_sheet_choice[row] = (uint8_t)i;
                store_sheet_focus = row;
                return;
            }
        }
    }
    if (rect_contains(layout.install, x, y)) {
        store_sheet_press(store_sheet_count);
    } else if (rect_contains(layout.cancel, x, y)) {
        store_sheet_press(store_sheet_count + 1);
    }
}

/* ---- Keys, clicks and the wheel */

static void store_home_activate(size_t focus) {
    size_t featured[STORE_FEATURED_MAX];
    size_t featured_count = store_featured(featured);
    if (focus < featured_count) {
        store_open_about(featured[focus]);
        return;
    }
    focus -= featured_count;
    if (focus < store_grid_count() && store_grid_enabled(
                                          store_grid_lists[focus])) {
        store_open_list(store_grid_lists[focus]);
    }
}

/* Arrows on HOME: across the featured tiles, then the category buttons
   (three to a row). */
static void store_home_move(char key) {
    size_t featured[STORE_FEATURED_MAX];
    size_t tiles = store_featured(featured);
    size_t count = tiles + store_grid_count();
    size_t focus = store_home_focus < count ? store_home_focus : 0;
    if (key == KEY_RIGHT && focus + 1 < count) {
        focus++;
    } else if (key == KEY_LEFT && focus > 0) {
        focus--;
    } else if (key == KEY_DOWN) {
        if (focus < tiles) {
            focus = tiles < count ? tiles : focus;
        } else if (focus + STORE_GRID_COLUMNS < count) {
            focus += STORE_GRID_COLUMNS;
        }
    } else if (key == KEY_UP) {
        if (focus >= tiles + STORE_GRID_COLUMNS) {
            focus -= STORE_GRID_COLUMNS;
        } else if (focus >= tiles && tiles != 0) {
            focus = 0;
        }
    }
    store_home_focus = focus;
    store_reveal = true;
}

static void store_list_move(char key) {
    store_filter();
    size_t page = 5;
    if (key == KEY_UP && store_selected > 0) {
        store_selected--;
    } else if (key == KEY_DOWN && store_selected + 1 < store_shown_count) {
        store_selected++;
    } else if (key == KEY_PAGE_UP) {
        store_selected = store_selected > page ? store_selected - page : 0;
    } else if (key == KEY_PAGE_DOWN && store_shown_count != 0) {
        store_selected = store_selected + page < store_shown_count
            ? store_selected + page : store_shown_count - 1;
    } else if (key == KEY_HOME) {
        store_selected = 0;
    } else if (key == KEY_END && store_shown_count != 0) {
        store_selected = store_shown_count - 1;
    }
}

static bool store_navigation_key(char key) {
    return key == KEY_UP || key == KEY_DOWN || key == KEY_LEFT
        || key == KEY_RIGHT || key == KEY_PAGE_UP || key == KEY_PAGE_DOWN
        || key == KEY_HOME || key == KEY_END;
}

static void store_key(char character) {
    if (store_sheet_open) {
        store_sheet_key(character);
        return;
    }
    if (character == '\t') {
        store_focus = (store_focus + 1) % STORE_FOCUS_COUNT;
        return;
    }
    if (store_focus != STORE_FOCUS_PAGE) {
        if (character == '\n' || character == ' ') {
            store_bar_press(store_focus);
        } else if (character == KEY_LEFT || character == KEY_RIGHT) {
            store_focus = store_focus == STORE_FOCUS_REFRESH
                ? STORE_FOCUS_UPDATE_ALL : STORE_FOCUS_REFRESH;
        } else if (character == KEY_ESCAPE) {
            store_focus = STORE_FOCUS_PAGE;
        }
        return;
    }
    if (character == KEY_ESCAPE) {
        if (store_page != STORE_PAGE_HOME) {
            store_back();
        }
        return;
    }
    if (store_navigation_key(character) || character == '\n') {
        if (store_page == STORE_PAGE_HOME) {
            if (character == '\n') {
                store_home_activate(store_home_focus);
            } else {
                store_home_move(character);
            }
        } else if (store_page == STORE_PAGE_LIST) {
            if (character == '\n') {
                store_filter();
                if (store_selected < store_shown_count) {
                    store_open_about(store_shown[store_selected]);
                }
            } else {
                store_list_move(character);
            }
        } else if (character == KEY_LEFT || character == KEY_RIGHT) {
            store_about_button = 1 - store_about_button;
        } else if (character == '\n') {
            store_about_press(store_about_button);
        } else {
            int64_t step = character == KEY_UP ? -STORE_LINE
                : character == KEY_DOWN ? STORE_LINE
                : character == KEY_PAGE_UP ? -8 * STORE_LINE
                : character == KEY_PAGE_DOWN ? 8 * STORE_LINE
                : character == KEY_HOME ? -store_about_height
                : store_about_height;
            store_scroll += step; /* kept in range when drawn */
            if (store_scroll < 0) {
                store_scroll = 0;
            }
        }
        return;
    }
    if (character == ' ' && store_search.length == 0) {
        if (store_page == STORE_PAGE_ABOUT) {
            store_about_press(store_about_button);
        }
        return;
    }
    if (field_key(&store_search, character)) {
        store_searched();
    }
}

static void store_click(struct rect area, int32_t x, int32_t y) {
    if (store_sheet_open) {
        store_sheet_click(area, x, y);
        return;
    }
    if (store_page != STORE_PAGE_HOME
        && rect_contains(store_back_rect(area), x, y)) {
        store_back();
        return;
    }
    if (rect_contains(store_search_rect(area), x, y)) {
        store_focus = STORE_FOCUS_PAGE;
        return;
    }
    for (size_t focus = STORE_FOCUS_REFRESH; focus < STORE_FOCUS_COUNT;
         focus++) {
        if (rect_contains(store_bar_rect(area, focus), x, y)) {
            store_focus = focus;
            store_bar_press(focus);
            return;
        }
    }
    struct rect page = store_page_rect(area);
    if (!rect_contains(page, x, y) && store_page != STORE_PAGE_LIST) {
        return;
    }
    store_focus = STORE_FOCUS_PAGE;
    if (store_page == STORE_PAGE_HOME) {
        struct store_home home;
        store_home_fit(page, &home);
        if (home.featured_count != 0 && rect_contains(home.banner, x, y)) {
            store_open_about(home.featured[0]);
            return;
        }
        for (size_t i = 0; i < home.featured_count + home.grid_count; i++) {
            if (rect_contains(store_home_focus_rect(&home, i), x, y)) {
                store_home_focus = i;
                store_home_activate(i);
                return;
            }
        }
    } else if (store_page == STORE_PAGE_LIST) {
        store_filter();
        size_t fit = store_rows_fit(page);
        for (size_t i = store_first;
             i < store_shown_count && i - store_first < fit; i++) {
            if (rect_contains(store_row_rect(page, i - store_first), x, y)) {
                store_selected = i;
                store_open_about(store_shown[i]);
                return;
            }
        }
    } else {
        for (size_t i = 0; i < 2; i++) {
            if (rect_contains(store_about_button_rect(page, i), x, y)) {
                store_about_button = i;
                store_about_press(i);
                return;
            }
        }
    }
}

/* The wheel (positive notches scroll up). */
static bool store_wheel(struct rect area, int32_t notches) {
    if (store_sheet_open) {
        return false;
    }
    struct rect page = store_page_rect(area);
    if (store_page == STORE_PAGE_LIST) {
        store_filter();
        size_t fit = store_rows_fit(page);
        if (fit == 0 || store_shown_count <= fit) {
            return false;
        }
        int64_t first = (int64_t)store_first - (int64_t)notches;
        int64_t last = (int64_t)(store_shown_count - fit);
        store_first = first < 0 ? 0 : first > last ? (size_t)last
                                                   : (size_t)first;
        /* The selection moves along, so drawing keeps this position. */
        if (store_selected < store_first) {
            store_selected = store_first;
        } else if (store_selected >= store_first + fit) {
            store_selected = store_first + fit - 1;
        }
        return true;
    }
    int64_t before = store_scroll;
    store_scroll -= (int64_t)notches * 3 * STORE_LINE;
    if (store_scroll < 0) {
        store_scroll = 0;
    }
    if (store_page == STORE_PAGE_HOME) {
        struct store_home home;
        store_home_fit(page, &home);
    } else if (store_scroll > store_about_height - page.height) {
        store_scroll = store_about_height > page.height
            ? store_about_height - page.height : 0;
    }
    return store_scroll != before;
}

/*
 * The desktop's side of programs, once per pass: opens and frees windows,
 * ends programs that ignore a close, shows output, reports ended jobs.
 * Returns true when the screen needs drawing.
 */
static bool apps_poll(void) {
    bool redraw = false;
    uint64_t now = timer_ticks();
    if (app_permission.owner != 0 && app_permission.withdrawn) {
        if (protected_active
            && protected_action == PROTECTED_ACTION_APP_PERMISSION) {
            protected_active = false;
            protected_action = PROTECTED_ACTION_NONE;
        }
        app_permission.owner = 0;
        app_permission.result = 0;
        app_permission.open_pending = false;
        app_permission.withdrawn = false;
        redraw = true;
    } else if (app_permission.owner != 0 && app_permission.open_pending
               && app_permission.result == 0 && !protected_active
               && !login_active) {
        app_permission.open_pending = false;
        app_permission.opened_tick = now;
        protected_action = PROTECTED_ACTION_APP_PERMISSION;
        protected_grant = PROTECTED_ACTION_NONE;
        protected_active = true;
        system_sound_play(SYSTEM_SOUND_WARNING);
        start_menu_open = false;
        programs_open = false;
        redraw = true;
    }
    if (files_picker.owner != 0 && files_picker.result == 0
        && files_picker.open_pending) {
        files_picker.open_pending = false;
        files_picker.opened_files = !windows[WINDOW_FILES].open;
        window_open(WINDOW_FILES);
        char home[FILES_PATH_CAPACITY];
        size_t length = accounts_home_path(NULL, home, sizeof(home));
        size_t start = 0;
        while (files_picker.start_folder[start] != '\0') {
            start++;
        }
        if (start != 0 && files_visit(files_picker.start_folder, start)) {
            /* The folder of the file being saved again. */
        } else if (length != 0) {
            (void)files_visit(home, length);
        }
        files_menu_open = false;
        files_prompt_kind = FILES_PROMPT_NONE;
        files_marks_clear();
        redraw = true;
    }
    if (files_picker.finished && files_picker.owner == 0) {
        files_picker.finished = false;
        if (files_picker.opened_files && windows[WINDOW_FILES].open) {
            window_close(WINDOW_FILES);
        }
        files_picker.opened_files = false;
        for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
            if (app_windows[slot].owner == files_picker.finished_owner
                && windows[WINDOW_APP + slot].open) {
                window_raise(WINDOW_APP + slot);
            }
        }
        redraw = true;
    }
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        struct app_window *window = &app_windows[slot];
        if (window->owner == 0) {
            continue;
        }
        if (window->owner_exited) {
            app_window_release(slot);
            redraw = true;
            continue;
        }
        if (window->open_pending) {
            app_window_open(slot);
            redraw = true;
        }
        if (window->closed && now - window->close_tick
                                  > APP_CLOSE_GRACE_TICKS) {
            (void)user_process_kill(window->owner);
        }
        if (window->dirty) {
            window->dirty = false;
            redraw = true;
        }
    }
    if (updates_output_count != 0) {
        updates_output_drain();
        redraw = true;
    }
    if (store_output_count != 0) {
        store_output_drain();
        redraw = true;
    }
    if (app_terminal_wanted != NULL) {
        struct app_job *job = app_terminal_wanted;
        app_terminal_wanted = NULL;
        if (job->used) {
            app_terminal_show(job);
            redraw = true;
        }
    }
    if (app_output_count != 0) {
        if (app_output_windowless && !windows[WINDOW_TERMINAL].open
            && !apps_stopping) {
            window_open(WINDOW_TERMINAL);
        }
        app_output_windowless = false;
        while (app_output_count != 0) {
            terminal_output_put(app_output[app_output_head]);
            app_output_head = (app_output_head + 1) % APP_OUTPUT_CAPACITY;
            app_output_count--;
        }
        redraw = true;
    }
    if (windows[WINDOW_TASKS].open
        && now - tasks_sample_tick >= TASKS_SAMPLE_TICKS) {
        tasks_sample();
        redraw = true;
    }
    /* Answers given in a prompt meanwhile appear within two seconds. */
    if (windows[WINDOW_SECURITY].open
        && now - security_loaded_tick >= 200) {
        security_reload();
        redraw = true;
    }
    if (app_input_readers != app_input_readers_drawn) {
        app_input_readers_drawn = app_input_readers;
        redraw = true;
    }
    for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
        struct app_job *job = &app_jobs[i];
        if (job->used && __atomic_load_n(&job->finished, __ATOMIC_ACQUIRE)) {
            app_job_report(job);
            job->used = false;
            redraw = true;
        }
    }
    return redraw;
}

/*
 * Log out, the shell: every program ends first (they run as the account
 * that is leaving). Ending wakes programs from any wait; this gives them
 * up to 3 seconds in case one is stuck in the kernel anyway.
 */
static void apps_stop_all(void) {
    apps_stopping = true;
    uint64_t deadline = timer_ticks() + APP_CLOSE_GRACE_TICKS;
    for (;;) {
        bool running = user_process_kill_all() != 0;
        for (size_t i = 0; i < APP_JOB_CAPACITY; i++) {
            if (app_jobs[i].used && !app_jobs[i].finished) {
                running = true;
            }
        }
        if (!running || timer_ticks() >= deadline) {
            break;
        }
        (void)scheduler_sleep_until(timer_ticks() + 1);
    }
    (void)apps_poll();
    for (size_t slot = 0; slot < APP_WINDOW_COUNT; slot++) {
        if (app_windows[slot].owner != 0 && app_windows[slot].owner_exited) {
            app_window_release(slot);
        }
    }
    app_input_count = 0;
    apps_stopping = false;
}

/*
 * One pass of the desktop: programs' requests, input, host resize, mouse,
 * clock. Returns true when the desktop should end (shell, log out to the
 * shell). Between passes the desktop sleeps, which is when programs run.
 */
static struct mouse_state loop_mouse;
static uint8_t loop_previous_buttons;
static struct drag_state loop_drag;
static uint64_t loop_drawn_tick;
static bool loop_taskbar_shown = true;

static size_t removable_disk_count(void) {
    size_t count = 0;
    for (size_t i = 0; i < block_disk_count(); i++) {
        struct block_disk_info info;
        if (block_disk_info(i, &info) && info.removable) {
            count++;
        }
    }
    return count;
}

/* USB sticks: notices one plugged in or pulled out (twice a second). The
   Files window shows the change; if its folder was on a stick that is
   gone, it moves to THIS PC. */
static void desktop_storage_poll(void) {
    size_t before = removable_disk_count();
    if (!storage_poll()) {
        return;
    }
    size_t after = removable_disk_count();
    files_places_rebuild();
    char path[FILES_PATH_CAPACITY];
    size_t length = files_path_length;
    for (size_t i = 0; i <= length; i++) {
        path[i] = files_path[i];
    }
    size_t selection = files_selection;
    if (files_navigate(path, length)) {
        files_selection = selection;
    } else {
        (void)files_navigate(FILES_DRIVES_PATH,
                             sizeof(FILES_DRIVES_PATH) - 1);
    }
    set_status(after > before ? "USB DRIVE CONNECTED"
               : after < before ? "USB DRIVE REMOVED"
                                : "USB DRIVES CHANGED");
}

/* Rows a list moves per wheel notch. */
#define WHEEL_ROWS 3

/* Moves a first-visible-row value by -notches * rows, within
   0..count-visible. */
static size_t wheel_scrolled(size_t first, int32_t notches, size_t rows,
                             size_t count, size_t visible) {
    int64_t next = (int64_t)first - (int64_t)notches * (int64_t)rows;
    int64_t last = count > visible ? (int64_t)(count - visible) : 0;
    if (next > last) {
        next = last;
    }
    return next < 0 ? 0 : (size_t)next;
}

/* Mouse wheel or two-finger scroll (positive notches scroll up). It goes
   to the window under the pointer, focused or not. */
static bool handle_wheel(int32_t x, int32_t y, int32_t notches) {
    if (notches == 0 || protected_active || login_active) {
        return false;
    }
    if (start_menu_open) {
        return group_wheel(x, y, notches);
    }
    if (center_wheel(x, y, notches) || volume_wheel(x, y, notches)) {
        return true;
    }
    enum window_kind kind = window_at(x, y);
    if (kind == WINDOW_COUNT) {
        return false;
    }
    struct rect area = content_rect(window_rect(kind));
    if (window_is_app(kind)) {
        app_wheel(kind - WINDOW_APP, x, y, notches);
        return false;
    }
    if (kind == WINDOW_FILES && !files_menu_open) {
        /* Selection-driven list: the selection moves along so the
           clamp keeps the new position. */
        struct rect list = files_list_area(area);
        files_clamp(list);
        size_t count = files_row_count();
        size_t visible = files_visible_rows(list);
        if (count == 0 || visible == 0) {
            return false;
        }
        files_scroll = wheel_scrolled(files_scroll, notches, WHEEL_ROWS,
                                      count, visible);
        if (files_selection < files_scroll) {
            files_selection = files_scroll;
        } else if (files_selection >= files_scroll + visible) {
            files_selection = files_scroll + visible - 1;
        }
        return true;
    }
    if (kind == WINDOW_STORE) {
        return store_wheel(area, notches);
    }
    if (kind == WINDOW_TERMINAL) {
        size_t before = terminal_scroll;
        terminal_scroll_by(area, (int64_t)notches * WHEEL_ROWS);
        return terminal_scroll != before;
    }
    if (kind == WINDOW_EDITOR && !editor_prompt_active) {
        struct rect text = editor_text_rect(area);
        size_t visible = text.height > 0 ? (size_t)(text.height / LINE_HEIGHT)
                                         : 1;
        size_t lines = editor_line_of(editor_length) + 1;
        editor_top_line = wheel_scrolled(editor_top_line, notches, WHEEL_ROWS,
                                         lines, visible);
        editor_view_free = true;
        return true;
    }
    if (kind == WINDOW_SETTINGS) {
        if (settings_home) {
            settings_home_wheel(area, notches);
            return true;
        }
        struct rect page = settings_page_rect(area);
        if (x < page.x) {
            /* Over the sidebar: the wheel flips through the pages. */
            settings_show_category((enum settings_category)wrap_step(
                settings_category, notches > 0 ? -1 : 1, 0,
                CATEGORY_COUNT - 1));
            return true;
        }
        size_t count = settings_row_count();
        size_t visible = settings_visible_rows(page);
        if (count == 0) {
            return false;
        }
        settings_fit(page);
        settings_scroll = wheel_scrolled(settings_scroll, notches, 1,
                                         count, visible);
        if (settings_selection < settings_scroll) {
            settings_selection = settings_scroll;
        } else if (settings_selection >= settings_scroll + visible) {
            settings_selection = settings_scroll + visible - 1;
        }
        return true;
    }
    return false;
}

static bool desktop_step(void) {
    bool redraw = apps_poll();
    char character;
    bool super_pending = false;
    for (;;) {
        /* Key presses and releases (for app windows that asked), then
           the next character, in typing order. */
        uint8_t state_key;
        bool state_pressed;
        while (keyboard_read_key_state(&state_key, &state_pressed)) {
            if (state_pressed && volume_key(state_key)) {
                redraw = true;
            }
            int top_slot = z_count != 0 && window_is_app(z_order[z_count - 1])
                ? (int)(z_order[z_count - 1] - WINDOW_APP) : -1;
            app_key_state(top_slot, state_key, state_pressed);
        }
        if (!keyboard_read_character(&character)) {
            break;
        }
        redraw = true;
        if (character == KEY_SUPER_PREFIX) {
            super_pending = true;
            continue;
        }
        enum desktop_result result = handle_key(character, super_pending);
        super_pending = false;
        if (result == DESKTOP_EXIT || exit_to_shell) {
            return true;
        }
    }

    if (volume_popup_until != 0 && timer_ticks() >= volume_popup_until) {
        volume_popup_until = 0;
        redraw = true;
    }
    redraw |= toasts_poll();
    updates_auto_poll();
    /* The start-up log reaches the disk about once a second. */
    static uint64_t log_flush_tick;
    if (timer_ticks() >= log_flush_tick) {
        log_flush_tick = timer_ticks() + 100;
        recovery_log_flush();
    }
    if (start_finished_tick != 0 && !recovery_active
        && timer_ticks() >= start_finished_tick) {
        start_finished_tick = (uint64_t)-1; /* once per start */
        recovery_start_finished();
    }

    /* The host may resize the screen (VMware "Autofit Guest"). */
    int64_t width_before = screen_width();
    int64_t height_before = screen_height();
    vmware_tools_poll();
    i2c_hid_poll();
    net_poll();
    redraw |= terminal_net_output();
    if (screen_width() != width_before || screen_height() != height_before) {
        windows_fit_screen();
        redraw = true;
    }
    if (mouse_read_state(&loop_mouse)) {
        struct mouse_state mouse = loop_mouse;
        bool protected_was_active = protected_active;
        if (protected_active) {
            loop_drag.active = false;
        }
        bool pressed = (mouse.buttons & 1) != 0;
        bool was_pressed = (loop_previous_buttons & 1) != 0;
        /* Before the press, so a click on a just-revealed taskbar works. */
        if (!protected_active) {
            redraw |= taskbar_track_pointer(
                mouse.x, mouse.y,
                pressed && loop_drag.active && loop_drag.mode == DRAG_TASKBAR);
        }
        if (pressed && !was_pressed) {
            status_text[0] = '\0';
            if (handle_press(mouse.x, mouse.y, &loop_drag) == DESKTOP_EXIT) {
                return true;
            }
            redraw = true;
        } else if (pressed && loop_drag.active) {
            if (loop_drag.mode == DRAG_RESIZE) {
                redraw |= handle_resize(&loop_drag, mouse.x, mouse.y);
            } else if (loop_drag.mode == DRAG_SPLIT) {
                redraw |= handle_split(&loop_drag, mouse.x, mouse.y);
            } else if (loop_drag.mode == DRAG_FILES) {
                redraw |= files_drag_motion(mouse.x, mouse.y);
            } else if (loop_drag.mode == DRAG_TASKBAR) {
                redraw |= taskbar_drag_motion(&loop_drag, mouse.x, mouse.y);
            } else if (loop_drag.mode == DRAG_TERMINAL) {
                redraw |= terminal_drag_motion(
                    content_rect(window_rect(WINDOW_TERMINAL)),
                    mouse.x, mouse.y);
            } else if (loop_drag.mode == DRAG_VOLUME) {
                redraw |= volume_panel_open && volume_slider_set(mouse.x);
            } else {
                redraw |= handle_drag(&loop_drag, mouse.x, mouse.y);
            }
        } else if (!pressed) {
            if (was_pressed && loop_drag.active
                && loop_drag.mode == DRAG_FILES) {
                files_drag_end(mouse.x, mouse.y);
                redraw = true;
            }
            /* Saves the level the slider was let go at, with one click. */
            if (was_pressed && loop_drag.active
                && loop_drag.mode == DRAG_VOLUME) {
                sound_set_volume(sound_volume());
                system_sound_play(SYSTEM_SOUND_VOLUME);
            }
            loop_drag.active = false;
        }
        if ((mouse.buttons & 2) != 0 && (loop_previous_buttons & 2) == 0) {
            handle_right_press(mouse.x, mouse.y);
            redraw = true;
        }
        loop_previous_buttons = mouse.buttons;
        if (!protected_active) {
            redraw |= start_menu_hover(mouse.x, mouse.y);
        }
        if (!protected_was_active && !protected_active) {
            apps_mouse_update(mouse.x, mouse.y, mouse.buttons);
        }
        redraw |= handle_wheel(mouse.x, mouse.y, mouse_take_wheel());
    }
    redraw |= apps_check_resize();
    redraw |= programs_close_check();
    /* Holding or releasing Super shows or hides an auto-hidden taskbar. */
    bool taskbar_now = taskbar_shown();
    if (taskbar_now != loop_taskbar_shown) {
        loop_taskbar_shown = taskbar_now;
        redraw = true;
    }
    if (exit_to_shell) {
        return true;
    }

    /* Half-second tick drives the clock and the terminal caret blink. */
    uint64_t tick = timer_ticks() / 50;
    if (tick != loop_drawn_tick) {
        desktop_storage_poll();
        redraw = true;
    }
    if (redraw) {
        loop_drawn_tick = tick;
        draw_scene();
    } else {
        console_cursor_refresh();
    }
    /* Sleep after every pass, drawn or not: programs only run while the
       desktop sleeps, and a held key must not keep it drawing nonstop. */
    (void)scheduler_sleep_until(timer_ticks() + 1);
    return false;
}

/* The session, the login screen, or the desktop without accounts. */
static void desktop_start_normal(void) {
    if (accounts_current() != ACCOUNT_NONE) {
        desktop_session_start();
    } else if (accounts_login_required()) {
        login_show();
    } else if (accounts_count() == 1 && accounts_login(0, "")) {
        desktop_session_start();
    } else {
        layout_load();
        welcome_open_first_time();
        window_open(WINDOW_TERMINAL);
    }
}

void desktop_run(void) {
    if (screen_width() < 640 || screen_height() < 480) {
        console_write_string("Desktop requires a 640x480 framebuffer.\n");
        return;
    }

    for (size_t i = 0; i < WINDOW_COUNT; i++) {
        windows[i].open = false;
        windows[i].minimized = false;
        windows[i].maximized = false;
        windows[i].fullscreen = false;
        windows[i].floating.width = 0;
        split_ratio[i] = SPLIT_DEFAULT;
    }
    z_count = 0;
    tile_count = 0;
    bar_count = 0;
    start_menu_open = false;
    status_text[0] = '\0';
    exit_to_shell = false;
    login_active = false;
    recovery_active = false;
    protected_active = false;
    protected_action = PROTECTED_ACTION_NONE;
    protected_grant = PROTECTED_ACTION_NONE;
    /* Programs from an earlier desktop run have all ended. */
    app_permission.owner = 0;
    app_permission.result = 0;
    app_permission.open_pending = false;
    app_permission.withdrawn = false;
    if (installer_available()) {
        /* Live session: no accounts, the installer opens. */
        accounts_logout();
        appearance_load();
        files_places_rebuild();
        installer_open();
    } else {
        /* Returning from the shell keeps the session. */
        if (accounts_current() == ACCOUNT_NONE) {
            accounts_load();
        }
        files_places_rebuild();
        appearance_load();
        if (recovery_reason() != RECOVERY_NONE) {
            recovery_show();
        } else {
            desktop_start_normal();
        }
    }

    loop_mouse = (struct mouse_state){0};
    loop_previous_buttons = mouse_read_state(&loop_mouse)
        ? loop_mouse.buttons : 0;
    loop_drag = (struct drag_state){0};
    loop_drawn_tick = timer_ticks() / 50;
    /* From here the desktop gives up the processor only between passes,
       and programs' output and input go through the Terminal. */
    scheduler_set_kernel_preemption(false);
    user_set_console_sink(app_output_sink);
    user_set_console_input(app_console_input, app_console_pending);
    desktop_active = true;
    draw_scene();
    static bool startup_played;
    if (!startup_played) {
        startup_played = true;
        system_sound_play(SYSTEM_SOUND_STARTUP);
    }

    while (!desktop_step()) {
    }
    apps_stop_all();
    desktop_active = false;
    user_set_console_input(NULL, NULL);
    user_set_console_sink(NULL);
    scheduler_set_kernel_preemption(true);
    console_clear();
}
