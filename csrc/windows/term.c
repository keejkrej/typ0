#include "platform.h"

#define INPUT_HANDLE GetStdHandle(STD_INPUT_HANDLE)
#define OUTPUT_HANDLE GetStdHandle(STD_OUTPUT_HANDLE)
static DWORD old_in, old_out;
static UINT cp_in, cp_out;
static int raw, eof, retry_output;
static volatile LONG quit;
static uint32_t size;

uint64_t sys_now_ms(void) {
    return GetTickCount64();
}
uint64_t sys_unix_ms(void) {
    FILETIME t;
    GetSystemTimePreciseAsFileTime(&t);
    return ticks(t) / 10000 - 11644473600000ULL;
}
int sys_is_tty(int fd) {
    DWORD m;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE - fd), &m) != 0;
}
uint32_t sys_term_size(void) {
    CONSOLE_SCREEN_BUFFER_INFO b;
    if (!GetConsoleScreenBufferInfo(OUTPUT_HANDLE, &b))
        return (80u << 16) | 24;
    return ((uint32_t)(b.srWindow.Right - b.srWindow.Left + 1) << 16) | (b.srWindow.Bottom - b.srWindow.Top + 1);
}
static BOOL WINAPI interrupt(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
        return FALSE;
    InterlockedExchange(&quit, 1);
    return TRUE;
}
void sys_watch_quit(void) {
    static int watching;
    if (!watching)
        watching = SetConsoleCtrlHandler(interrupt, TRUE);
}
void sys_term_cooked(void) {
    if (!raw)
        return;
    SetConsoleMode(INPUT_HANDLE, old_in);
    SetConsoleMode(OUTPUT_HANDLE, old_out);
    SetConsoleCP(cp_in);
    SetConsoleOutputCP(cp_out);
    raw = 0;
}
void blood_restore_abnormal_exit(void) {
    sys_term_cooked();
}
void blood_restore_abnormal_exit_async(void) {
    sys_term_cooked();
}
int sys_term_raw(void) {
    if (raw)
        return 0;
    if (!GetConsoleMode(INPUT_HANDLE, &old_in) || !GetConsoleMode(OUTPUT_HANDLE, &old_out))
        return -1;
    cp_in = GetConsoleCP();
    cp_out = GetConsoleOutputCP();
    raw = 1;
    if (!SetConsoleMode(INPUT_HANDLE, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_EXTENDED_FLAGS) ||
        !SetConsoleMode(OUTPUT_HANDLE, old_out | ENABLE_VIRTUAL_TERMINAL_PROCESSING) || !SetConsoleCP(CP_UTF8) ||
        !SetConsoleOutputCP(CP_UTF8)) {
        sys_term_cooked();
        return -1;
    }
    size = sys_term_size();
    sys_watch_quit();
    return 0;
}
void sys_question(int open) {
    if (open && sys_is_tty(0))
        FlushConsoleInputBuffer(INPUT_HANDLE);
}
static int ready(void) {
    if (eof)
        return 0;
    if (sys_is_tty(0)) {
        INPUT_RECORD r;
        DWORD n;
        while (PeekConsoleInputW(INPUT_HANDLE, &r, 1, &n) && n) {
            if (r.EventType == KEY_EVENT && r.Event.KeyEvent.bKeyDown && r.Event.KeyEvent.uChar.UnicodeChar)
                return 1;
            if (!ReadConsoleInputW(INPUT_HANDLE, &r, 1, &n))
                break;
        }
        return 0;
    }
    DWORD n;
    return GetFileType(INPUT_HANDLE) != FILE_TYPE_PIPE || !PeekNamedPipe(INPUT_HANDLE, NULL, 0, NULL, &n, NULL) || n;
}
int sys_stdin_ready(int ms) {
    uint64_t start = sys_now_ms();
    while (!ready()) {
        if (eof || quit || (ms >= 0 && sys_now_ms() - start >= (unsigned)ms))
            return 0;
        Sleep(5);
    }
    return 1;
}
int64_t sys_stdin_read(byte_t *buf, size_t cap) {
    if (eof)
        return -1;
    if (!ready())
        return 0;
    DWORD n;
    if (ReadFile(INPUT_HANDLE, buf, (DWORD)cap, &n, NULL) && n)
        return n;
    eof = 1;
    return -1;
}
uint32_t sys_wait(int ms) {
    uint64_t start = sys_now_ms();
    for (;;) {
        unsigned ev = InterlockedExchange(&quit, 0) ? SYS_EV_QUIT : 0;
        if (ready())
            ev |= SYS_EV_STDIN;
        if (net_ready())
            ev |= SYS_EV_NET;
        if (child_ready())
            ev |= SYS_EV_PROC;
        if (retry_output && sys_now_ms() - start >= 5)
            ev |= SYS_EV_STDOUT;
        if (raw && size != sys_term_size()) {
            size = sys_term_size();
            ev |= SYS_EV_RESIZE;
        }
        if (ev || (ms >= 0 && sys_now_ms() - start >= (unsigned)ms))
            return ev;
        Sleep(5);
    }
}
void sys_pipe_open(void) {
    DWORD mode = PIPE_NOWAIT;
    if (GetFileType(OUTPUT_HANDLE) == FILE_TYPE_PIPE)
        SetNamedPipeHandleState(OUTPUT_HANDLE, &mode, NULL, NULL);
}
int64_t sys_pipe_write(const byte_t *data, size_t len) {
    DWORD n;
    retry_output = 0;
    if (!WriteFile(OUTPUT_HANDLE, data, (DWORD)min(len, 16384), &n, NULL))
        return -1;
    retry_output = !n;
    return n;
}
int sys_stdout_write(const byte_t *data, size_t len) {
    while (len) {
        int64_t n = sys_pipe_write(data, len);
        if (n <= 0)
            return -1;
        data += n;
        len -= n;
    }
    return 0;
}
void sys_term_exit(const byte_t *text, size_t len, int code) {
    sys_proc_shutdown();
    sys_stdout_write(text, len);
    sys_term_cooked();
    fflush(NULL);
    ExitProcess(code);
}
int run_interactive(const byte_t *cmd, size_t len);
int sys_term_run(const byte_t *cmd, size_t len) {
    if (!len || cmd[len - 1])
        return -1;
    int restore = raw;
    sys_term_cooked();
    int rc = run_interactive(cmd, len - 1);
    if (restore)
        sys_term_raw();
    return rc;
}
