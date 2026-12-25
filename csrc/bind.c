// macOS binds every function that a program imports before main, 3 us each. These ones bind at their first call.
#if defined(__APPLE__) && defined(__arm64__)
#include <dlfcn.h>
#include <stdint.h>

// __error stays out: binding it late could change the errno it is asked for.
// sigaction stays an import: the packed program puts its own there, so that term.c cannot take away the handler that unpacks code.
// All of it is one piece of code for the linker (.alt_entry), so that it stays with what runs first.
__asm__(
    ".set index, 0\n"
    ".macro bind names:vararg\n"
    ".irp name, \\names\n"
    ".private_extern _\\name\n"
    ".alt_entry _\\name\n"
    "_\\name:\n"
    "mov w17, #index\n"
    "b _bind_call\n"
    ".set index, index + 1\n"
    ".section __TEXT,__const\n"
    ".asciz \"\\name\"\n"
    ".text\n"
    ".endr\n"
    ".endm\n"
    ".section __TEXT,__const\n"
    "_bind_names:\n"
    ".text\n"
    ".p2align 2\n"
    "_bind_call:\n"
    "adrp x16, _bind_slots@PAGE\n"
    "add x16, x16, _bind_slots@PAGEOFF\n"
    "ldr x16, [x16, w17, uxtw #3]\n"
    "cbz x16, Lbind_late\n"
    "br x16\n"
    "Lbind_late:\n"
    "stp x29, x30, [sp, #-96]!\n"
    "mov x29, sp\n"
    "stp x0, x1, [sp, #16]\n"
    "stp x2, x3, [sp, #32]\n"
    "stp x4, x5, [sp, #48]\n"
    "stp x6, x7, [sp, #64]\n"
    "str x8, [sp, #80]\n"
    "mov w0, w17\n"
    "bl _bind_find\n"
    "mov x16, x0\n"
    "ldp x0, x1, [sp, #16]\n"
    "ldp x2, x3, [sp, #32]\n"
    "ldp x4, x5, [sp, #48]\n"
    "ldp x6, x7, [sp, #64]\n"
    "ldr x8, [sp, #80]\n"
    "ldp x29, x30, [sp], #96\n"
    "br x16\n"
    "bind getenv, open, close, read, write, ioctl, isatty, fcntl, pipe, poll, tcgetattr, tcsetattr, clock_gettime\n"
    "bind mmap, munmap, madvise, malloc, calloc, realloc, free, memcpy, memmove, memcmp, memchr, bzero, strlen\n"
    "bind access, atexit, clock_gettime_nsec_np, dlerror, fchmod, fflush, flock, fstat, fstatat, getcwd, getentropy, getpagesize\n"
    "bind getpid, kill, lstat, mkdir, mprotect, nanosleep, openat, posix_memalign, pread, pwrite, raise, readlink\n"
    "bind renameat, rmdir, sched_yield, snprintf, socket, stat, strchr, strcmp, strncmp, strrchr, unlink, unlinkat\n"
    "bind waitpid, exit, __getdirentries64, __memcpy_chk, __stack_chk_fail, __ulock_wait, __ulock_wake\n"
    "bind posix_spawn, posix_spawnp, posix_spawnattr_init, posix_spawnattr_destroy, posix_spawnattr_setflags\n"
    "bind posix_spawnattr_setsigdefault, posix_spawn_file_actions_init, posix_spawn_file_actions_destroy\n"
    "bind posix_spawn_file_actions_addchdir_np, posix_spawn_file_actions_addclose, posix_spawn_file_actions_adddup2\n"
    "bind posix_spawn_file_actions_addopen, pthread_create, pthread_join, pthread_sigmask\n"
    "bind pthread_attr_init, pthread_attr_destroy, pthread_attr_set_qos_class_np, pthread_attr_setdetachstate, pthread_attr_setguardsize\n"
    "bind pthread_attr_setstacksize, pthread_cond_signal, pthread_cond_wait, pthread_mutex_lock, pthread_mutex_unlock\n"
    "bind kqueue, kevent, connect, send, recv, getsockopt, setsockopt, inet_pton, strerror, posix_spawn_file_actions_addinherit_np\n"
    "bind DNSServiceGetAddrInfo, DNSServiceProcessResult, DNSServiceRefDeallocate, DNSServiceRefSockFD\n"
    "bind bind, listen, accept, getsockname\n"
    "bind fork, _exit, confstr, getpgid, getuid, proc_pidinfo, strcpy\n"
    ".zerofill __DATA,__bss,_bind_slots,index*8,3\n"
);

extern const char bind_names[];
extern void *bind_slots[];

__attribute__((used)) void *bind_find(uint32_t index) {
    static void *system;
    const char *name = bind_names;
    for (uint32_t i = index; i > 0; name++) i -= !*name;
    if (!system) system = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY | RTLD_NOLOAD);
    return bind_slots[index] = dlsym(system, name);
}
#endif
