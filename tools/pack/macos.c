/* The start of the packed program on macOS.
   The data is unpacked before the program runs, because it may pass any of it to the kernel, which fails on pages that are not there. Code is
   unpacked when it first runs: until then its pages have no access, and the handler of the fault unpacks the block that it hit. Two threads
   unpack what always runs in the meantime. pack.c has checked the layout, so nothing is checked here. */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include "codec.h"
#include "macos.h"

#define PAGE 0x4000u
#define MAX_IMPORTS 256
#define HELPERS 2
#define CALL(type, name) ((type)find(name))
#ifdef RECORD
#define RECORD_ROOM 0x10000u
#else
#define RECORD_ROOM 0
#endif

extern const struct pack pack __asm("section$start$__TEXT$__payload");

typedef int (*protect_fn)(void *, size_t, int);
typedef int (*sigaction_fn)(int, const struct sigaction *, struct sigaction *);

enum { PACKED, BUSY, READY };

static uint8_t *image;
static struct unpack_model model;
static atomic_uint unpacked_sections;
static protect_fn protect;
static sigaction_fn set_action;
static int (*send)(int);
static pid_t (*process)(void);
static pid_t owner;
static atomic_uchar state[MAX_BLOCKS];
static atomic_uint taken;
/* A helper sleeps on `wanted` until the first fault, which comes with the first key, and then unpacks what a prompt needs. */
static atomic_uint wanted;
static int (*_Atomic wake)(uint32_t, void *, uint64_t);
/* What the program wants done on SIGBUS, the signal for a page without access. It takes effect at the first one that is not about packed code. */
static struct sigaction theirs;
static atomic_uchar given_back;

static void *find(const char *name) {
    void *symbol = dlsym(RTLD_NEXT, name);
    if (!symbol) __builtin_trap();
    return symbol;
}

/* The packer turns the targets of bl and adrp into absolute ones, which repeat and so compress. This undoes it. */
static void unfilter(uint32_t pc, uint32_t end) {
    for (; pc < end; pc += 4) {
        uint32_t *at = (uint32_t *)(image + pc), w = *at;
        if (w >> 26 == 0x25) {
            *at = 0x94000000u | ((w - (pc >> 2)) & 0x03ffffffu);
        } else if ((w & 0x9f000000u) == 0x90000000u) {
            uint32_t page = ((w >> 29) & 3) | ((w >> 3) & 0x1ffffcu);
            page -= pc >> 12;
            *at = (w & 0x9f00001fu) | (page & 3) << 29 | (page & 0x1ffffcu) << 3;
        }
    }
}

/* Unpacks a section of the model, which code needs. */
static void load_section(uint32_t i) {
    const struct packed *s = &pack.sections[i];
    if (!unpack_section(&model, (const uint8_t *)&pack + s->src, s->size)) __builtin_trap();
    atomic_fetch_add(&unpacked_sections, 1);
}

/* Makes a block ready that nobody has started. Until then no other thread can run any of it. */
static void unpack(uint32_t i) {
    unsigned char packed = PACKED;
    if (!atomic_compare_exchange_strong(&state[i], &packed, BUSY)) return;
    const struct packed_block *b = &pack.blocks[i];
    uint8_t *p = image + b->at;
    uint32_t end = b->at + b->raw;
    if (i >= CODE) protect(p, b->raw, PROT_READ | PROT_WRITE);
    while (i >= SHARED && atomic_load(&unpacked_sections) < SECTIONS) __asm__ volatile("yield");
    if (!unpack_block((const uint8_t *)&pack + b->packed.src, b->packed.size, p, b->raw)) __builtin_trap();
    if (i >= SHARED) {
        unfilter(b->at, end);
        for (uint32_t at = b->at; at < end; at += 64) __asm__ volatile("dc cvau, %0" :: "r"(image + at));
        __asm__ volatile("dsb ish");
        for (uint32_t at = b->at; at < end; at += 64) __asm__ volatile("ic ivau, %0" :: "r"(image + at));
        __asm__ volatile("dsb ish\nisb");
    }
    if (i >= CODE) protect(p, b->raw, PROT_READ | PROT_EXEC);
    atomic_store(&state[i], READY);
}

/* Makes a block ready, or waits until the thread that is at it has done so. */
static void load(uint32_t i) {
    for (unpack(i); atomic_load(&state[i]) != READY; unpack(i)) {
        /* A fork copies the blocks that other threads were at, but not the threads: the child starts those over. */
        if (process() != owner) {
            owner = process();
            for (uint32_t k = 0; k < pack.nblocks; k++) {
                unsigned char busy = BUSY;
                atomic_compare_exchange_strong(&state[k], &busy, PACKED);
            }
        }
        __asm__ volatile("yield");
    }
}

/* Works on the queue of what to unpack ahead, which is the model, the constants, and then the blocks of code, up to the end of a group. */
static void work(uint32_t group) {
    uint32_t n = atomic_load(&taken);
    while (n < SECTIONS + pack.ahead[group] - CONSTANTS) {
        if (!atomic_compare_exchange_weak(&taken, &n, n + 1)) continue;
        if (n < SECTIONS) load_section(n);
        else unpack(n - SECTIONS + CONSTANTS);
        n = atomic_load(&taken);
    }
}

static __attribute__((noinline)) void load_all(void) {
    for (uint32_t i = 0; i < pack.nblocks; i++) load(i);
}

/* Unmaps the whole pages between two places. */
static __attribute__((noinline)) void drop(const void *from, const void *to) {
    uintptr_t start = ((uintptr_t)from + PAGE - 1) & -(uintptr_t)PAGE;
    CALL(int (*)(void *, size_t), "munmap")((void *)start, ((uintptr_t)to & -(uintptr_t)PAGE) - start);
}

/* A fork and the end of the packed program wait for each other: the child has all that blocks are unpacked from, or it has all blocks. */
static atomic_uint held;
static void hold(void) {
    while (atomic_exchange(&held, 1)) __asm__ volatile("yield");
}
static void let_go(void) { atomic_store(&held, 0); }

/* A session with a prompt runs most of the code. When the rest is unpacked too, the model and the packed program can go, which take far more memory.
   A thread reads them only before it makes a block ready, and all blocks are, so nobody does any more. */
static void finish(void) {
    load_all();
    hold();
    drop(&model, &model + 1);
    drop((const uint8_t *)&pack + pack.rest, (const uint8_t *)&pack + pack.rest_end);
    let_go();
}

/* No signal may land on a helper: its handler could be in the very block that the helper is unpacking. */
static void *help(void *group) {
    sigset_t all = ~0u;
    CALL(int (*)(int, const sigset_t *, sigset_t *), "pthread_sigmask")(SIG_SETMASK, &all, NULL);
    CALL(int (*)(pthread_t), "pthread_detach")(CALL(pthread_t (*)(void), "pthread_self")());
    work((uint32_t)(uintptr_t)group);
    if ((uintptr_t)group == OPTION || atomic_exchange(&wake, CALL(int (*)(uint32_t, void *, uint64_t), "__ulock_wake"))) return NULL;
    if ((uintptr_t)group == KEYS) {
        int (*sleep_on)(uint32_t, void *, uint64_t, uint32_t) = CALL(int (*)(uint32_t, void *, uint64_t, uint32_t), "__ulock_wait");
        while (!atomic_load(&wanted)) sleep_on(1, &wanted, 0, 0); /* 1: while it has this value, 0 */
        work(PROMPT);
    }
    finish();
    return NULL;
}

#ifdef RECORD
#include "record.h"
#endif

/* Runs with all signals blocked, for the same reason. */
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)info;
    int saved = errno;
    const _STRUCT_MCONTEXT64 *cpu = ((const ucontext_t *)context)->uc_mcontext;
    uint64_t at = cpu->__es.__far - (uint64_t)image;
#ifdef RECORD
    if (record_hit(at, context)) return;
#endif
    /* 0x20: an instruction could not be fetched. The pc says nothing: when SIGINT comes with the fault, its handler is entered first, and the pc
       is there. */
    if (cpu->__es.__esr >> 26 == 0x20 && at < pack.blocks[SHARED].at) {
        uint32_t i = CODE;
        while (i + 1 < pack.nblocks && at >= pack.blocks[i + 1].at) i++;
        if (i >= pack.ahead[KEYS] && !atomic_exchange(&wanted, 1) && atomic_load(&wake)) wake(1, &wanted, 0);
        load(i);
    } else {
        /* A crash, or a signal that somebody sent: nothing tells which. Both are the program's own matter from now on. Its handler may be in any
           block, and gets the signal as soon as this one returns. */
        load_all();
        atomic_store(&given_back, 1);
        set_action(SIGBUS, &theirs, NULL);
        send(sig);
    }
    errno = saved;
}

/* What the program calls as sigaction, so that it does not replace on_fault. */
static int hook_sigaction(int sig, const struct sigaction *new, struct sigaction *old) {
    if (sig != SIGBUS || atomic_load(&given_back)) return set_action(sig, new, old);
    struct sigaction before = theirs;
    if (new) theirs = *new;
    if (old) *old = before;
    return 0;
}

/* Fills in the pointers of the data. */
static void bind(void) {
    void *imports[MAX_IMPORTS];
    char *name = (char *)image + pack.names;
    for (uint32_t i = 0; name < (char *)image + pack.names_end; i++) {
        imports[i] = *name == OURS ? (void *)hook_sigaction : find(name);
        /* The program expects zeros where the names are. */
        while (*name) *name++ = 0;
        name++;
    }
    /* Each holds what it points to, the distance to the next one, and in the top bit whether it is an import. */
    uint8_t *at = image + pack.pointers;
    for (uint32_t step = 1; step;) {
        uint64_t value = *(uint64_t *)at;
        step = value >> 32 & 0x7fffffff;
        *(void **)at = value >> 63 ? imports[(uint32_t)value] : image + (uint32_t)value;
        at += step;
    }
}

int main(int argc, char **argv, char **envp) {
    protect = CALL(protect_fn, "mprotect");
    set_action = CALL(sigaction_fn, "sigaction");
    send = CALL(int (*)(int), "raise");
    process = CALL(pid_t (*)(void), "getpid");
    owner = process();
    CALL(int (*)(void (*)(void), void (*)(void), void (*)(void)), "pthread_atfork")(hold, let_go, let_go);
    image = CALL(void *(*)(void *, size_t, int, int, int, off_t), "mmap")(NULL, pack.size + RECORD_ROOM, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (image == MAP_FAILED) return 127;
    uint32_t shared = pack.blocks[SHARED].at;
    protect(image + shared, pack.size - shared, PROT_READ | PROT_WRITE);

    unpack_with = &model;
    /* The helpers go on with the code for the first keys while the screen comes up. */
    uint32_t group = argc < 2 ? SCREEN : argv[1][0] == '-' ? OPTION : PROMPT;
    uintptr_t further = group == SCREEN ? KEYS : group;
    for (int i = 0; i < HELPERS; i++) {
        pthread_t thread;
        CALL(int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *), "pthread_create")(&thread, NULL, help, (void *)further);
    }
    load(DATA);
    bind();
    work(group);
    for (uint32_t i = CONSTANTS; i <= CODE; i++) load(i);
    protect(image + shared, pack.writable - shared, PROT_READ | PROT_EXEC);

    struct sigaction ours = {.sa_mask = ~0u, .sa_flags = SA_SIGINFO};
    ours.sa_sigaction = on_fault;
    set_action(SIGBUS, &ours, NULL);
#ifdef RECORD
    for (uint32_t i = CODE; i < pack.nblocks; i++) load(i);
    record_start();
#endif
    for (uint32_t i = 0; i < pack.inits_size; i += 4) ((void (*)(void))(image + *(uint32_t *)(image + pack.inits + i)))();
    return ((int (*)(int, char **, char **))(image + pack.entry))(argc, argv, envp);
}
