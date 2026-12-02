#include "../common.h"
#include "terminal.h"

#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios saved_terminal;
static bool terminal_active;

typedef enum {
    INPUT_PLAIN,
    INPUT_ESCAPE,
    INPUT_SEQUENCE,
} input_state_t;

#define ESCAPE_TIMEOUT_MS 100

static input_state_t input_state;
static uint64_t escape_started_ms;
static unsigned int first_parameter;
static bool extra_parameters;

int terminal_init(void) {
    if (!isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &saved_terminal) != 0)
        return -1;

    struct termios mode = saved_terminal;
    mode.c_iflag &= ~(ICRNL | INLCR | IGNCR | ISTRIP | IXON | IXOFF);
    mode.c_lflag &= ~(ICANON | ECHO | ECHONL | IEXTEN);
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &mode) != 0) return -1;

    input_state = INPUT_PLAIN;
    terminal_active = true;
    return 0;
}

void terminal_cleanup(void) {
    if (!terminal_active) return;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_terminal);
    terminal_active = false;
}

void terminal_size(int* width, int* height) {
    struct winsize size;
    *width = 80;
    *height = 24;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0) {
        if (size.ws_col > 0) *width = size.ws_col;
        if (size.ws_row > 0) *height = size.ws_row;
    }
}

static int decode_sequence(unsigned char end) {
    switch (end) {
        case 'C': return TERMINAL_RIGHT;
        case 'D': return TERMINAL_LEFT;
        case 'H': return TERMINAL_HOME;
        case 'F': return TERMINAL_END;
        case '~':
            switch (first_parameter) {
                case 1:
                case 7: return TERMINAL_HOME;
                case 3: return TERMINAL_DELETE;
                case 4:
                case 8: return TERMINAL_END;
                case 5: return TERMINAL_PAGE_UP;
                case 6: return TERMINAL_PAGE_DOWN;
            }
            break;
    }
    return 0;
}

static int decode_key(unsigned char ch) {
    if (ch == 27) {
        input_state = INPUT_ESCAPE;
        escape_started_ms = now_ms();
        return 0;
    }

    if (input_state == INPUT_ESCAPE) {
        input_state = INPUT_PLAIN;
        if (ch == '[' || ch == 'O') {
            input_state = INPUT_SEQUENCE;
            first_parameter = 0;
            extra_parameters = false;
            return 0;
        }
    }

    if (input_state == INPUT_SEQUENCE) {
        if (ch >= 0x20 && ch <= 0x3f) {
            if (!extra_parameters && ch >= '0' && ch <= '9' && first_parameter < 100)
                first_parameter = first_parameter * 10 + (unsigned int)(ch - '0');
            else
                extra_parameters = true;
            return 0;
        }

        input_state = INPUT_PLAIN;
        if (ch >= 0x40 && ch <= 0x7e) return decode_sequence(ch);
    }

    switch (ch) {
        case '\n':
        case '\r': return TERMINAL_ENTER;
        case '\b':
        case 127: return TERMINAL_BACKSPACE;
        case 1: return TERMINAL_HOME;
        case 5: return TERMINAL_END;
        default: return ch >= 32 ? ch : 0;
    }
}

int terminal_read_key(void) {
    if (input_state != INPUT_PLAIN && now_ms() - escape_started_ms > ESCAPE_TIMEOUT_MS)
        input_state = INPUT_PLAIN;

    struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
    for (;;) {
        int ready = poll(&input, 1, 0);
        if (ready < 0) return errno == EINTR ? 0 : -1;
        if (ready == 0) return 0;
        if (!(input.revents & POLLIN)) return -1;

        unsigned char ch;
        ssize_t count = read(STDIN_FILENO, &ch, 1);
        if (count < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
        if (count == 0) return -1;

        int key = decode_key(ch);
        if (key) return key;
    }
}
