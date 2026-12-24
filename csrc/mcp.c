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

#include "mcp.h"
#include "sys.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define MCP_OPEN 32
#define MCP_SLOTS 96  // some are for servers on their way out
#define MCP_KILL_MS 300

// A server keeps its slot after it was closed, until it is dead. No pid: the slot is free.
typedef struct {
    pid_t pid;
    int in_fd, out_fd;
    int reaped, closed, killed;
    uint64_t kill_ms;
} Slot;

static Slot g_slots[MCP_SLOTS];

static void mcp_kill_group(pid_t pid, int sig) {
    (void)kill(-pid, sig);
    (void)kill(pid, sig);
}

void sys_mcp_shutdown(void) {
    for (Slot *s = g_slots; s < g_slots + MCP_SLOTS; s++)
        if (s->pid) mcp_kill_group(s->pid, SIGKILL);
}

void mcp_tick_internal(void) {
    uint64_t now = sys_now_ms();
    for (Slot *s = g_slots; s < g_slots + MCP_SLOTS; s++) {
        if (!s->pid) continue;
        int st;
        // proc.c waits for any child, so this one can be gone already, which is an error here.
        if (!s->reaped) s->reaped = waitpid(s->pid, &st, WNOHANG) != 0;
        if (!s->closed) continue;
        if (!s->killed && now >= s->kill_ms) {
            mcp_kill_group(s->pid, SIGKILL);
            s->killed = 1;
        }
        if (s->reaped && s->killed) s->pid = 0;
    }
}

static Slot *mcp_slot(int32_t h) {
    mcp_tick_internal();
    return h < 0 || h >= MCP_SLOTS || !g_slots[h].pid || g_slots[h].closed ? NULL : &g_slots[h];
}

static void mcp_close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

// The same file above stdin, stdout and stderr, and closed in every child.
static int mcp_move_high(int fd) {
    int n = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return n;
}

static int mcp_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) >= 0;
}

// Splits a block of entries that each end in a NUL. Returns the end of the list.
static char **mcp_entries(char **out, char *p, const char *end) {
    for (; p < end; p += strlen(p) + 1) *out++ = p;
    return out;
}

static int mcp_spawn_child(char **argv, char **envp, const char *cwd, int in_r, int out_w, pid_t *pid) {
#if defined(__APPLE__)
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&fa) != 0) return -1;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return -1;
    }
    sigset_t defs;
    sigemptyset(&defs);
    sigaddset(&defs, SIGPIPE);
    sigaddset(&defs, SIGINT);
    sigaddset(&defs, SIGQUIT);
    sigaddset(&defs, SIGTERM);
    sigaddset(&defs, SIGHUP);
    sigaddset(&defs, SIGWINCH);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    int bad = (*cwd && posix_spawn_file_actions_addchdir_np(&fa, cwd))
#pragma clang diagnostic pop
        || posix_spawn_file_actions_adddup2(&fa, in_r, 0)
        || posix_spawn_file_actions_adddup2(&fa, out_w, 1)
        || posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0)
        || posix_spawnattr_setsigdefault(&attr, &defs)
        || posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF)
        || posix_spawnp(pid, argv[0], &fa, &attr, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    return bad ? -1 : 0;
#else
    *pid = fork();
    if (*pid != 0) return *pid < 0 ? -1 : 0;
    setsid();
    const int sigs[] = {SIGPIPE, SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGWINCH};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) signal(sigs[i], SIG_DFL);
    if ((*cwd && chdir(cwd) != 0) || dup2(in_r, 0) < 0 || dup2(out_w, 1) < 0) _exit(127);
    int null = open("/dev/null", O_WRONLY); // after those two, so that it cannot be one of them
    if (null < 0 || dup2(null, 2) < 0) _exit(127);
    if (null > 2) close(null);
    execvpe(argv[0], argv, envp);
    _exit(127);
#endif
}

int32_t sys_mcp_spawn(const uint8_t *argv, size_t argv_len,
                      const uint8_t *env, size_t env_len,
                      const uint8_t *cwd, size_t cwd_len) {
    static int started;
    if (argv_len == 0 || !argv[0]) return -1;
    if (!started) {
        started = 1;
        (void)atexit(sys_mcp_shutdown);
        sys_watch_children();
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        (void)sigaction(SIGPIPE, &sa, NULL);
    }
    mcp_tick_internal();
    int32_t slot = -1, live = 0;
    for (int32_t i = MCP_SLOTS - 1; i >= 0; i--) {
        if (!g_slots[i].pid) slot = i;
        else live += !g_slots[i].closed;
    }
    if (slot < 0 || live >= MCP_OPEN) return -1;

    // One block for the texts and one for the lists: the arguments, a NULL, and the environment with ours at its end.
    size_t inherited = 0;
    while (environ[inherited]) inherited++;
    char *text = calloc(argv_len + env_len + cwd_len + 3, 1);
    char **list = calloc(argv_len + env_len + inherited + 2, sizeof *list);
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    pid_t pid = 0;
    int ok = 0;
    if (text && list && pipe(in) == 0 && pipe(out) == 0) {
        char *envs = text + argv_len + 1, *dir = envs + env_len + 1;
        memcpy(text, argv, argv_len);
        if (env_len) memcpy(envs, env, env_len);
        if (cwd_len) memcpy(dir, cwd, cwd_len);
        char **envp = mcp_entries(list, text, text + argv_len) + 1, **k = envp;
        for (char **e = environ; *e; e++) {
            size_t n = strcspn(*e, "=");
            char *p = envs;
            while (p < dir - 1 && (strncmp(p, *e, n) != 0 || (p[n] != '=' && p[n] != 0))) p += strlen(p) + 1;
            if (p >= dir - 1) *k++ = *e;
        }
        for (char *p = envs; p < dir - 1; p += strlen(p) + 1)
            if (*p != '=' && strchr(p, '=')) *k++ = p;
        for (int i = 0; i < 2; i++) {
            in[i] = mcp_move_high(in[i]);
            out[i] = mcp_move_high(out[i]);
        }
        ok = in[0] >= 0 && in[1] >= 0 && out[0] >= 0 && out[1] >= 0 && mcp_nonblock(in[1]) && mcp_nonblock(out[0])
            && mcp_spawn_child(list, envp, dir, in[0], out[1], &pid) == 0;
    }
    free(text);
    free(list);
    mcp_close_fd(&in[0]);
    mcp_close_fd(&out[1]);
    if (!ok) {
        mcp_close_fd(&in[1]);
        mcp_close_fd(&out[0]);
        return -1;
    }
    g_slots[slot] = (Slot){.pid = pid, .in_fd = in[1], .out_fd = out[0]};
    return slot;
}

int64_t sys_mcp_read(int32_t h, uint8_t *buf, size_t cap) {
    Slot *s = mcp_slot(h);
    if (!s || s->out_fd < 0) return -1;
    ssize_t n = read(s->out_fd, buf, cap);
    if (n > 0) return n;
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
    mcp_close_fd(&s->out_fd);
    return -1;
}

int64_t sys_mcp_write(int32_t h, const uint8_t *data, size_t len) {
    Slot *s = mcp_slot(h);
    if (!s || s->in_fd < 0) return -1;
    ssize_t n = write(s->in_fd, data, len);
    if (n >= 0) return n;
    if (errno == EINTR || errno == EAGAIN) return 0;
    mcp_close_fd(&s->in_fd);
    return -1;
}

void sys_mcp_close(int32_t h) {
    Slot *s = mcp_slot(h);
    if (!s) return;
    mcp_close_fd(&s->in_fd);
    mcp_close_fd(&s->out_fd);
    if (!s->reaped) mcp_kill_group(s->pid, SIGTERM);
    s->closed = 1;
    s->kill_ms = sys_now_ms() + MCP_KILL_MS;
}

int32_t sys_mcp_fds(int32_t *fds, int32_t cap) {
    mcp_tick_internal();
    int32_t n = 0;
    for (Slot *s = g_slots; s < g_slots + MCP_SLOTS && n < cap; s++)
        if (s->pid && s->out_fd >= 0) fds[n++] = s->out_fd;
    return n;
}

int32_t mcp_timeout_ms_internal(void) {
    uint64_t now = sys_now_ms();
    int32_t best = -1;
    for (Slot *s = g_slots; s < g_slots + MCP_SLOTS; s++) {
        if (!s->pid || !s->closed) continue;
        int32_t ms = s->killed ? 10 : s->kill_ms > now ? (int32_t)(s->kill_ms - now) : 0;
        if (best < 0 || ms < best) best = ms;
    }
    return best;
}
