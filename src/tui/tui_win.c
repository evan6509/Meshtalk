#include "tui.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>

typedef struct {
    HANDLE h_stdin;
    HANDLE h_stdout;
    DWORD input_mode;
    DWORD output_mode;
    char input_buf[MAX_LINE_LEN];
    size_t input_len;
    int msg_count;
    char msg_lines[256][512];
} tui_priv_t;

static void redraw_input(const tui_priv_t* p) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    const char* visible = p->input_buf;
    if (GetConsoleScreenBufferInfo(p->h_stdout, &info)) {
        int width = info.srWindow.Right - info.srWindow.Left + 1;
        size_t visible_len = width > 3 ? (size_t)(width - 3) : 0;
        if (p->input_len > visible_len) visible += p->input_len - visible_len;
    }
    printf("\r\033[2K> %s", visible);
    fflush(stdout);
}

int tui_init(tui_t* tui) {
    tui_priv_t* p = (tui_priv_t*)calloc(1, sizeof(tui_priv_t));
    if (!p) return -1;
    p->h_stdin = GetStdHandle(STD_INPUT_HANDLE);
    p->h_stdout = GetStdHandle(STD_OUTPUT_HANDLE);

    if (!GetConsoleMode(p->h_stdin, &p->input_mode) ||
        !GetConsoleMode(p->h_stdout, &p->output_mode) ||
        !SetConsoleMode(p->h_stdout, p->output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        free(p);
        return -1;
    }
    if (!SetConsoleMode(p->h_stdin, p->input_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT))) {
        SetConsoleMode(p->h_stdout, p->output_mode);
        free(p);
        return -1;
    }

    tui->priv = p;
    tui->running = true;
    printf("\033[2J\033[H");
    printf("=== Meshtalk v1.0 ===\r\n");
    printf("/help for commands\r\n\r\n");
    redraw_input(p);

    return 0;
}

void tui_cleanup(tui_t* tui) {
    if (!tui || !tui->priv) return;
    tui_priv_t* p = (tui_priv_t*)tui->priv;
    printf("\033[2J\033[H");
    fflush(stdout);
    SetConsoleMode(p->h_stdin, p->input_mode);
    SetConsoleMode(p->h_stdout, p->output_mode);
    free(p);
    tui->priv = NULL;
}

void tui_draw(tui_t* tui) { (void)tui; }

void tui_add_message(tui_t* tui, const char* sender, const char* text) {
    if (!tui || !tui->priv) return;
    tui_priv_t* p = (tui_priv_t*)tui->priv;

    if (p->msg_count < 256) {
        if (sender && *sender)
            snprintf(p->msg_lines[p->msg_count], sizeof(p->msg_lines[0]),
                     "<%s> %s", sender, text ? text : "");
        else
            snprintf(p->msg_lines[p->msg_count], sizeof(p->msg_lines[0]),
                     "%s", text ? text : "");
        p->msg_count++;
    }

    printf("\r\033[2K");
    if (sender && *sender) printf("<%s> ", sender);
    printf("%s\r\n", text ? text : "");
    redraw_input(p);
}

void tui_set_status(tui_t* tui, const char* status) {
    if (!tui || !tui->priv) return;
    printf("\r\033[2K[%s]\r\n", status ? status : "");
    redraw_input((tui_priv_t*)tui->priv);
}

void tui_update_users(tui_t* tui, const char* users, int num_users) {
    (void)tui;
    (void)users;
    (void)num_users;
}

int tui_get_input(tui_t* tui, char* buf, size_t size) {
    if (!tui || !tui->priv) return -1;
    tui_priv_t* p = (tui_priv_t*)tui->priv;

    DWORD events = 0;
    if (!GetNumberOfConsoleInputEvents(p->h_stdin, &events)) return 0;

    bool changed = false;
    for (DWORD i = 0; i < events; i++) {
        INPUT_RECORD rec;
        DWORD read_count;
        if (!ReadConsoleInputA(p->h_stdin, &rec, 1, &read_count) || read_count != 1) break;
        if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;

        const KEY_EVENT_RECORD* key = &rec.Event.KeyEvent;
        if (key->wVirtualKeyCode == VK_RETURN) {
            size_t len = p->input_len;
            if (len > 0 && len < size) memcpy(buf, p->input_buf, len + 1);
            p->input_len = 0;
            p->input_buf[0] = '\0';
            redraw_input(p);
            return len > 0 && len < size ? (int)len : 0;
        }
        if (key->wVirtualKeyCode == VK_BACK) {
            size_t remove = key->wRepeatCount < p->input_len ? key->wRepeatCount : p->input_len;
            p->input_len -= remove;
            changed = changed || remove > 0;
        } else if (key->uChar.AsciiChar >= 32 && key->uChar.AsciiChar <= 126) {
            size_t available = sizeof(p->input_buf) - p->input_len - 1;
            size_t add = key->wRepeatCount < available ? key->wRepeatCount : available;
            memset(p->input_buf + p->input_len, key->uChar.AsciiChar, add);
            p->input_len += add;
            changed = changed || add > 0;
        }
        p->input_buf[p->input_len] = '\0';
    }
    if (changed) redraw_input(p);
    return 0;
}

#else
/* Not Windows - stub */
int tui_init(tui_t* tui) { (void)tui; return -1; }
void tui_cleanup(tui_t* tui) { (void)tui; }
void tui_draw(tui_t* tui) { (void)tui; }
void tui_add_message(tui_t* tui, const char* s, const char* t) { (void)tui; (void)s; (void)t; }
void tui_set_status(tui_t* tui, const char* s) { (void)tui; (void)s; }
void tui_update_users(tui_t* tui, const char* u, int n) { (void)tui; (void)u; (void)n; }
int tui_get_input(tui_t* tui, char* b, size_t s) { (void)tui; (void)b; (void)s; return -1; }
#endif
