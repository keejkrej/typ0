#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "sys.h"
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/clonefile.h>
#endif

void sys_fleet_room(int32_t agents) {
    struct rlimit r;
    // Those below 1024 are for libcurl, see sys_spare_low.
    rlim_t need = (agents > 20 ? 1024 : 128) + (rlim_t)agents * 6;
    if (getrlimit(RLIMIT_NOFILE, &r) != 0 || r.rlim_cur >= need) return;
    r.rlim_cur = r.rlim_max < need ? r.rlim_max : need;
    (void)setrlimit(RLIMIT_NOFILE, &r);
}

static int path_of(char out[1024], const uint8_t *path, size_t len) {
    if (len == 0 || len >= 1024) return 0;
    memcpy(out, path, len);
    out[len] = '\0';
    return 1;
}

int32_t sys_clone(const uint8_t *from, size_t from_len, const uint8_t *to, size_t to_len) {
#if defined(__APPLE__)
    char a[1024], b[1024];
    return path_of(a, from, from_len) && path_of(b, to, to_len) && clonefile(a, b, CLONE_NOFOLLOW) == 0 ? 0 : -1;
#else
    (void)from; (void)from_len; (void)to; (void)to_len;
    return -1;
#endif
}

int32_t sys_hold(const uint8_t *path, size_t len) {
    char name[1024];
    int fd = path_of(name, path, len) ? open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600) : -1;
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
    close(fd);
    return -1;
}

void sys_let_go(int32_t lock) { close(lock); }

void sys_remove_run(const uint8_t *runs, size_t runs_len, const uint8_t *name, size_t name_len) {
    char dir[1024], path[1100];
    // Whatever goes wrong before, this only deletes what the program itself puts there: letters and digits below .local/state/<program>/runs.
    if (!path_of(dir, runs, runs_len) || dir[0] != '/' || !strstr(dir, "/.local/state/") || !strstr(dir, "/runs") || strstr(dir, "/..")) return;
    if (name_len == 0 || name_len > 32) return;
    for (size_t i = 0; i < name_len; i++) {
        uint8_t c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return;
    }
    snprintf(path, sizeof path, "%s/%.*s", dir, (int)name_len, (const char *)name);
    char *argv[] = {"rm", "-rf", "--", path, NULL}, *envp[] = {NULL};
    pid_t pid;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t fa;
    if (posix_spawnattr_init(&attr) != 0 || posix_spawn_file_actions_init(&fa) != 0) return;
    // In a session of its own it goes on when this program ends first.
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID) == 0 && posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0) == 0)
        (void)posix_spawn(&pid, "/bin/rm", &fa, &attr, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
}

void sys_question(int32_t open) {
    static struct termios before;
    static int known;
    if (open) known = tcgetattr(STDIN_FILENO, &before) == 0;
    if (!known) return;
    struct termios now = before;
    if (open) now.c_cc[VEOL] = 27;  // Esc ends the line, as Return does
    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &now);
}
