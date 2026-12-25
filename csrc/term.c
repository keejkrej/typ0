#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "sys.h"
#include "mcp.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define MAX_PROC_FDS 512
#define MAX_MCP_FDS 32

static int32_t g_mcp_watch = 0;

void sys_mcp_watch(int32_t delta) {
    int32_t next = g_mcp_watch + delta;
    g_mcp_watch = next < 0 ? 0 : next;
}

static const char RESTORE_SEQ[] = "\x1b[?2004l\x1b[?25h\x1b[?7h\x1b[<u";

enum { SIG_RESIZE = 1u, SIG_QUIT = 2u, SIG_CONT = 4u, SIG_CHILD = 8u };

static struct termios g_orig;
static struct termios g_raw;
static volatile sig_atomic_t g_raw_on;
static int g_stdin_tty = -1;
static volatile sig_atomic_t g_stdin_eof;
static volatile sig_atomic_t g_stdin_hup;
static int g_wake_r = -1;
static int g_wake_w = -1;
static atomic_uint g_pending;
static int g_pipe;
static int g_out_full;
static int g_children;  // before the first child there is nothing to ask proc.c and mcp.c

static void term_cook(const void *text, size_t n) {
    const char *p = text;
    if (!g_raw_on) return;
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_orig);
    while (n > 0) {
        ssize_t w = write(STDOUT_FILENO, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
        } else if (w == 0 || errno != EINTR) {
            break;
        }
    }
}

static void term_restore(void) {
    term_cook(RESTORE_SEQ, sizeof(RESTORE_SEQ) - 1);
    g_raw_on = 0;
}

void sys_term_cooked(void) { term_restore(); }

// Not with exit: OpenSSL would clean up while a thread may still load it or use it, and crash.
void sys_term_exit(const uint8_t *text, size_t len, int32_t code) {
    term_cook(text, len);
    sys_proc_shutdown();
    sys_mcp_shutdown();
    _exit(code);
}

static void on_wake_signal(int sig) {
    int saved = errno;
    unsigned bits = sig == SIGCHLD ? SIG_CHILD
                  : sig == SIGWINCH ? SIG_RESIZE
                  : sig == SIGCONT ? (SIG_CONT | SIG_RESIZE) : SIG_QUIT;
    (void)atomic_fetch_or_explicit(&g_pending, bits, memory_order_relaxed);
    if (g_wake_w >= 0) {
        char byte = 0;
        (void)write(g_wake_w, &byte, 1);
    }
    errno = saved;
}

static void set_handler(int sig, void (*fn)(int), int flags) {
    struct sigaction sa = {.sa_handler = fn, .sa_flags = flags};
    (void)sigaction(sig, &sa, NULL);
}

// Without a handler the signal ends the program. SA_RESETHAND takes it away before, but not for SIGTRAP, the signal of a failed check on macOS.
static void on_fatal_signal(int sig) {
    term_restore();
    set_handler(sig, SIG_DFL, 0);
    (void)raise(sig);
}

static void on_stop_signal(int sig) {
    int saved = errno;
    (void)sig;
    term_cook(RESTORE_SEQ, sizeof(RESTORE_SEQ) - 1);
    (void)raise(SIGSTOP);
    errno = saved;
}

void sys_watch_children(void) {
    if (!g_children) set_handler(SIGCHLD, on_wake_signal, SA_NOCLDSTOP);
    g_children = 1;
}

// Signals write here to end a poll. Made by the first wait, after the first frame.
static void wake_pipe(void) {
    int p[2];
    if (g_wake_r >= 0 || pipe(p) != 0) return;
    for (int i = 0; i < 2; i++) {
        (void)fcntl(p[i], F_SETFL, O_NONBLOCK);
        (void)fcntl(p[i], F_SETFD, FD_CLOEXEC);
    }
    g_wake_r = p[0];
    g_wake_w = p[1];
}

static void drain_wake_pipe(void) {
    char buf[64];
    ssize_t n;
    do n = read(g_wake_r, buf, sizeof(buf));
    while (n > 0 || (n < 0 && errno == EINTR));
}

int32_t sys_term_raw(void) {
    static const uint8_t wake[] = {SIGWINCH, SIGTERM, SIGHUP, SIGINT, SIGCONT};
    static const uint8_t fatal[] = {SIGSEGV, SIGQUIT, SIGTRAP, SIGILL, SIGABRT, SIGBUS};
    if (tcgetattr(STDIN_FILENO, &g_orig) != 0) return -1;
    g_raw = g_orig;
    g_raw.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    g_raw.c_iflag &= ~(tcflag_t)(IXON | ICRNL);
    g_raw.c_oflag &= ~(tcflag_t)OPOST;
    g_raw.c_cc[VMIN] = 0;
    g_raw.c_cc[VTIME] = 0;
    // The handlers come first: a signal in between would leave the terminal raw.
    g_raw_on = 1;
    set_handler(SIGPIPE, SIG_IGN, 0);
    set_handler(SIGTSTP, on_stop_signal, 0);
    for (size_t i = 0; i < sizeof(wake); i++) set_handler(wake[i], on_wake_signal, 0);
    for (size_t i = 0; i < sizeof(fatal); i++) set_handler(fatal[i], on_fatal_signal, SA_RESETHAND | SA_NODEFER);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &g_raw) != 0) {
        g_raw_on = 0;
        return -1;
    }
    g_stdin_tty = 1;
    g_stdin_eof = 0;
    g_stdin_hup = 0;
    return 0;
}

void sys_pipe_open(void) {
    static const uint8_t wake[] = {SIGTERM, SIGHUP, SIGINT};
    set_handler(SIGPIPE, SIG_IGN, 0);
    for (size_t i = 0; i < sizeof(wake); i++) set_handler(wake[i], on_wake_signal, 0);
    if (!isatty(STDOUT_FILENO)) (void)fcntl(STDOUT_FILENO, F_SETFL, fcntl(STDOUT_FILENO, F_GETFL) | O_NONBLOCK);
    g_pipe = 1;
}

int64_t sys_pipe_write(const uint8_t *data, size_t len) {
    ssize_t n;
    do n = write(STDOUT_FILENO, data, len);
    while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    if (n < 0) n = 0;
    g_out_full = (size_t)n < len;
    return n;
}

uint32_t sys_term_size(void) {
    struct winsize ws;
    static const uint8_t fds[] = {STDOUT_FILENO, STDIN_FILENO, STDERR_FILENO};
    for (size_t i = 0; i < sizeof(fds); i++)
        if (ioctl(fds[i], TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) return ((uint32_t)ws.ws_col << 16) | (uint32_t)ws.ws_row;
    return (80u << 16) | 24u;
}

int32_t sys_is_tty(int32_t fd) { return isatty(fd) == 1; }

uint64_t sys_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

uint64_t sys_unix_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int64_t sys_stdin_read(uint8_t *buf, size_t cap) {
    if (g_stdin_eof) return -1;
    if (buf == NULL || cap == 0) return 0;
    if (g_pipe && poll(&(struct pollfd){STDIN_FILENO, POLLIN, 0}, 1, 0) == 0) return 0;
    ssize_t n = read(STDIN_FILENO, buf, cap);
    if (n > 0) return (int64_t)n;
    if (n == 0) {
        if (g_stdin_tty < 0) g_stdin_tty = isatty(STDIN_FILENO) == 1 ? 1 : 0;
        if (g_stdin_tty && !g_stdin_hup) return g_raw_on ? 0 : -1;  // Ctrl+D, while the terminal edits the lines
        g_stdin_eof = 1;
        return -1;
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
    g_stdin_eof = 1;
    return -1;
}

int32_t sys_stdout_write(const uint8_t *data, size_t len) {
    if (len == 0) return 0;
    if (data == NULL) return -1;
    while (len > 0) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n > 0) {
            data += n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = {STDOUT_FILENO, POLLOUT, 0};
            int pr = poll(&p, 1, -1);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
        } else {
            return -1;
        }
    }
    return 0;
}

// Without raw mode a signal would end the program and leave its commands running.
void sys_watch_quit(void) {
    set_handler(SIGPIPE, SIG_IGN, 0);
    set_handler(SIGINT, on_wake_signal, 0);
    set_handler(SIGTERM, on_wake_signal, 0);
    set_handler(SIGHUP, on_wake_signal, 0);
    set_handler(SIGWINCH, on_wake_signal, 0);
}

int32_t sys_stdin_ready(int32_t timeout_ms) {
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    return poll(&p, 1, timeout_ms) > 0;
}

uint32_t sys_wait(int32_t timeout_ms) {
    enum { IN, NET, WAKE, CHILD };
    uint64_t deadline = timeout_ms < 0 ? 0 : sys_now_ms() + (uint64_t)timeout_ms;
    wake_pipe();
    for (;;) {
        int32_t fds[MAX_PROC_FDS + MAX_MCP_FDS];
        int children = 0, child_ms = -1;
        if (g_children) {
            children = sys_proc_fds(fds, MAX_PROC_FDS);
            if (g_mcp_watch > 0) children += sys_mcp_fds(fds + children, MAX_MCP_FDS);
            child_ms = sys_proc_timeout_ms();
        }
        struct pollfd p[CHILD + MAX_PROC_FDS + MAX_MCP_FDS + 1];  // poll skips the ones below 0
        p[IN] = (struct pollfd){(g_raw_on || g_pipe) && !g_stdin_eof ? STDIN_FILENO : -1, POLLIN, 0};
        p[NET] = (struct pollfd){sys_net_wake_fd(), POLLIN, 0};
        p[WAKE] = (struct pollfd){g_wake_r, POLLIN, 0};
        for (int i = 0; i < children; i++) p[CHILD + i] = (struct pollfd){fds[i], POLLIN, 0};

        p[CHILD + children] = (struct pollfd){STDOUT_FILENO, POLLOUT, 0};

        int wait_ms = -1;
        if (timeout_ms >= 0) {
            uint64_t now = sys_now_ms();
            wait_ms = now < deadline ? (int)(deadline - now) : 0;
        }
        if (child_ms >= 0 && (wait_ms < 0 || child_ms < wait_ms)) wait_ms = child_ms;
#ifdef __APPLE__
        int wire_ms = sys_wire_tick();
        if (wire_ms >= 0 && (wait_ms < 0 || wire_ms < wait_ms)) wait_ms = wire_ms;
#endif
        if (atomic_load_explicit(&g_pending, memory_order_relaxed)) wait_ms = 0;

        int net = children || g_out_full ? -2 : sys_net_poll(p, wait_ms);
        int r = net == -2 ? poll(p, (nfds_t)(CHILD + children + g_out_full), wait_ms) : net;
        int failed = r < 0 && errno != EINTR;
        uint32_t ev = 0;
        if (r > 0) {
            if (p[IN].revents) ev |= SYS_EV_STDIN;
            if (p[IN].revents & (POLLHUP | POLLERR)) g_stdin_hup = 1;
            if (p[IN].revents & POLLNVAL) g_stdin_eof = 1;
            if (p[NET].revents) ev |= SYS_EV_NET;
            if (p[NET].revents && net == -2) sys_net_wake_drain();
            if (p[WAKE].revents) drain_wake_pipe();
            for (int i = 0; i < children; i++)
                if (p[CHILD + i].revents) ev |= SYS_EV_PROC;
        }
        if (r > 0 && net == -2 && g_out_full && p[CHILD + children].revents) {
            g_out_full = 0;
            ev |= SYS_EV_STDOUT;
        }
        unsigned bits = atomic_exchange_explicit(&g_pending, 0, memory_order_relaxed);
        if ((bits & SIG_CONT) && g_raw_on) (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_raw);
        if (bits & SIG_RESIZE) ev |= SYS_EV_RESIZE;
        if (bits & SIG_QUIT) ev |= SYS_EV_QUIT;
        if (bits & SIG_CHILD) ev |= SYS_EV_PROC;
        if (r == 0 && ev == 0 && child_ms >= 0) sys_proc_tick();
        if (r == 0 || ev != 0 || failed) return ev;
    }
}

int32_t sys_term_run(const uint8_t *cmd, size_t len) {
    if (!len || cmd[len - 1]) return -1;
    char *argv[] = {"sh", "-c", (char *)cmd, NULL};
    int raw = g_raw_on;
    term_restore();
    pid_t pid;
    int st = -1;
    if (posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ) == 0) {
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    if (raw) (void)sys_term_raw();
    return st;
}
