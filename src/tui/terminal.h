#pragma once

enum {
    TERMINAL_ENTER = 256,
    TERMINAL_BACKSPACE,
    TERMINAL_DELETE,
    TERMINAL_LEFT,
    TERMINAL_RIGHT,
    TERMINAL_HOME,
    TERMINAL_END,
    TERMINAL_PAGE_UP,
    TERMINAL_PAGE_DOWN
};

int terminal_init(void);
void terminal_cleanup(void);
void terminal_size(int* width, int* height);
/* Returns zero when idle, -1 if input closed, a byte, or a key above. */
int terminal_read_key(void);
