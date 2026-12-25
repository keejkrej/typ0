/* What pack.c writes for macos.c. All places are offsets, in the image from its start and in the packed program from the start of `struct pack`.
   A file can have any length only in its last segment, __LINKEDIT, as the ones before end with a page. So `struct pack` and the parts that fill its
   page are in __TEXT, after the launcher, and all other parts in __LINKEDIT, from `rest` on. */
#include <stdint.h>

enum {
    MAX_BLOCKS = 128,
    /* The size of a block of code. Large ones pack better, as copies stay within a block. Those of the first groups have one page, so that the threads
       end together. A key waits for a block of what a prompt needs, 0.2 ms; the rest is unpacked right after that and is one block. */
    FIRST_PAGES = 1, PROMPT_PAGES = 4, OTHER_PAGES = 64,
};

/* The groups of hot.txt: what an option needs, the first screen, the first keys, and a first prompt. */
enum { OPTION, SCREEN, KEYS, PROMPT, GROUPS_AHEAD };

/* The image is code, then constants, then from `writable` on data. Block 0 is the data. The next ones are the constants, first those that are no
   texts, and the code that ends in their first page. From CODE on comes the code before that page, by address: what runs first is there first. */
enum { DATA, CONSTANTS, SHARED = CONSTANTS + 2, CODE };

/* Stands for the name of sigaction among the imports, as the launcher has its own. */
enum { OURS = 1 };

/* A part of the packed program. */
struct packed {
    uint32_t src, size;
};

struct packed_block {
    uint32_t at, raw;
    struct packed packed;
};

struct pack {
    uint32_t size, writable;
    uint32_t entry, inits, inits_size;
    uint32_t pointers, names, names_end;
    uint32_t ahead[GROUPS_AHEAD]; /* where the blocks of each group end */
    uint32_t nblocks;
    uint32_t rest, rest_end;
    struct packed sections[3]; /* of the model */
    struct packed_block blocks[];
};
