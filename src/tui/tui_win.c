#include "terminal.h"

#include <windows.h>

static struct {
    HANDLE input;
    HANDLE output;
    DWORD input_mode;
    DWORD output_mode;
    UINT output_codepage;
    int pending_key;
    unsigned int repeats;
} console;

int terminal_init(void) {
    console.input = GetStdHandle(STD_INPUT_HANDLE);
    console.output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleMode(console.input, &console.input_mode) ||
        !GetConsoleMode(console.output, &console.output_mode) ||
        !SetConsoleMode(console.output, console.output_mode |
                        ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        return -1;
    }

    DWORD input_mode = console.input_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT);
#ifdef ENABLE_VIRTUAL_TERMINAL_INPUT
    input_mode &= ~ENABLE_VIRTUAL_TERMINAL_INPUT;
#endif
    if (!SetConsoleMode(console.input, input_mode)) {
        SetConsoleMode(console.output, console.output_mode);
        return -1;
    }
    console.output_codepage = GetConsoleOutputCP();
    if (!console.output_codepage || !SetConsoleOutputCP(CP_UTF8)) {
        SetConsoleMode(console.input, console.input_mode);
        SetConsoleMode(console.output, console.output_mode);
        return -1;
    }
    console.repeats = 0;
    return 0;
}

void terminal_cleanup(void) {
    SetConsoleMode(console.input, console.input_mode);
    SetConsoleMode(console.output, console.output_mode);
    SetConsoleOutputCP(console.output_codepage);
}

void terminal_size(int* width, int* height) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(console.output, &info)) {
        *width = info.srWindow.Right - info.srWindow.Left + 1;
        *height = info.srWindow.Bottom - info.srWindow.Top + 1;
    } else {
        *width = 80;
        *height = 24;
    }
}

static int console_key(const KEY_EVENT_RECORD* key) {
    switch (key->wVirtualKeyCode) {
        case VK_RETURN: return TERMINAL_ENTER;
        case VK_BACK:   return TERMINAL_BACKSPACE;
        case VK_DELETE: return TERMINAL_DELETE;
        case VK_LEFT:   return TERMINAL_LEFT;
        case VK_RIGHT:  return TERMINAL_RIGHT;
        case VK_HOME:   return TERMINAL_HOME;
        case VK_END:    return TERMINAL_END;
        case VK_PRIOR:  return TERMINAL_PAGE_UP;
        case VK_NEXT:   return TERMINAL_PAGE_DOWN;
    }
    WCHAR character = key->uChar.UnicodeChar;
    switch (character) {
        case L'\r':
        case L'\n': return TERMINAL_ENTER;
        case L'\b': return TERMINAL_BACKSPACE;
        default:    return character >= 32 && character <= 126 ? character : 0;
    }
}

int terminal_read_key(void) {
    if (console.repeats > 0) {
        console.repeats--;
        return console.pending_key;
    }

    DWORD events;
    if (!GetNumberOfConsoleInputEvents(console.input, &events)) return -1;
    for (DWORD i = 0; i < events; i++) {
        INPUT_RECORD record;
        DWORD count;
        if (!ReadConsoleInputW(console.input, &record, 1, &count)) return -1;
        if (count == 0) return 0;
        if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) continue;

        const KEY_EVENT_RECORD* key = &record.Event.KeyEvent;
        int value = console_key(key);
        if (value == 0) continue;
        console.pending_key = value;
        console.repeats = key->wRepeatCount > 1 ? key->wRepeatCount - 1 : 0;
        return value;
    }

    return 0;
}
