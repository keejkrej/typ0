/* Turns a program into the payload of a launcher (macos.c, linux.c), and a linked launcher into the file to ship. pack.sh runs it.
   usage: pack macos PROGRAM PAYLOAD CUTS   CUTS: the pages where the groups of hot.txt end, as hot.sh prints them
          pack macos-finish LAUNCHER PAYLOAD   drops what the launcher does not need, puts the payload in, and signs it
          pack linux PROGRAM PAYLOAD
          pack linux-finish LAUNCHER        cuts what no segment has */
#include "encode.h"
#include "linux.h"
#include "x86_words.h"

static bytes read_file(const char *path) {
    bytes b = {0};
    char chunk[1 << 16];
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open the input");
    for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) put(&b, chunk, n);
    if (ferror(f)) die("cannot read the input");
    fclose(f);
    return b;
}

static void write_file(const char *path, const bytes *b) {
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(b->p, 1, b->n, f) != b->n || fclose(f)) die("cannot write the output");
}

/* bl holds a distance in instructions and adrp one in pages. As targets they repeat, and so pack better; the launcher undoes this. */
static void filter_arm64(uint8_t *image, uint32_t from, uint32_t to) {
    for (uint32_t pc = from; pc < to; pc += 4) {
        uint32_t w = load32(image + pc);
        if (w >> 26 == 0x25) w = 0x94000000 | ((w + (pc >> 2)) & 0x03ffffff);
        if ((w & 0x9f000000) == 0x90000000) {
            uint32_t page = ((w >> 29 & 3) | (w >> 3 & 0x1ffffc)) + (pc >> 12);
            w = (w & 0x9f00001f) | (page & 3) << 29 | (page & 0x1ffffc) << 3;
        }
        memcpy(image + pc, &w, 4);
    }
}

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/fixup-chains.h>
#include <mach-o/loader.h>
#include "macos.h"

enum { PAGE = 0x4000 };

typedef struct { uint32_t at, size; } range;

/* A Mach-O file and what the packer wants to know of it. Ranges count from the start of the image in memory. */
typedef struct {
    uint8_t *data;
    size_t size;
    struct segment_command_64 *text, *writable, *linkedit;
    range code, stubs, inits, texts, unwind, frames;
    uint32_t entry;
    const uint8_t *fixups;
    uint32_t fixups_size;
} program;

static int is_named(const char *name, const char *want) { return !strncmp(name, want, 16); }

static program read_program(const char *path) {
    bytes b = read_file(path);
    program p = {.data = b.p, .size = b.n};
    const struct mach_header_64 *h = (const void *)b.p;
    if (b.n < sizeof *h || h->magic != MH_MAGIC_64 || h->filetype != MH_EXECUTE) die("not a 64-bit Mach-O program");
    uint8_t *at = b.p + sizeof *h;
    for (uint32_t i = 0; i < h->ncmds; i++, at += ((struct load_command *)at)->cmdsize) {
        uint32_t cmd = ((struct load_command *)at)->cmd;
        if (cmd == LC_MAIN) p.entry = (uint32_t)((struct entry_point_command *)at)->entryoff;
        if (cmd == LC_DYLD_CHAINED_FIXUPS) {
            const struct linkedit_data_command *c = (const void *)at;
            p.fixups = b.p + c->dataoff;
            p.fixups_size = c->datasize;
        }
        if (cmd != LC_SEGMENT_64) continue;
        struct segment_command_64 *s = (void *)at;
        if (is_named(s->segname, "__TEXT")) p.text = s;
        else if (is_named(s->segname, "__DATA")) p.writable = s;
        else if (is_named(s->segname, "__LINKEDIT")) p.linkedit = s;
        else if (!is_named(s->segname, "__PAGEZERO") && s->filesize) die("a segment that the launcher does not know");
        const struct section_64 *c = (const void *)(s + 1);
        for (uint32_t k = 0; k < s->nsects; k++, c++) {
            static const struct { const char *name; size_t where; } known[] = {
                {"__text", offsetof(program, code)}, {"__stubs", offsetof(program, stubs)}, {"__init_offsets", offsetof(program, inits)},
                {"__unwind_info", offsetof(program, unwind)}, {"__eh_frame", offsetof(program, frames)}, {"__cstring", offsetof(program, texts)},
            };
            range r = {(uint32_t)(c->addr - p.text->vmaddr), (uint32_t)c->size};
            for (size_t j = 0; j < sizeof known / sizeof *known; j++) if (is_named(c->sectname, known[j].name)) memcpy((char *)&p + known[j].where, &r, sizeof r);
            if (is_named(c->sectname, "__thread_vars")) die("the launcher does not know thread variables");
        }
    }
    if (!p.text || !p.writable || !p.linkedit || !p.fixups || !p.entry || !p.code.size) die("a part of the program is missing");
    return p;
}

/* A pointer in the data: to a place in the image, or to an import. */
typedef struct { uint32_t at, import, value; } pointer;

static int by_place(const void *a, const void *b) { return (((const pointer *)a)->at > ((const pointer *)b)->at) - (((const pointer *)a)->at < ((const pointer *)b)->at); }

static int read_pointers(const program *p, const uint8_t *image, uint32_t size, pointer **out) {
    const struct dyld_chained_fixups_header *h = (const void *)p->fixups;
    const struct dyld_chained_starts_in_image *all = (const void *)(p->fixups + h->starts_offset);
    if (h->imports_format != DYLD_CHAINED_IMPORT) die("unknown format of imports");
    pointer *list = need(sizeof(pointer) * (size / 8));
    int n = 0;
    for (uint32_t s = 0; s < all->seg_count; s++) {
        if (!all->seg_info_offset[s]) continue;
        const struct dyld_chained_starts_in_segment *c = (const void *)((const uint8_t *)all + all->seg_info_offset[s]);
        if (c->pointer_format != DYLD_CHAINED_PTR_64_OFFSET) die("unknown format of pointers");
        for (uint32_t i = 0; i < c->page_count; i++) {
            if (c->page_start[i] == DYLD_CHAINED_PTR_START_NONE) continue;
            uint32_t at = (uint32_t)c->segment_offset + i * c->page_size + c->page_start[i];
            for (uint32_t step = 1; step; at += step) {
                uint64_t v = load64(image + at);
                uint32_t import = v >> 63;
                if (import ? v >> 24 & 0x7ffffff : v >> 32 & 0x7ffff) die("a pointer with an addend or a tag");
                list[n++] = (pointer){at, import, (uint32_t)v & (import ? 0xffffff : 0xffffffff)};
                step = (v >> 51 & 0xfff) * 4;
            }
        }
    }
    *out = list;
    return n;
}

static void add_block(block *b, int *n, const uint8_t *image, uint32_t from, uint32_t to, int unit) {
    if (*n == MAX_BLOCKS) die("too many blocks");
    if (to - from < 8) die("a block is too small");
    b[(*n)++] = (block){.bytes = image + from, .size = (int)(to - from), .unit = unit};
}

static void pack_macos(const char *in, const char *out, const char *cuts) {
    program p = read_program(in);
    struct pack h = {.writable = (uint32_t)(p.writable->vmaddr - p.text->vmaddr), .entry = p.entry, .inits = p.inits.at, .inits_size = p.inits.size};
    h.size = h.writable + (uint32_t)p.writable->vmsize;
    uint8_t *image = need(h.size);
    memcpy(image, p.data + p.text->fileoff, p.text->filesize);
    memcpy(image + h.writable, p.data + p.writable->fileoff, p.writable->filesize);
    /* Nobody reads the load commands and the unwind tables. */
    memset(image, 0, p.code.at);
    memset(image + p.unwind.at, 0, p.unwind.size);
    memset(image + p.frames.at, 0, p.frames.size);

    pointer *pointers;
    int n = read_pointers(&p, image, h.size, &pointers);
    if (!n) die("no pointers");
    qsort(pointers, (size_t)n, sizeof *pointers, by_place);
    for (int i = 0; i < n; i++) {
        uint64_t v = (uint64_t)pointers[i].import << 63 | (uint64_t)(i + 1 < n ? pointers[i + 1].at - pointers[i].at : 0) << 32 | pointers[i].value;
        memcpy(image + pointers[i].at, &v, 8);
    }
    h.pointers = pointers[0].at;

    /* The names of the imports lie behind the data, where the program expects zeros. The launcher clears them. */
    const struct dyld_chained_fixups_header *f = (const void *)p.fixups;
    uint32_t end = h.size;
    int has_sigaction = 0;
    while (!image[end - 1]) end--;
    h.names = end;
    for (uint32_t i = 0; i < f->imports_count; i++) {
        const char *name = (const char *)p.fixups + f->symbols_offset + (load32(p.fixups + f->imports_offset + 4 * i) >> 9);
        const char ours[] = {'_', OURS, 0};
        if (!strcmp(name, "_sigaction")) name = ours, has_sigaction = 1;
        size_t size = strlen(name + 1) + 1;
        if (end + size > h.size) die("no room for the names of the imports");
        memcpy(image + end, name + 1, size);
        end += (uint32_t)size;
    }
    h.names_end = end;
    if (!has_sigaction) die("the program does not import sigaction, so it could take the faults on packed code away from the launcher");

    /* The blocks, in the order that macos.h gives. */
    static block b[MAX_BLOCKS];
    int nb = 0;
    uint32_t code_end = p.stubs.at + p.stubs.size, shared = code_end & ~(PAGE - 1u), constants_end = h.writable, at = 0, group = 0;
    filter_arm64(image, 0, code_end);
    while (!image[constants_end - 1]) constants_end--;
    /* Texts pack better without the other constants, as each block has tables of its own. */
    uint32_t middle = p.texts.at > code_end && p.texts.at < constants_end ? p.texts.at : code_end + (constants_end - code_end) / 2;
    add_block(b, &nb, image, h.writable, h.names_end, 1);
    add_block(b, &nb, image, code_end, middle, 1);
    add_block(b, &nb, image, middle, constants_end, 1);
    add_block(b, &nb, image, shared, code_end, 4);
    while (at < shared) {
        uint32_t cut = (uint32_t)strtoul(cuts, (char **)&cuts, 10) * PAGE;
        cuts += *cuts == ',';
        if (!cut || cut > shared) cut = shared;
        while (at < cut) {
            uint32_t pages = group < PROMPT ? FIRST_PAGES : group == PROMPT ? PROMPT_PAGES : OTHER_PAGES, to = cut - at > pages * PAGE ? at + pages * PAGE : cut;
            add_block(b, &nb, image, at, to, 4);
            at = to;
        }
        if (group < GROUPS_AHEAD) h.ahead[group++] = (uint32_t)nb;
    }
    while (group < GROUPS_AHEAD) h.ahead[group++] = (uint32_t)nb;
    h.nblocks = (uint32_t)nb;

    bytes sections[SECTIONS], payload = {0};
    compress(b, nb, sections);
    uint32_t model = 0, src = (uint32_t)(sizeof h + sizeof(struct packed_block) * (size_t)nb);
    for (int s = 0; s < SECTIONS; s++) {
        h.sections[s] = (struct packed){src, (uint32_t)sections[s].n};
        src += h.sections[s].size;
        model += h.sections[s].size;
    }
    put(&payload, &h, sizeof h);
    for (int i = 0; i < nb; i++) {
        put(&payload, &(struct packed_block){(uint32_t)(b[i].bytes - image), (uint32_t)b[i].size, {src, (uint32_t)b[i].packed_size}}, sizeof(struct packed_block));
        src += (uint32_t)b[i].packed_size;
    }
    for (int s = 0; s < SECTIONS; s++) put(&payload, sections[s].p, sections[s].n);
    for (int i = 0; i < nb; i++) put(&payload, b[i].packed, b[i].packed_size);
    write_file(out, &payload);
    fprintf(stderr, "%u bytes in %d blocks, and a model of %u, from %u\n", src, nb, model, h.size);
}

static void put_network(bytes *b, uint64_t v, int n) {
    while (n--) put(b, &(uint8_t){n < 8 ? (uint8_t)(v >> n * 8) : 0}, 1);
}

static void put_hash(bytes *b, const void *p, size_t n) {
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(p, (CC_LONG)n, hash);
    put(b, hash, sizeof hash);
}

/* Puts the parts of the payload in their places: as many into `page` as fill it best, the others into `rest`, which will be `distance` after it. */
static void place_payload(const bytes *payload, uint32_t distance, bytes *page, size_t room, bytes *rest) {
    enum { MOST = SECTIONS + MAX_BLOCKS, OVERREAD = 4 }; /* the decoders read that much after the end of a part */
    bytes head = {0}, first = {0};
    put(&head, payload->p, payload->n);
    struct pack *h = (void *)head.p;
    size_t head_size = sizeof *h + sizeof h->blocks[0] * h->nblocks, most = 0;
    struct packed *parts[MOST];
    int n = 0, here[MOST] = {0};
    for (int i = 0; i < SECTIONS; i++) parts[n++] = &h->sections[i];
    for (uint32_t i = 0; i < h->nblocks; i++) parts[n++] = &h->blocks[i].packed;
    if (room < head_size + OVERREAD) die("no room for the table of the blocks after the launcher");
    room -= head_size + OVERREAD;

    /* taken[s] says which part comes last, counted from 1, where parts of s bytes in all are chosen. Going down, each part counts once. */
    uint8_t *taken = need(room + 1);
    for (int i = 0; i < n; i++) for (size_t s = room; s >= parts[i]->size; s--) if (!taken[s] && (s == parts[i]->size || taken[s - parts[i]->size])) taken[s] = (uint8_t)(i + 1);
    for (size_t s = 1; s <= room; s++) if (taken[s]) most = s;
    for (size_t s = most; s; s -= parts[taken[s] - 1]->size) here[taken[s] - 1] = 1;
    free(taken);
    for (int i = 0; i < n; i++) {
        bytes *to = here[i] ? &first : rest;
        uint32_t at = (uint32_t)to->n;
        put(to, payload->p + parts[i]->src, parts[i]->size);
        parts[i]->src = at + (here[i] ? (uint32_t)head_size : distance);
    }
    h->rest = distance;
    h->rest_end = distance + (uint32_t)rest->n;
    put(page, head.p, head_size);
    put(page, first.p, first.n);
}

/* Drops the writable data, which is all zeros, and the symbols, and puts the payload in. */
static bytes fill_launcher(bytes in, const bytes *payload) {
    struct mach_header_64 h = *(const struct mach_header_64 *)in.p;
    uint32_t text = 0, linkedit = 0, first_section = 0, count = h.ncmds;
    uint64_t linkedit_address = 0;
    struct section_64 place = {0};
    bytes out = {0}, page = {0}, rest = {0};
    if (h.magic != MH_MAGIC_64) die("the launcher is not a 64-bit Mach-O");
    const uint8_t *at = in.p + sizeof h;
    for (uint32_t i = 0; i < count; i++, at += ((const struct load_command *)at)->cmdsize) {
        const struct segment_command_64 *s = (const void *)at;
        if (s->cmd != LC_SEGMENT_64) continue;
        if (is_named(s->segname, "__LINKEDIT")) {
            linkedit = (uint32_t)s->fileoff;
            linkedit_address = s->vmaddr;
        } else if (is_named(s->segname, "__TEXT")) {
            text = (uint32_t)s->filesize;
            first_section = ((const struct section_64 *)(s + 1))->offset;
            place = ((const struct section_64 *)(s + 1))[s->nsects - 1];
        }
    }
    if (!text || !linkedit) die("the launcher lacks a segment");
    if (!is_named(place.sectname, "__payload")) die("the launcher does not end with the place for the payload");
    for (uint32_t i = place.offset; i < linkedit; i++) if (in.p[i]) die("the launcher has data that is not zero");
    place_payload(payload, (uint32_t)(linkedit_address - place.addr), &page, text - place.offset, &rest);
    put(&rest, "\0\0\0\0\0\0\0", -rest.n & 7);

    put(&out, &h, sizeof h);
    at = in.p + sizeof h;
    for (h.ncmds = 0; count--; h.ncmds++) {
        struct load_command c = *(const struct load_command *)at;
        if (c.cmd == LC_SEGMENT_64) {
            struct segment_command_64 s = *(const struct segment_command_64 *)at;
            size_t sections = out.n + sizeof s;
            if (is_named(s.segname, "__LINKEDIT")) s.fileoff = text;
            else if (!is_named(s.segname, "__TEXT")) s.fileoff = s.filesize = 0;
            put(&out, &s, sizeof s);
            put(&out, at + sizeof s, c.cmdsize - sizeof s);
            if (is_named(s.segname, "__TEXT")) ((struct section_64 *)(out.p + sections))[s.nsects - 1].size = page.n;
        } else if (c.cmd == LC_DYLD_INFO_ONLY) {
            uint32_t info[sizeof(struct dyld_info_command) / 4], start = text + (uint32_t)rest.n, end = start;
            memcpy(info, at, sizeof info);
            for (int k = 2; k < 12; k += 2) if (info[k]) { /* pairs of an offset and a size */
                info[k] += start - linkedit;
                if (info[k] + info[k + 1] > end) end = info[k] + info[k + 1];
            }
            put(&rest, in.p + linkedit, end - start);
            put(&out, info, sizeof info);
        } else if (c.cmd == LC_SYMTAB || c.cmd == LC_DYSYMTAB || c.cmd == LC_DATA_IN_CODE) {
            h.ncmds--;
        } else if (c.cmd == LC_LOAD_DYLINKER || c.cmd == LC_UUID || c.cmd == LC_BUILD_VERSION || c.cmd == LC_MAIN || c.cmd == LC_LOAD_DYLIB) {
            put(&out, at, c.cmdsize);
        } else {
            die("a load command that the packer does not know");
        }
        at += c.cmdsize;
    }
    h.sizeofcmds = (uint32_t)(out.n - sizeof h);
    if (out.n + sizeof(struct linkedit_data_command) > first_section) die("no room for the load commands");
    memcpy(out.p, &h, sizeof h);
    memset(in.p, 0, first_section);
    memcpy(in.p, out.p, out.n);
    memcpy(in.p + place.offset, page.p, page.n);
    out.n = 0;
    put(&out, in.p, text);
    put(&out, rest.p, rest.n);
    put(&out, "\0\0\0\0\0\0\0", -out.n & 7);
    return out;
}

/* Adds an ad-hoc signature: a directory with the hashes of all pages, empty requirements and no certificate. */
static void sign(bytes *b) {
    static const char name[] = "typ0";
    uint32_t limit = (uint32_t)b->n, pages = (limit + PAGE - 1) / PAGE, hashes = ((88 + sizeof name + 7) & ~7u) + 2 * 32, size = hashes + pages * 32;
    uint32_t all = 36 + size + 12 + 8;
    struct mach_header_64 *h = (void *)b->p;
    struct segment_command_64 *text = NULL;
    struct linkedit_data_command command = {LC_CODE_SIGNATURE, sizeof command, limit, all};
    uint8_t *at = b->p + sizeof *h;
    for (uint32_t i = 0; i < h->ncmds; i++, at += ((struct load_command *)at)->cmdsize) {
        struct segment_command_64 *s = (void *)at;
        if (s->cmd == LC_SEGMENT_64 && is_named(s->segname, "__TEXT")) text = s;
        if (s->cmd != LC_SEGMENT_64 || !is_named(s->segname, "__LINKEDIT")) continue;
        s->filesize = limit + all - s->fileoff;
        s->vmsize = (s->filesize + PAGE - 1) & ~(PAGE - 1ull);
    }
    memcpy(at, &command, sizeof command);
    h->ncmds++;
    h->sizeofcmds += sizeof command;

    bytes d = {0}, s = {0};
    static const uint8_t requirements[] = {0xfa, 0xde, 0x0c, 0x01, 0, 0, 0, 12, 0, 0, 0, 0}, none[32];
    put_network(&d, 0xfade0c02, 4); /* the directory */
    put_network(&d, size, 4);
    put_network(&d, 0x20400, 4); /* version */
    put_network(&d, 2, 4);       /* ad-hoc */
    put_network(&d, hashes, 4);
    put_network(&d, 88, 4); /* where the name is */
    put_network(&d, 2, 4);  /* hashes before the pages: of the requirements and, none, of an Info.plist */
    put_network(&d, pages, 4);
    put_network(&d, limit, 4);
    put_network(&d, 32 << 24 | 2 << 16 | 14, 4); /* SHA-256, over pages of 1 << 14 */
    put_network(&d, 0, 24);
    put_network(&d, 0, 8);
    put_network(&d, text->filesize, 8);
    put_network(&d, 1, 8); /* the main program */
    put(&d, name, sizeof name);
    put_network(&d, 0, (int)(hashes - 64 - d.n));
    put_hash(&d, requirements, sizeof requirements);
    put(&d, none, sizeof none);
    for (uint32_t i = 0; i < limit; i += PAGE) put_hash(&d, b->p + i, limit - i < PAGE ? limit - i : PAGE);

    put_network(&s, 0xfade0cc0, 4); /* three parts: their kinds and places */
    put_network(&s, all, 4);
    put_network(&s, 3, 4);
    put_network(&s, 0, 4);
    put_network(&s, 36, 4);
    put_network(&s, 2, 4);
    put_network(&s, 36 + size, 4);
    put_network(&s, 0x10000, 4);
    put_network(&s, 36 + size + 12, 4);
    put(&s, d.p, d.n);
    put(&s, requirements, sizeof requirements);
    put_network(&s, 0xfade0b01, 4);
    put_network(&s, 8, 4);
    put(b, s.p, s.n);
}

static void finish_macos(const char *path, const char *payload) {
    bytes parts = read_file(payload), b = fill_launcher(read_file(path), &parts);
    sign(&b);
    write_file(path, &b);
}
#endif

/* ---- Linux ---- */
enum { ELF_X86_64 = 62, ELF_ARM64 = 183, ELF_LOAD = 1, ELF_CAN_RUN = 1, ELF_CAN_WRITE = 2 };
typedef struct { uint8_t name[16]; uint16_t type, machine; uint32_t version; uint64_t entry, segments, sections; uint32_t flags; uint16_t size, segment_size, segment_count, section_size, section_count, names; } elf_header;
typedef struct { uint32_t type, flags; uint64_t offset, address, physical, size, memory, align; } elf_segment;

/* Nobody reads the sections of a program that runs. */
static bytes read_elf(const char *path) {
    bytes b = read_file(path);
    elf_header *h = (void *)b.p;
    if (b.n < sizeof *h || memcmp(h->name, "\177ELF\2\1", 6) || h->segment_size != sizeof(elf_segment)) die("not a 64-bit ELF program");
    const elf_segment *s = (const void *)(b.p + h->segments);
    size_t end = h->segments + h->segment_count * sizeof *s;
    for (int i = 0; i < h->segment_count; i++) if (s[i].type == ELF_LOAD && s[i].offset + s[i].size > end) end = s[i].offset + s[i].size;
    if (end > b.n) die("the program is cut off");
    h->sections = 0;
    h->section_count = h->names = 0;
    b.n = end;
    return b;
}

typedef struct { struct linux_block of[LINUX_BLOCKS]; block b[LINUX_BLOCKS]; int n; } linux_blocks;

static void add_linux_block(linux_blocks *l, const void *p, uint32_t at, uint32_t raw, uint32_t words) {
    if (l->n == LINUX_BLOCKS) die("too many blocks");
    if (words > BLOCK_WORDS) die("a block of code is too large");
    l->of[l->n] = (struct linux_block){.at = at, .raw = raw, .words = words};
    l->b[l->n++] = (block){.bytes = p, .size = (int)(words ? words * 4 : raw), .unit = words ? 4 : 1};
}

static void add_bytes(linux_blocks *l, const uint8_t *file, uint32_t from, uint32_t to) {
    uint32_t parts = (to - from + BLOCK_BYTES - 1) / BLOCK_BYTES;
    for (uint32_t i = 0; i < parts; i++) {
        uint32_t a = from + (to - from) / parts * i, b = i + 1 < parts ? from + (to - from) / parts * (i + 1) : to;
        add_linux_block(l, file + a, a, b - a, 0);
    }
}

static void pack_linux(const char *in, const char *out) {
    bytes file = read_elf(in), sections[SECTIONS], payload = {0};
    const elf_header *e = (const void *)file.p;
    const elf_segment *s = (const void *)(file.p + e->segments), *code = NULL, *data = NULL;
    for (int i = 0; i < e->segment_count; i++) if (s[i].type == ELF_LOAD) {
        if (s[i].flags & ELF_CAN_RUN) code = &s[i];
        if (s[i].flags & ELF_CAN_WRITE) data = &s[i];
    }
    if (!code || !data) die("the program lacks a segment");
    static linux_blocks l;
    struct linux_pack h = {.size = (uint32_t)file.n, .code = (uint32_t)code->address, .globals = (uint32_t)(data->address - code->address), .address = (uint32_t)(code->address - code->offset)};
    uint32_t from = (uint32_t)code->offset, to = from + (uint32_t)code->size;
    if (e->machine == ELF_X86_64) {
        static x86_table t;
        uint32_t *words = need(sizeof(uint32_t) * (size_t)(to - from + 16));
        int *starts = need(sizeof(int) * (size_t)(to - from + 16)), n = 0;
        t.layout = (struct x86_layout){h.code, h.globals};
        put_words(&t, file.p + from, (int)(to - from), h.code, words, starts);
        t.n = keep_common(&t);
        n = put_words(&t, file.p + from, (int)(to - from), h.code, words, starts);
        starts[n] = (int)(to - from);
        add_linux_block(&l, t.op, 0, (uint32_t)t.n * (uint32_t)sizeof *t.op, 0);
        add_bytes(&l, file.p, 0, from);
        for (int a = 0, b, i = 1; a < n; a = b, i++) {
            for (b = (int)((int64_t)n * i / (X86_64_THREADS * CODE_BLOCKS)); b < n && starts[b] == starts[b - 1]; b--) {}
            uint32_t at = from + (uint32_t)starts[a], raw = (uint32_t)(starts[b] - starts[a]);
            uint8_t *back = need(raw + 16);
            if (x86_assemble(t.op, &t.layout, words + a, (uint32_t)(b - a), back, raw, at + h.address) != back + raw || memcmp(back, file.p + at, raw)) die("a block does not assemble back");
            free(back);
            add_linux_block(&l, words + a, at, raw, (uint32_t)(b - a));
        }
    } else if (e->machine == ELF_ARM64) {
        to &= ~3u;
        add_bytes(&l, file.p, 0, from);
        filter_arm64(file.p, from, to);
        for (uint32_t a = from, b, i = 1; a < to; a = b, i++) {
            b = from + (uint32_t)((uint64_t)(to - from) / 4 * i / (ARM64_THREADS * CODE_BLOCKS)) * 4;
            add_linux_block(&l, file.p + a, a, b - a, (b - a) / 4);
        }
    } else {
        die("unknown processor");
    }
    add_bytes(&l, file.p, to, h.size);

    compress(l.b, l.n, sections);
    uint32_t src = (uint32_t)(sizeof h + sizeof(struct linux_block) * (size_t)(l.n + 1));
    h.nblocks = (uint32_t)l.n;
    for (int i = 0; i < SECTIONS; i++) h.sections[i] = src, src += (uint32_t)sections[i].n;
    for (int i = 0; i < l.n; i++) l.of[i].src = src, src += (uint32_t)l.b[i].packed_size;
    put(&payload, &h, sizeof h);
    put(&payload, l.of, sizeof(struct linux_block) * (size_t)l.n);
    put(&payload, &(struct linux_block){.src = src}, sizeof(struct linux_block));
    for (int i = 0; i < SECTIONS; i++) put(&payload, sections[i].p, sections[i].n);
    for (int i = 0; i < l.n; i++) put(&payload, l.b[i].packed, l.b[i].packed_size);
    put(&payload, "\0\0\0", 4);
    write_file(out, &payload);
    fprintf(stderr, "%u bytes in %d blocks, and a model of %u, from %u\n", src, l.n, l.of[0].src - h.sections[0], h.size);
}

int main(int argc, char **argv) {
#ifdef __APPLE__
    if (argc == 5 && !strcmp(argv[1], "macos")) return pack_macos(argv[2], argv[3], argv[4]), 0;
    if (argc == 4 && !strcmp(argv[1], "macos-finish")) return finish_macos(argv[2], argv[3]), 0;
#endif
    if (argc == 4 && !strcmp(argv[1], "linux")) return pack_linux(argv[2], argv[3]), 0;
    if (argc == 3 && !strcmp(argv[1], "linux-finish")) return write_file(argv[2], &(bytes[]){read_elf(argv[2])}[0]), 0;
    die("wrong arguments");
}
