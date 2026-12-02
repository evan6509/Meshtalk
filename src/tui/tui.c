#include "tui.h"
#include "terminal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TUI_MESSAGES 512

typedef struct {
    char* text;
    char time[6];
    int label_len;
    int sender_end;
    int rows;
} tui_message_t;

typedef struct {
    tui_message_t messages[MAX_TUI_MESSAGES];
    int first_message;
    int message_count;
    int wrap_width;
    int scroll;
    int max_scroll;
    int page_rows;

    char username[MAX_USERNAME_LEN + 1];
    char room[MAX_ROOM_LEN + 1];
    char status[128];
    char users[MAX_PEERS + 1][MAX_USERNAME_LEN + 1];
    int peer_count;
    int user_count;
    bool encrypted;

    char input[MAX_LINE_LEN];
    int input_len;
    int cursor;
    int input_offset;
    bool color;
    bool redraw;
    bool input_changed;
} tui_priv_t;

static char display_char(unsigned char c) {
    return c >= 32 && c < 127 ? (char)c : '?';
}

static void copy_label(char* dst, size_t size, const char* src) {
    size_t i = 0;
    for (; i + 1 < size && src[i]; i++) dst[i] = display_char(src[i]);
    dst[i] = '\0';
}

static void style(const tui_priv_t* p, const char* code) {
    if (p->color) printf("\033[%sm", code);
}

static void move_to(int row, int column) {
    printf("\033[%d;%dH", row, column);
}

static void print_at(int row, int column, int limit, const char* text) {
    if (limit <= 0) return;
    move_to(row, column);
    printf("%.*s", limit, text);
}

static void rule(const tui_priv_t* p, int row, int width) {
    move_to(row, 1);
    style(p, "90");
    for (int i = 1; i < width; i++) fputs("─", stdout);
    style(p, "0");
}

/* Split one rendered row, keeping explicit line breaks and wrapping at spaces. */
static const char* take_line(const char* text, int width, int* length) {
    int stop = 0;
    int space = 0;
    while (stop < width && text[stop] && text[stop] != '\n') {
        if (text[stop] == ' ') space = stop;
        stop++;
    }
    *length = stop;
    if (text[stop] == '\n') return text + stop + 1;
    if (text[stop] == ' ') return text + stop + 1;
    if (text[stop] && space > 0) {
        *length = space;
        return text + space + 1;
    }
    return text + stop;
}

static int count_rows(const char* text, int width) {
    int rows = 0;
    do {
        int length;
        text = take_line(text, width, &length);
        rows++;
    } while (*text);
    return rows;
}

static tui_message_t* message_at(tui_priv_t* p, int index) {
    return &p->messages[(p->first_message + index) % MAX_TUI_MESSAGES];
}

int tui_init(tui_t* tui) {
    tui_priv_t* p = calloc(1, sizeof(*p));
    if (!p) return -1;
    if (terminal_init() != 0) {
        free(p);
        return -1;
    }

    tui->priv = p;
    tui->width = 0;
    tui->height = 0;
    tui->running = true;
    p->color = getenv("NO_COLOR") == NULL;
    p->redraw = true;
    strcpy(p->room, "general");
    fputs("\033[?1049h", stdout);
    return 0;
}

void tui_cleanup(tui_t* tui) {
    if (!tui || !tui->priv) return;
    tui_priv_t* p = tui->priv;
    for (int i = 0; i < p->message_count; i++) free(message_at(p, i)->text);
    fputs("\033[0m\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    terminal_cleanup();
    free(p);
    tui->priv = NULL;
    tui->running = false;
}

void tui_set_context(tui_t* tui, const char* room, const char* username, bool encrypted) {
    tui_priv_t* p = tui->priv;
    if (strcmp(p->room, room) == 0 && strcmp(p->username, username) == 0 &&
        p->encrypted == encrypted) return;
    copy_label(p->room, sizeof(p->room), room);
    copy_label(p->username, sizeof(p->username), username);
    p->encrypted = encrypted;
    p->redraw = true;
}

void tui_set_status(tui_t* tui, const char* status) {
    tui_priv_t* p = tui->priv;
    copy_label(p->status, sizeof(p->status), status ? status : "");
    p->redraw = true;
}

void tui_update_users(tui_t* tui, const char* users, int num_users) {
    tui_priv_t* p = tui->priv;
    int count = 0;
    while (*users && count < MAX_PEERS + 1) {
        if (strcmp(p->users[count], users) != 0) {
            copy_label(p->users[count], sizeof(p->users[count]), users);
            p->redraw = true;
        }
        users += strlen(users) + 1;
        count++;
    }
    if (p->user_count != count || p->peer_count != num_users - 1) p->redraw = true;
    p->user_count = count;
    p->peer_count = num_users - 1;
}

static void format_room(char* label, size_t size, const char* room) {
    if (strcmp(room, "general") == 0) {
        copy_label(label, size, "General");
    } else if (!*room) {
        copy_label(label, size, "Unknown room");
    } else {
        label[0] = '#';
        copy_label(label + 1, size - 1, room);
    }
}

static void add_activity(tui_t* tui, const char* label, const char* sender, const char* text) {
    tui_priv_t* p = tui->priv;
    size_t label_len = label ? strlen(label) : 0;
    size_t label_prefix = label_len ? label_len + 3 : 0;
    size_t name_len = sender ? strlen(sender) : 0;
    size_t prefix = label_prefix + (name_len ? name_len + 2 : 0);
    size_t len = text ? strlen(text) : 0;
    char* line = malloc(prefix + len + 1);
    if (!line) return;

    if (label_prefix) {
        line[0] = '[';
        memcpy(line + 1, label, label_len);
        line[label_len + 1] = ']';
        line[label_len + 2] = ' ';
    }
    if (name_len) {
        for (size_t i = 0; i < name_len; i++) line[label_prefix + i] = display_char(sender[i]);
        line[label_prefix + name_len] = ':';
        line[label_prefix + name_len + 1] = ' ';
    }
    for (size_t i = 0; i < len; i++) {
        char c = text[i];
        line[prefix + i] = c == '\n' ? '\n' : c == '\t' ? ' ' : display_char(c);
    }
    line[prefix + len] = '\0';

    if (p->message_count == MAX_TUI_MESSAGES) {
        free(message_at(p, 0)->text);
        p->first_message = (p->first_message + 1) % MAX_TUI_MESSAGES;
        p->message_count--;
    }

    tui_message_t* msg = message_at(p, p->message_count++);
    msg->text = line;
    msg->label_len = label_prefix ? (int)label_prefix - 1 : 0;
    msg->sender_end = name_len ? (int)prefix - 1 : 0;
    msg->rows = p->wrap_width ? count_rows(line, p->wrap_width) : 0;
    if (p->scroll) p->scroll += msg->rows;
    time_t now = time(NULL);
    struct tm* local = localtime(&now);
    strcpy(msg->time, "--:--");
    if (local) strftime(msg->time, sizeof(msg->time), "%H:%M", local);
    p->redraw = true;
}

void tui_add_message(tui_t* tui, const char* sender, const char* text) {
    add_activity(tui, NULL, sender, text);
}

void tui_add_chat(tui_t* tui, const char* room, const char* sender, const char* text) {
    char label[MAX_ROOM_LEN + 2];
    if (room)
        format_room(label, sizeof(label), room);
    else
        copy_label(label, sizeof(label), "DM");
    add_activity(tui, label, sender, text);
}

static void draw_users(const tui_priv_t* p, int column, int width, int bottom) {
    char label[32];
    snprintf(label, sizeof(label), "ONLINE  %d", p->peer_count + 1);
    style(p, "1");
    print_at(3, column + 2, width - 2, label);
    style(p, "90");
    for (int row = 3; row <= bottom; row++) {
        move_to(row, column);
        fputs("│", stdout);
    }
    style(p, "0");

    int row = 5;
    for (int i = p->user_count - 1; i >= 0 && row <= bottom; i--) {
        bool self = i == p->user_count - 1;
        style(p, self ? "1" : "0");
        print_at(row, column + 2, width - (self ? 8 : 4), p->users[i]);
        if (self) {
            style(p, "2");
            print_at(row, column + width - 5, 3, "you");
        }
        row++;
    }
    style(p, "0");
}

static void draw_message_slice(const tui_priv_t* p, const tui_message_t* msg,
                               const char* slice, int length) {
    int label_left = msg->label_len - (int)(slice - msg->text);
    if (label_left > 0) {
        int visible = label_left < length ? label_left : length;
        style(p, "7");
        printf("%.*s", visible, slice);
        slice += visible;
        length -= visible;
        style(p, "0");
    }

    int sender_left = msg->sender_end - (int)(slice - msg->text);
    if (sender_left > 0) {
        int visible = sender_left < length ? sender_left : length;
        style(p, "1");
        printf("%.*s", visible, slice);
        slice += visible;
        length -= visible;
    }

    style(p, msg->sender_end ? "0" : "2");
    printf("%.*s", length, slice);
    style(p, "0");
}

static void draw_messages(tui_priv_t* p, int stop, int bottom) {
    const int top = 5;
    bool show_time = stop >= 40;
    int text_col = show_time ? 10 : 2;
    int width = stop - text_col + 1;
    int total = 0;
    for (int i = 0; i < p->message_count; i++) {
        tui_message_t* msg = message_at(p, i);
        if (p->wrap_width != width || msg->rows == 0) msg->rows = count_rows(msg->text, width);
        total += msg->rows;
    }
    p->wrap_width = width;
    p->page_rows = bottom - top + 1;
    p->max_scroll = total > p->page_rows ? total - p->page_rows : 0;
    if (p->scroll > p->max_scroll) p->scroll = p->max_scroll;

    style(p, "1");
    print_at(3, 2, stop - 1, "ACTIVITY");
    style(p, "0");
    if (!total) {
        style(p, "2");
        print_at(top, 2, stop - 1, "No messages yet");
        style(p, "0");
        return;
    }

    int end = total - p->scroll;
    int start = end > p->page_rows ? end - p->page_rows : 0;
    int offset = 0;
    for (int i = 0; i < p->message_count && offset < end; i++) {
        const tui_message_t* msg = message_at(p, i);
        if (offset + msg->rows <= start) {
            offset += msg->rows;
            continue;
        }

        const char* text = msg->text;
        for (int line = 0; line < msg->rows && offset < end; line++, offset++) {
            const char* slice = text;
            int length;
            text = take_line(text, width, &length);
            if (offset < start) continue;
            int row = top + offset - start;
            if (line == 0 && show_time) {
                style(p, "90");
                print_at(row, 2, 5, msg->time);
            }
            move_to(row, text_col);
            draw_message_slice(p, msg, slice, length);
        }
    }
}

static void draw_input(tui_t* tui, tui_priv_t* p, bool compact) {
    int row = compact ? tui->height : tui->height - 1;
    int width = tui->width;
    char context[40] = "";
    if (width >= 16) {
        char label[MAX_ROOM_LEN + 2];
        format_room(label, sizeof(label), p->room);
        int limit = width / 3 + 2;
        if (limit > 22) limit = 22;
        bool clipped = strlen(label) > (size_t)limit;
        const char* room_prefix = label[0] == '#' && width >= 32 ? "Room " : "";
        snprintf(context, sizeof(context), " %s%.*s%s%s ", room_prefix,
                 clipped ? limit - 3 : limit, label, clipped ? "..." : "",
                 p->encrypted ? (width >= 40 ? " [E2EE]" : "*") : "");
    }
    const char* prompt = width < 5 ? ">" : context[0] ? " > " : "> ";
    int prefix_len = (int)(strlen(context) + strlen(prompt));
    int available = width - prefix_len - 1;
    if (available < 0) available = 0;

    int max_offset = p->input_len > available ? p->input_len - available : 0;
    if (p->input_offset > max_offset) p->input_offset = max_offset;
    if (p->cursor < p->input_offset) p->input_offset = p->cursor;
    if (p->cursor > p->input_offset + available)
        p->input_offset = p->cursor - available;

    move_to(row, 1);
    fputs("\033[2K", stdout);
    if (context[0]) {
        style(p, strcmp(p->room, "general") == 0 ? "1;7" : "1;30;46");
        fputs(context, stdout);
        style(p, "0");
    }
    style(p, "1");
    fputs(prompt, stdout);
    style(p, "0");
    printf("%.*s", available, p->input + p->input_offset);
    int cursor_column = prefix_len + p->cursor - p->input_offset + 1;
    move_to(row, cursor_column < width ? cursor_column : width);
}

static void draw_header(const tui_priv_t* p, int width) {
    style(p, "1;30;46");
    print_at(1, 1, width - 1, " MESHTALK ");
    style(p, "0");

    char peers[24];
    snprintf(peers, sizeof(peers), "%d %s", p->peer_count, p->peer_count == 1 ? "peer" : "peers");
    int peer_col = width - (int)strlen(peers);
    style(p, "1");
    print_at(1, peer_col, (int)strlen(peers), peers);

    int detail_width = peer_col - 15;
    if (detail_width >= 10) {
        char detail[64];
        snprintf(detail, sizeof(detail), "%s@%.*s", detail_width >= 28 ? "LAN chat   " : "",
                 detail_width >= 28 ? detail_width - 12 : detail_width - 1, p->username);
        style(p, "0");
        print_at(1, peer_col - (int)strlen(detail) - 3, detail_width, detail);
    }
    style(p, "0");
}

void tui_draw(tui_t* tui) {
    tui_priv_t* p = tui->priv;
    int width, height;
    terminal_size(&width, &height);
    if (tui->width != width || tui->height != height) {
        tui->width = width;
        tui->height = height;
        p->redraw = true;
    }
    if (!p->redraw && !p->input_changed) return;

    bool compact = width < 20 || height < 9;
    fputs("\033[?25l", stdout);
    if (p->redraw) {
        fputs("\033[0m\033[2J", stdout);
        if (compact) {
            style(p, "1;30;46");
            if (height > 1) print_at(1, 1, width - 1, " MESHTALK");
            style(p, "0");
        } else {
            int bottom = height - 3;
            int sidebar = width >= 72 ? width - 24 : width;
            draw_header(p, width);
            rule(p, 2, width);
            draw_messages(p, sidebar - 2, bottom);
            if (sidebar < width) draw_users(p, sidebar, width - sidebar, bottom);
            rule(p, height - 2, width);
            style(p, "2");
            const char* hint = p->scroll ? "PgDn to latest  |  /help commands" :
                width >= 62 ? "Enter send  |  PgUp/PgDn scroll  |  /help commands  |  /quit exit" :
                              "Enter send  |  /help  |  /quit";
            print_at(height, 2, width - 2, p->status[0] ? p->status : hint);
            style(p, "0");
        }
        p->redraw = false;
    }
    draw_input(tui, p, compact);
    fputs("\033[?25h", stdout);
    fflush(stdout);
    p->input_changed = false;
}

int tui_get_input(tui_t* tui, char* buf, size_t size) {
    tui_priv_t* p = tui->priv;
    for (int i = 0; i < MAX_LINE_LEN; i++) {
        int key = terminal_read_key();
        if (key <= 0) return key;
        switch (key) {
            case TERMINAL_ENTER: {
                int len = p->input_len;
                if (len > 0 && (size_t)len < size) memcpy(buf, p->input, (size_t)len + 1);
                p->input[0] = '\0';
                p->cursor = p->input_len = p->input_offset = 0;
                p->input_changed = true;
                return (size_t)len < size ? len : 0;
            }
            case TERMINAL_BACKSPACE:
                if (p->cursor == 0) break;
                p->cursor--;
                /* fall through */
            case TERMINAL_DELETE:
                if (p->cursor < p->input_len) {
                    memmove(p->input + p->cursor, p->input + p->cursor + 1,
                            (size_t)(p->input_len - p->cursor));
                    p->input_len--;
                }
                break;
            case TERMINAL_LEFT:
                if (p->cursor > 0) p->cursor--;
                break;
            case TERMINAL_RIGHT:
                if (p->cursor < p->input_len) p->cursor++;
                break;
            case TERMINAL_HOME:
                p->cursor = 0;
                break;
            case TERMINAL_END:
                p->cursor = p->input_len;
                break;
            case TERMINAL_PAGE_UP:
                if (p->scroll < p->max_scroll) {
                    p->scroll += p->page_rows > 1 ? p->page_rows - 1 : 1;
                    if (p->scroll > p->max_scroll) p->scroll = p->max_scroll;
                    p->redraw = true;
                }
                break;
            case TERMINAL_PAGE_DOWN:
                if (p->scroll > 0) {
                    p->scroll -= p->page_rows > 1 ? p->page_rows - 1 : 1;
                    if (p->scroll < 0) p->scroll = 0;
                    p->redraw = true;
                }
                break;
            default:
                if (key >= 32 && key < 127 && p->input_len < MAX_LINE_LEN - 1) {
                    memmove(p->input + p->cursor + 1, p->input + p->cursor,
                            (size_t)(p->input_len - p->cursor) + 1);
                    p->input[p->cursor++] = (char)key;
                    p->input_len++;
                }
                break;
        }
        p->input_changed = true;
    }
    return 0;
}
