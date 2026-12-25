// Small stand-ins for the parts of Blood's std that typ0 uses. The originals are tuned for servers with many threads: vector code for
// every size, per-thread slabs, sanitizers, a profiler. One thread and short texts need none of it, and the difference is 80 KB.
// tools/shrink2.c links each function here over the original of the same name, so nothing in src/ knows about this file.
// A Blood function that returns more than one word gets a pointer to the result first; a trailing blame site is left out.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint64_t u64;
typedef struct { u8 *at; u64 len, cap; } Buf;  // a str or a Vec; a str of up to 23 bytes lives inside the struct itself
typedef struct { u8 *at; u64 cap; } Block;

#define STD(result, id, name, ...) result id(__VA_ARGS__) __asm__("blood$std." name); result id(__VA_ARGS__)
// What the replaced functions looked like when this file was written; tools/shrink2.c stops the build when one of them has changed.
const char digest[] __asm__("blood$digest") = "dc9c550e279dfe33";

#define LENT __attribute__((noescape))  // a pointer the function does not keep
#define TRAP() __builtin_trap()

// ---- blocks: free lists over malloc

enum { GUARD = 8, CLASSES = 15, CARVED = 2, KEEP = 32 };  // a zero word follows every block's items
static const uint16_t sizes[CLASSES] = {32, 64, 72, 104, 136, 200, 264, 392, 520, 776, 1032, 1544, 2056, 3080, 4104};
static struct { u64 *head; u64 kept; } lists[CLASSES];
static const u64 FREED = 0xF5EEDB10CF5EEDB1;  // in the second word of a block that waits in a list

static u64 *next_of(u64 *block) { return (u64 *)(*block ^ (u64)block >> 12); }

static unsigned class_of(u64 bytes) {
    unsigned k = 0;
    while (k < CLASSES && sizes[k] < bytes) k++;
    return k;
}

static u64 *carve(u64 bytes) {
    static u8 *at, *end;
    if ((u64)(end - at) < bytes) {
        at = malloc(16384);
        if (!at) return 0;
        end = at + 16384;
    }
    u64 *block = (u64 *)at;
    at += bytes;
    return block;
}

// malloc on macOS keeps the pages of what is freed, so a text that grew leaves all its earlier sizes behind, and a few big diffs left hundreds of
// megabytes. There a large block comes from the system and goes back to it.
static bool is_mapped(u64 bytes) {
#ifdef __APPLE__
    return bytes >= 16384;
#else
    (void)bytes;
    return false;
#endif
}

static u64 *map(u64 bytes) {
    void *block = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return block == MAP_FAILED ? 0 : block;
}

// A block for `count` items; `*count` becomes what fits.
static u8 *take(u64 *count, u64 item) {
    u64 bytes;
    if (__builtin_mul_overflow(*count, item, &bytes) || bytes >> 48) TRAP();
    bytes += GUARD;
    unsigned k = class_of(bytes);
    u64 *block;
    if (k == CLASSES) {
        block = is_mapped(bytes) ? map(bytes) : malloc(bytes);
    } else {
        bytes = sizes[k];
        if (item) *count = (bytes - GUARD) / item;
        block = lists[k].head;
        if (block) {
            lists[k].head = next_of(block);
            lists[k].kept--;
            block[1] = 0;
        } else {
            block = k < CARVED ? carve(bytes) : malloc(bytes);
        }
    }
    if (!block) TRAP();
    memset((u8 *)block + *count * item, 0, GUARD);
    return (u8 *)block;
}

static void give(void *at, u64 bytes) {
    u64 *block = at;
    if (!block) return;
    unsigned k = class_of(bytes + GUARD);
    if ((u64)block & 7) TRAP();
    if (k < CLASSES && block[1] == FREED) {
        for (u64 *waiting = lists[k].head; waiting; waiting = next_of(waiting)) if (waiting == block) TRAP();
    }
    if (k == CLASSES || (k >= CARVED && lists[k].kept >= KEEP)) {
        if (!is_mapped(bytes + GUARD)) free(block);
        else if (munmap(block, bytes + GUARD)) TRAP();
        return;
    }
    *block = (u64)lists[k].head ^ (u64)block >> 12;
    block[1] = FREED;
    lists[k].head = block;
    lists[k].kept++;
}

// Moves `keep` bytes into a block for `*count` items.
static u8 *resize(u8 *at, u64 had, u64 keep, u64 *count, u64 item) {
    if (at && had && class_of(had + GUARD) == CLASSES && *count < 1ull << 32 && item < 1ull << 16 && class_of(*count * item + GUARD) == CLASSES
        && !is_mapped(had + GUARD) && !is_mapped(*count * item + GUARD)) {
        u8 *grown = realloc(at, *count * item + GUARD);
        if (!grown) TRAP();
        memset(grown + *count * item, 0, GUARD);
        return grown;
    }
    u8 *fresh = take(count, item);
    if (at) memcpy(fresh, at, keep);
    if (had) give(at, had);
    return fresh;
}

static u64 doubled(u64 count) { return count <= 4 ? 4 : count >> 47 ? (TRAP(), 0) : 1ull << (64 - __builtin_clzll(count - 1)); }

STD(void, vec_grow, "rt.buf_grow_val", Block *out, u8 *at, u64 len, u64 cap, u64 item) {
    u64 count = doubled(len + 1);
    out->at = resize(at, cap * item, len * item, &count, item);
    out->cap = count;
}

STD(void, vec_grow_aligned, "rt.buf_grow_val_aligned", Block *out, u8 *at, u64 len, u64 cap, u64 item) { vec_grow(out, at, len, cap, item); }

STD(void, vec_regrow, "rt.buf_regrow_u8_val", Buf *out, u8 *at, u64 len, u64 cap, u64 used_or_item, u64 target, bool bytes) {
    u64 item = bytes ? 1 : used_or_item, keep = bytes ? used_or_item : len * item, count = target ? target : item ? 1 : len;
    u8 *fresh = resize(at, cap * item, keep, &count, item);
    if (bytes) len = target;
    *out = (Buf){fresh, len < count ? len : count, count};
}

STD(void, vec_regrow_aligned, "rt.buf_regrow_u8_val_aligned", Buf *out, u8 *at, u64 len, u64 cap, u64 used_or_item, u64 target, bool bytes) {
    vec_regrow(out, at, len, cap, used_or_item, target, bytes);
}

STD(void, vec_copy, "rt.buf_copy_val_aligned", Buf *out, LENT const u8 *at, u64 room, u64 len, u64 item) {
    u64 count = room ? room : 1;
    u8 *fresh = take(&count, item);
    if (!at && item) len = 0;
    if (len > count) len = count;
    if (at) memcpy(fresh, at, len * item);
    *out = (Buf){fresh, len, count};
}

STD(u64, vec_zeroed, "rt.buf_alloc_zeroed_buf", u64 count, u64 item) {
    u64 fits = count ? count : 1;
    u8 *fresh = take(&fits, item);
    memset(fresh, 0, fits * item);
    return (u64)fresh;
}

STD(void, vec_free, "rt.buf_free_sized", void *at, u64 cap, u64 item) { give(at, cap * item); }

// ---- text

// Blood can keep a short text inside its header. Here no text is made that way, which saves the test at every place that reads one;
// tools/shrink.blood removes those tests and stops the build when something still makes such a text.
enum : u64 { BORROWED = 0xB000000000000000, NONE = 0xC000000000000000 };  // NONE: a str that is not there

static u64 text_room(u64 len) { return len > 4096 ? doubled(len) : len; }

// A new str from two pieces.
static void join(Buf *out, const u8 *a, u64 n, const u8 *b, u64 m) {
    Buf s = {0, n + m, 0};
    if (s.len) {
        s.cap = text_room(s.len);
        s.at = take(&s.cap, 1);
        memcpy(s.at, a, n);
        memcpy(s.at + n, b, m);
    }
    *out = s;
}

typedef struct { const u8 *at; u64 len; } Text;

static Text text_of(const Buf *s) { return (Text){s->at, s->len}; }

STD(void, str_join, "rt.str_join", Buf *out, LENT const Buf *a, LENT const Buf *b) {
    Text x = text_of(a), y = text_of(b);
    join(out, x.at, x.len, y.at, y.len);
}

STD(void, str_copy, "rt.str_copy_bytes", Buf *out, LENT const u8 *at, u64 len) { join(out, at, len, 0, 0); }

STD(void, str_clone, "rt.str_clone_val", Buf *out, u8 *at, u64 len, u64 cap) {
    if ((int64_t)cap <= 0 && cap != BORROWED) *out = (Buf){at, len, cap};
    else join(out, at, len, 0, 0);
}

STD(void, str_free, "rt.str_free_val", void *at, u64 cap) {
    if ((int64_t)cap > 0) give(at, cap);
}

STD(void, str_with_room, "rt.str_with_capacity", Buf *out, u64 cap) {
    *out = (Buf){0, 0, 0};
    if (!cap) return;
    out->cap = text_room(cap);
    out->at = take(&out->cap, 1);
}

static bool at_char(Text s, u64 i) { return i == s.len || (s.at[i] & 0xC0) != 0x80; }

STD(void, str_slice, "rt.str_slice_v2", Buf *out, LENT const Buf *from, u64 start, u64 end, bool borrow) {
    Text s = text_of(from);
    if (start > end || end > s.len || !at_char(s, start) || !at_char(s, end)) TRAP();
    u64 len = end - start;
    if (len && borrow && (!from->cap || s.len > 23)) *out = (Buf){(u8 *)s.at + start, len, from->cap ? BORROWED : 0};
    else join(out, s.at + start, len, 0, 0);
}

STD(void, str_push_slow, "rt.str_push_slow_place", Buf *out, LENT Buf *s, LENT const u8 *more, u64 n) {
    u64 cap = s->cap;
    Text old = text_of(s);
    u8 *at = s->at;
    if (n >> 47) TRAP();
    join(out, old.at, old.len, more, n);
    if ((int64_t)cap > 0) give(at, cap);
}

STD(void, str_push, "rt.str_push_bytes", Buf *out, LENT Buf *s, LENT const u8 *more, u64 n) {
    if ((int64_t)s->cap > 0 && s->len <= s->cap && n <= s->cap - s->len) {
        memmove(s->at + s->len, more, n);
        s->len += n;
        *out = *s;
    } else {
        str_push_slow(out, s, more, n);
    }
}

// ---- nothing to do with one thread and no arenas

STD(void, arena_release, "rt.arena_release", void) {}
STD(void, buf_flush, "rt.buf_flush", void) {}
STD(void, exit_blocking, "rt.exit_blocking", void *token) { (void)token; }
STD(void, enter_blocking, "rt.enter_blocking", Buf *out) { *out = (Buf){0, 0, 0}; }

// ---- searching

STD(u64, find, "bytes.find", LENT const u8 *at, u64 len, u64 from, u64 to, LENT const u8 *what, u64 n) {
    if (from > to || to > len) TRAP();
    const u8 *hit = n ? memmem(at + from, to - from, what, n) : at + from;
    return hit ? (u64)(hit - at) : to;
}

STD(u64, find_byte, "bytes.find_byte", LENT const u8 *at, u64 len, u64 from, u64 to, u8 c) {
    if (from > to || to > len) TRAP();
    const u8 *hit = memchr(at + from, c, to - from);
    return hit ? (u64)(hit - at) : to;
}

STD(u64, find_byte2, "bytes.find_byte2", LENT const u8 *at, u64 len, u64 from, u64 to, u8 a, u8 b) {
    if (from > to || to > len) TRAP();
    while (from < to && at[from] != a && at[from] != b) from++;
    return from;
}

STD(u64, find_non_ascii, "bytes.find_non_ascii", LENT const u8 *at, u64 len, u64 from, u64 to) {
    if (from > to || to > len) TRAP();
    while (from < to && at[from] < 0x80) from++;
    return from;
}

STD(u64, count_byte, "bytes.count_byte", LENT const u8 *at, u64 len, u8 c) {
    u64 n = 0;
    while (len--) n += *at++ == c;
    return n;
}

typedef struct { u64 some, at; } Found;

STD(void, rfind_byte, "bytes.rfind_byte", Found *out, LENT const u8 *at, u64 len, u8 c) {
    while (len && at[len - 1] != c) len--;
    *out = len ? (Found){1, len - 1} : (Found){0, 0};
}

STD(u64, common_prefix, "bytes.common_prefix_len", LENT const u8 *a, u64 n, LENT const u8 *b, u64 m) {
    u64 i = 0;
    while (i < n && i < m && a[i] == b[i]) i++;
    return i;
}

// Only compared with its own kind in one run, so any good mix will do.
STD(u64, hash, "hash.wyhash", LENT const u8 *at, u64 len, u64 seed) {
    u64 h = seed ^ len;
    for (; len; len--) h = (h ^ *at++) * 0x100000001B3, h ^= h >> 29;
    return h * 0x9E3779B97F4A7C15;
}

STD(void, rfind, "text.rfind", Found *out, LENT const Buf *s, LENT const Buf *what) {
    Text t = text_of(s), last = text_of(what);
    *out = (Found){1, 0};
    if (last.len > t.len) return;
    for (u64 at = t.len - last.len + 1; at--;) {
        if (last.len && (t.at[at] != *last.at || memcmp(t.at + at, last.at, last.len))) continue;
        *out = (Found){0, at};
        return;
    }
}

STD(bool, matches_at, "text.matches_at", LENT const Buf *s, u64 at, LENT const Buf *what) {
    Text x = text_of(s), y = text_of(what);
    return at <= x.len && y.len <= x.len - at && !memcmp(x.at + at, y.at, y.len);
}

static bool same(Text a, Text b) { return a.len == b.len && !memcmp(a.at, b.at, a.len); }

STD(bool, str_same, "Eq_for_str", LENT const Buf *a, LENT const Buf *b) { return same(text_of(a), text_of(b)); }

STD(bool, bytes_same, "bytes.eq", LENT const u8 *a, u64 n, LENT const u8 *b, u64 m) { return same((Text){a, n}, (Text){b, m}); }
STD(bool, items_same, "slice_eq_nonempty_acb5a573", LENT const u8 *a, u64 n, LENT const u8 *b, u64 m) { return same((Text){a, n}, (Text){b, m}); }

static u8 lower(u8 c) { return c >= 'A' && c <= 'Z' ? c | 32 : c; }

STD(bool, letters_same, "bytes.eq_ignore_ascii_case", LENT const u8 *at, u64 len, u64 from, u64 to, LENT const Buf *what) {
    Text t = text_of(what);
    if (from > to || to > len) TRAP();
    if (to - from != t.len) return false;
    for (u64 i = 0; i < t.len; i++) if (lower(at[from + i]) != lower(t.at[i])) return false;
    return true;
}

static int order(Text a, Text b) {
    int c = memcmp(a.at, b.at, a.len < b.len ? a.len : b.len);
    return c ? c : (a.len > b.len) - (a.len < b.len);
}

STD(u8, str_order, "text.cmp", LENT const Buf *a, LENT const Buf *b) {
    int c = order(text_of(a), text_of(b));
    return c < 0 ? 0 : c ? 2 : 1;
}

// ---- building

typedef struct { u8 *at; u64 len, cap, used; } Bytes;  // `len` is the room, `used` the filled part

static u8 *grow(Bytes *b, u64 more) {
    u64 want = b->used + more, room = b->len ? b->len : 32;
    if (want > b->len) {
        if (want < more || want >> 47) TRAP();
        while (room <= want) room *= 2;
        b->at = resize(b->at, b->cap, b->used, &room, 1);
        b->len = b->cap = room;
    }
    u8 *end = b->at + b->used;
    b->used = want;
    return end;
}

static void add(Bytes *b, const void *at, u64 n) {
    if (n) memcpy(grow(b, n), at, n);
}

STD(void, bytes_push, "bytes.Bytes.push_bytes", LENT Bytes *b, LENT const u8 *at, u64 n) { add(b, at, n); }
STD(void, bytes_push_str, "bytes.Bytes.push_str", LENT Bytes *b, LENT const Buf *s) { Text t = text_of(s); add(b, t.at, t.len); }
STD(void, bytes_push_byte, "bytes.Bytes.push_byte", LENT Bytes *b, u8 c) { *grow(b, 1) = c; }

STD(void, bytes_push_range, "bytes.Bytes.push_str_range", LENT Bytes *b, LENT const Buf *s, u64 from, u64 n) {
    Text t = text_of(s);
    if (!n) return;
    if (from > t.len || n > t.len - from) TRAP();
    add(b, t.at + from, n);
}

static Text digits(char buf[21], u64 n, bool minus) {
    char *at = buf + 21;
    do *--at = '0' + n % 10;
    while (n /= 10);
    if (minus) *--at = '-';
    return (Text){(u8 *)at, (u64)(buf + 21 - at)};
}

static void str_add(Buf *s, Text t) {
    Buf out;
    str_push(&out, s, t.at, t.len);
    *s = out;
}

STD(void, str_number, "text.parse_u64", Found *out, LENT const Buf *s) {
    Text t = text_of(s);
    u64 n = 0, i = t.len && *t.at == '+';
    bool some = i < t.len;
    for (; i < t.len; i++) {
        unsigned d = t.at[i] - '0';
        if (d > 9) break;
        if (__builtin_mul_overflow(n, 10, &n) || __builtin_add_overflow(n, d, &n)) {
            *out = (Found){1, 0};
            return;
        }
    }
    *out = some && i == t.len ? (Found){0, n} : (Found){2, i};
}

#define MAGNITUDE(n) ((n) < 0 ? -(u64)(n) : (u64)(n))
STD(void, bytes_push_u64, "bytes.Bytes.push_u64", LENT Bytes *b, u64 n) { char buf[21]; Text t = digits(buf, n, false); add(b, t.at, t.len); }
STD(void, bytes_push_i64, "bytes.Bytes.push_i64", LENT Bytes *b, int64_t n) { char buf[21]; Text t = digits(buf, MAGNITUDE(n), n < 0); add(b, t.at, t.len); }
STD(void, str_push_u64, "text.push_u64", LENT Buf *s, u64 n) { char buf[21]; str_add(s, digits(buf, n, false)); }
STD(void, str_push_i64, "text.push_i64", LENT Buf *s, int64_t n) { char buf[21]; str_add(s, digits(buf, MAGNITUDE(n), n < 0)); }

// Hands the block over instead of copying it, unless the text fits in the str itself.
static void into_str(Buf *out, Bytes *b) {
    if (b->used > 23 && (int64_t)b->cap > 0) {
        *out = (Buf){b->at, b->used, b->cap};
    } else {
        join(out, b->at, b->used, 0, 0);
        if ((int64_t)b->cap > 0) give(b->at, b->cap);
    }
}

STD(void, str_list_join, "text.join", Buf *out, LENT const Buf *list, LENT const Buf *by) {
    Text sep = text_of(by);
    Bytes b = {0, 0, 0, 0};
    for (u64 i = 0; i < list->len; i++) {
        Text t = text_of((const Buf *)list->at + i);
        if (i) add(&b, sep.at, sep.len);
        add(&b, t.at, t.len);
    }
    into_str(out, &b);
}

STD(void, str_lower, "text.ascii_lower_str", Buf *out, LENT const Buf *s) {
    Text t = text_of(s);
    Bytes b = {0, 0, 0, 0};
    add(&b, t.at, t.len);
    for (u64 i = 0; i < t.len; i++) b.at[i] = lower(b.at[i]);
    into_str(out, &b);
}

STD(void, str_repeat, "text.repeat", Buf *out, LENT const Buf *s, u64 times) {
    Text t = text_of(s);
    Bytes b = {0, 0, 0, 0};
    u64 len;
    if (__builtin_mul_overflow(t.len, times, &len)) TRAP();
    if (len) grow(&b, len), b.used = 0;
    while (b.used < len) add(&b, t.at, t.len);
    into_str(out, &b);
}

STD(void, str_replace, "text.replace", Buf *out, LENT const Buf *s, LENT const Buf *from, LENT const Buf *to) {
    Text t = text_of(s), old = text_of(from), new = text_of(to);
    Bytes b = {0, 0, 0, 0};
    const u8 *hit;
    if (!old.len || !memmem(t.at, t.len, old.at, old.len)) {
        str_clone(out, s->at, s->len, s->cap);
        return;
    }
    while ((hit = memmem(t.at, t.len, old.at, old.len))) {
        u64 n = hit - t.at;
        add(&b, t.at, n);
        add(&b, new.at, new.len);
        t.at += n + old.len;
        t.len -= n + old.len;
    }
    add(&b, t.at, t.len);
    into_str(out, &b);
}

static void push_part(Buf *list, const u8 *at, u64 len) {
    if (list->len == list->cap) {
        Block grown;
        vec_grow(&grown, list->at, list->len, list->cap, sizeof(Buf));
        list->at = grown.at;
        list->cap = grown.cap;
    }
    join((Buf *)list->at + list->len++, at, len, 0, 0);
}

STD(void, str_split, "text.split", Buf *out, LENT const Buf *s, LENT const Buf *by) {
    Text t = text_of(s), sep = text_of(by);
    const u8 *hit;
    *out = (Buf){0, 0, 0};
    while (sep.len && (hit = memmem(t.at, t.len, sep.at, sep.len))) {
        push_part(out, t.at, hit - t.at);
        t.len -= hit + sep.len - t.at;
        t.at = hit + sep.len;
    }
    push_part(out, t.at, t.len);
}

STD(void, str_lines, "text.lines", Buf *out, LENT const Buf *s) {
    Text t = text_of(s);
    *out = (Buf){0, 0, 0};
    while (t.len) {
        const u8 *hit = memchr(t.at, '\n', t.len);
        u64 n = hit ? (u64)(hit - t.at) : t.len, next = hit ? n + 1 : n;
        push_part(out, t.at, n && t.at[n - 1] == '\r' ? n - 1 : n);
        t.at += next;
        t.len -= next;
    }
}

// ---- UTF-8

// The length of the character at `at`, or minus the length of the broken piece (Unicode 3.9, table 3-7).
static int64_t char_len(const u8 *at, u64 n) {
    u8 c = *at;
    if (c < 0x80) return 1;
    unsigned need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
    if (c < 0xC2 || c > 0xF4) return -1;
    u8 low = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80, high = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
    for (unsigned i = 1; i < need; i++) {
        if (i >= n || at[i] < low || at[i] > high) return -(int64_t)i;
        low = 0x80;
        high = 0xBF;
    }
    return need;
}

// The length of the valid text at the start.
static u64 valid(const u8 *at, u64 n) {
    u64 i = 0;
    while (i < n) {
        u64 word;
        if (n - i >= 8 && (memcpy(&word, at + i, 8), !(word & 0x8080808080808080))) {
            i += 8;
            continue;
        }
        int64_t k = char_len(at + i, n - i);
        if (k < 0) break;
        i += k;
    }
    return i;
}

STD(void, check_utf8, "bytes.validate_utf8", Found *out, LENT const u8 *at, u64 n) {
    u64 ok = valid(at, n);
    *out = (Found){ok < n, ok < n ? ok : 0};
}

typedef struct { u64 len; unsigned c; } Char;

static Char char_at(const u8 *at, u64 n) {
    int64_t k = char_len(at, n);
    if (k == 1) return (Char){1, *at};
    if (k < 0) return (Char){-k, 0xFFFD};
    unsigned c = *at & (0x7F >> k);
    for (int i = 1; i < k; i++) c = c << 6 | (at[i] & 63);
    return (Char){k, c};
}

STD(void, str_char_at, "text.decode_char", Char *out, LENT const Buf *s, u64 i) {
    Text t = text_of(s);
    if (i >= t.len || !at_char(t, i)) TRAP();
    *out = char_at(t.at + i, t.len - i);
}

STD(void, str_char_before, "text.decode_char_bounded", Char *out, LENT const Buf *s, u64 i, u64 end) {
    Text t = text_of(s);
    if (end > t.len) end = t.len;
    *out = i < end ? char_at(t.at + i, end - i) : (Char){0, 0xFFFD};
}

// How much of the first `n` bytes does not end inside a character.
STD(u64, whole_chars, "bytes.utf8_safe_prefix_len", LENT const u8 *at, u64 len, u64 n) {
    if (n > len) n = len;
    for (u64 back = 1; back <= 3 && back <= n; back++) {
        u8 c = at[n - back];
        if (c >= 0xC2 && c <= 0xF4 && char_len(at + n - back, back) == -(int64_t)back) return n - back;
        if ((c & 0xC0) != 0x80) break;
    }
    return n;
}

static void add_lossy(Bytes *b, const u8 *at, u64 n) {
    while (n) {
        u64 ok = valid(at, n);
        add(b, at, ok);
        if (ok == n) return;
        add(b, "\xEF\xBF\xBD", 3);
        ok -= char_len(at + ok, n - ok);
        at += ok;
        n -= ok;
    }
}

STD(void, str_lossy, "text.from_utf8_lossy", Buf *out, LENT const u8 *at, u64 n) {
    if (valid(at, n) == n) {
        join(out, at, n, 0, 0);
        return;
    }
    Bytes b = {0, 0, 0, 0};
    add_lossy(&b, at, n);
    into_str(out, &b);
}

STD(void, bytes_lossy, "bytes.Bytes.into_str_lossy", Buf *out, LENT Bytes *b) {
    if (valid(b->at, b->used) == b->used) {
        into_str(out, b);
        return;
    }
    str_lossy(out, b->at, b->used);
    if ((int64_t)b->cap > 0) give(b->at, b->cap);
}

static u64 encode(u8 *out, unsigned c) {
    u64 n = 0;
    if (c < 0x80) out[n++] = c;
    else if (c < 0x800) out[n++] = 0xC0 | c >> 6;
    else if (c < 0x10000) out[n++] = 0xE0 | c >> 12, out[n++] = 0x80 | (c >> 6 & 63);
    else out[n++] = 0xF0 | c >> 18, out[n++] = 0x80 | (c >> 12 & 63), out[n++] = 0x80 | (c >> 6 & 63);
    if (c >= 0x80) out[n++] = 0x80 | (c & 63);
    return n;
}

// Blood's own puts the character into the header of the text.
STD(void, str_char, "rt.str_char", Buf *out, unsigned c) {
    u8 utf8[4];
    if (c > 0x10FFFF || c >> 11 == 0x1B) c = 0xFFFD;
    join(out, utf8, encode(utf8, c), 0, 0);
}

// ---- paths: the text only, no links

typedef struct { const u8 *at; u64 n; } Walk;

static Text part(Walk *w) {
    while (w->n && *w->at == '/') w->at++, w->n--;
    const u8 *start = w->at;
    while (w->n && *w->at != '/') w->at++, w->n--;
    return (Text){start, (u64)(w->at - start)};
}

static bool is_up(Text t) { return t.len == 2 && t.at[0] == '.' && t.at[1] == '.'; }

static Bytes clean(Text path) {
    Bytes b = {0, 0, 0, 0};
    u64 fixed = path.len && *path.at == '/';  // what ".." cannot take away
    Walk w = {path.at, path.len};
    Text t;
    add(&b, "/", fixed);
    while ((t = part(&w)).len) {
        if (t.len == 1 && *t.at == '.') continue;
        if (is_up(t)) {
            if (b.used > fixed) {
                while (b.used > fixed && b.at[b.used - 1] != '/') b.used--;
                if (b.used > fixed) b.used--;
                continue;
            }
            if (fixed == 1 && *path.at == '/') continue;
        }
        if (b.used && b.at[b.used - 1] != '/') add(&b, "/", 1);
        add(&b, t.at, t.len);
        if (is_up(t)) fixed = b.used;
    }
    if (!b.used) add(&b, ".", 1);
    return b;
}

STD(void, path_normalize, "path.normalize", Buf *out, LENT const Buf *path) {
    Bytes b = clean(text_of(path));
    into_str(out, &b);
}

STD(void, path_relative, "path.relative", Buf *out, LENT const Buf *base, LENT const Buf *path) {
    Bytes from = clean(text_of(base)), to = clean(text_of(path)), b = {0, 0, 0, 0};
    if ((*from.at == '/') != (*to.at == '/')) {
        into_str(out, &to);
    } else {
        Walk x = {from.at, from.used}, y = {to.at, to.used};
        Text p, q;
        do p = part(&x), q = part(&y);
        while (p.len && same(p, q));
        for (; p.len; p = part(&x)) if (*p.at != '.' || p.len > 1) add(&b, b.used ? "/.." : "..", b.used ? 3 : 2);
        for (; q.len; q = part(&y)) {
            if (*q.at == '.' && q.len == 1) continue;
            if (b.used) add(&b, "/", 1);
            add(&b, q.at, q.len);
        }
        if (!b.used) add(&b, ".", 1);
        into_str(out, &b);
        give(to.at, to.cap);
    }
    give(from.at, from.cap);
}

STD(void, path_join, "path.join", Buf *out, LENT const Buf *base, LENT const Buf *child) {
    Text a = text_of(base), b = text_of(child);
    if (!a.len || (b.len && *b.at == '/')) {
        join(out, b.at, b.len, 0, 0);
    } else if (!b.len || a.at[a.len - 1] == '/') {
        join(out, a.at, a.len, b.at, b.len);
    } else {
        join(out, a.at, a.len, (const u8 *)"/", 1);
        str_add(out, b);
    }
}

// The last part of a path without the slashes around it, and what stands before it.
static Text leaf_of(Text path, u64 *before) {
    u64 n = path.len, start;
    while (n && path.at[n - 1] == '/') n--;
    for (start = n; start && path.at[start - 1] != '/';) start--;
    *before = start;
    return (Text){path.at + start, n - start};
}

STD(void, path_leaf, "path.file_name", Buf *out, LENT const Buf *path) {
    u64 before;
    Text leaf = leaf_of(text_of(path), &before);
    if (!leaf.len || is_up(leaf) || (leaf.len == 1 && *leaf.at == '.')) *out = (Buf){0, 0, NONE};
    else join(out, leaf.at, leaf.len, 0, 0);
}

STD(void, path_parent, "path.parent", Buf *out, LENT const Buf *path) {
    u64 before;
    Text t = text_of(path);
    if (!leaf_of(t, &before).len) {
        *out = (Buf){0, 0, NONE};
        return;
    }
    while (before > 1 && t.at[before - 1] == '/') before--;
    join(out, t.at, before, 0, 0);
}

// ---- files. A method of std.sys.SystemFs is known by the start of its hash.

typedef struct { Buf path; u8 kind; int code; } Failure;
typedef struct { u64 size, changed_at, inode, inode_high, device, status_at; uint16_t mode; u8 kind; } Meta;
typedef struct { u8 failed; union { Buf text; u64 number; bool yes; int fd; Meta meta; Failure why; }; } Result;

enum { NOT_FOUND, DENIED, EXISTS, NOT_DIR, IS_DIR, INVALID, OTHER, NOT_EMPTY, TIMED_OUT, BROKEN_PIPE, UNEXPECTED_END, WOULD_BLOCK };
enum { FILE_KIND, DIR_KIND, LINK_KIND, OTHER_KIND };
enum : u64 { FILE_MAX = INT64_MAX, READ_STEP = 65536 };
static const Buf no_text = {0, 0, 0};

static u8 kind_of(int code) {
    static const u8 known[][2] = {{ENOENT, NOT_FOUND}, {EPERM, DENIED}, {EACCES, DENIED}, {EEXIST, EXISTS}, {ENOTDIR, NOT_DIR}, {EISDIR, IS_DIR},
        {ENOTEMPTY, NOT_EMPTY}, {EINVAL, INVALID}, {ETIMEDOUT, TIMED_OUT}, {EPIPE, BROKEN_PIPE}, {EAGAIN, WOULD_BLOCK}};
    for (unsigned i = 0; i < sizeof known / 2; i++) if (known[i][0] == code) return known[i][1];
    return OTHER;
}

static void copy(Buf *out, const Buf *s) { str_clone(out, s->at, s->len, s->cap); }

STD(void, failure_of, "sys.io_of", Failure *out, int code, LENT const Buf *path) {
    Text t = text_of(path);
    join(&out->path, t.at, t.len, 0, 0);
    out->kind = kind_of(code);
    out->code = code;
}

// `code` is an errno; 0 is success, so its caller may pass on what it has.
static bool fail(Result *out, int code, const Buf *path) {
    out->failed = code != 0;
    if (code) failure_of(&out->why, code, path);
    return code;
}

#define RETRY(call) ({ __typeof__(call) got; do got = (call); while (got < 0 && errno == EINTR); got; })
#define CODE(call) (RETRY(call) < 0 ? errno : 0)

// The path as a C string, or 0 with errno set. The two buffers take turns, for calls that need two paths.
static const char *c_path(Text path) {
    static char buffers[2][4096];
    static int turn;
    if (!path.len || memchr(path.at, 0, path.len) || path.len >= sizeof buffers[0]) {
        errno = !path.len ? ENOENT : path.len >= sizeof buffers[0] ? ENAMETOOLONG : EINVAL;
        return 0;
    }
    char *to = buffers[turn ^= 1];
    memcpy(to, path.at, path.len);
    to[path.len] = 0;
    return to;
}

#define ON_PATH(path, call) ({ const char *name = c_path(path); name ? CODE(call) : errno; })

static int open_at(Text path, int flags, int mode) {
    const char *name = c_path(path);
    return name ? RETRY(open(name, flags | O_CLOEXEC, mode)) : -1;
}

static u8 mode_kind(unsigned mode) { return S_ISREG(mode) ? FILE_KIND : S_ISDIR(mode) ? DIR_KIND : S_ISLNK(mode) ? LINK_KIND : OTHER_KIND; }

#ifdef __APPLE__
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#endif

static void meta_of(Result *out, const struct stat *st) {
    out->meta = (Meta){
        .size = st->st_size > 0 ? st->st_size : 0,
        .changed_at = st->st_mtim.tv_sec * 1000000000ull + st->st_mtim.tv_nsec,
        .status_at = st->st_ctim.tv_sec * 1000000000ull + st->st_ctim.tv_nsec,
        .inode = st->st_ino,
        .device = (u64)st->st_dev,
        .mode = st->st_mode,
        .kind = mode_kind(st->st_mode),
    };
}

STD(void, fs_stat, "sys.SystemFs_5eab0f41", Result *out, LENT const Buf *path) {
    struct stat st;
    if (!fail(out, ON_PATH(text_of(path), lstat(name, &st)), path)) meta_of(out, &st);
}

STD(void, fs_stat_fd, "sys.SystemFs_542d2532", Result *out, LENT const int *fd) {
    struct stat st;
    if (!fail(out, CODE(fstat(*fd, &st)), &no_text)) meta_of(out, &st);
}

STD(void, fs_exists, "sys.SystemFs_2bd03496", Result *out, LENT const Buf *path) {
    struct stat st;
    int code = ON_PATH(text_of(path), lstat(name, &st));
    bool none = code == ENOENT || code == ENOTDIR;
    if (!fail(out, none ? 0 : code, path)) out->yes = !none;
}

static const int open_flags[] = {O_RDONLY, O_RDONLY | O_NONBLOCK, O_RDONLY | O_NONBLOCK | O_NOFOLLOW, O_WRONLY, O_WRONLY | O_NOFOLLOW, O_RDWR,
    O_RDWR | O_CREAT, O_RDWR | O_CREAT | O_NOFOLLOW, O_RDONLY | O_CREAT, O_WRONLY | O_CREAT | O_TRUNC, O_WRONLY | O_CREAT | O_APPEND,
    O_WRONLY | O_CREAT | O_EXCL, O_RDWR | O_NOFOLLOW, O_RDWR | O_CREAT | O_EXCL, O_RDWR | O_CREAT | O_TRUNC};

static void open_as(Result *out, Text path, u8 how, int mode) {
    int fd = open_at(path, open_flags[how], mode);
    Buf name = {(u8 *)path.at, path.len, 0};
    if (!fail(out, fd < 0 ? errno : 0, &name)) out->fd = fd;
}

STD(void, fs_open, "sys.SystemFs_d3edc696", Result *out, LENT const Buf *path, u8 how) { open_as(out, text_of(path), how, 0644); }
STD(void, fs_open_mode, "sys.SystemFs_18e07234", Result *out, LENT const Bytes *path, u8 how, int mode) { open_as(out, (Text){path->at, path->used}, how, mode); }

STD(void, fs_close, "sys.SystemFs_c6cfcc3c", Result *out, int fd) { fail(out, close(fd) && errno != EINTR ? errno : 0, &no_text); }

STD(void, fs_lock, "sys.SystemFs_a8acf9e5", Result *out, LENT const int *fd, LENT const u8 *how) {
    static const int flags[] = {LOCK_SH, LOCK_SH | LOCK_NB, LOCK_EX, LOCK_EX | LOCK_NB, 0, 0, 0, 0, LOCK_UN};
    fail(out, CODE(flock(*fd, flags[*how])), &no_text);
}

// Up to `len` bytes from `at`, or from where the file stands when `at` is negative.
static int read_some(int fd, int64_t at, u64 len, Bytes *into, u64 *total) {
    *total = 0;
    while (*total < len) {
        u64 step = len - *total < READ_STEP ? len - *total : READ_STEP, room = into->len - into->used;
        if (room > step && len - *total > step) step = len - *total < room ? len - *total : room;
        u8 *to = grow(into, step);
        ssize_t n = at < 0 ? RETRY(read(fd, to, step)) : RETRY(pread(fd, to, step, at + *total));
        into->used -= step - (n > 0 ? n : 0);
        if (n < 0) return errno;
        if (!n) break;
        *total += n;
    }
    return 0;
}

STD(void, fs_read_at, "sys.SystemFs_d5c485fd", Result *out, LENT const int *fd, u64 at, u64 len, LENT Bytes *into) {
    u64 start = into->used, total = 0;
    int code = at > FILE_MAX || len > FILE_MAX - at ? EINVAL : read_some(*fd, at, len, into, &total);
    if (code) into->used = start;
    if (!fail(out, code, &no_text)) out->number = total;
}

static int read_file(const Buf *path, Bytes *into) {
    struct stat st;
    u64 total;
    int fd = open_at(text_of(path), O_RDONLY, 0), code;
    if (fd < 0) return errno;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 1 << 30) grow(into, st.st_size + 1), into->used -= st.st_size + 1;
    code = read_some(fd, -1, FILE_MAX, into, &total);
    close(fd);
    return code;
}

STD(void, fs_read_into, "sys.SystemFs_33c4080e", Result *out, LENT const Buf *path, LENT Bytes *into) { fail(out, read_file(path, into), path); }

STD(void, fs_read, "sys.SystemFs_0fc65ecf", Result *out, LENT const Buf *path) {
    Bytes b = {0, 0, 0, 0};
    if (fail(out, read_file(path, &b), path)) give(b.at, b.cap);
    else out->text = (Buf){b.at, b.used, b.cap};
}

STD(void, fs_read_text, "sys.SystemFs_bdad7e90", Result *out, LENT const Buf *path) {
    Bytes b = {0, 0, 0, 0};
    if (fail(out, read_file(path, &b), path)) {
        give(b.at, b.cap);
        return;
    }
    u64 ok = valid(b.at, b.used);
    if (ok == b.used) {
        into_str(&out->text, &b);
    } else {
        give(b.at, b.cap);
        out->failed = 2;
        out->number = ok;
    }
}

STD(void, fs_read_exact, "sys.Fs.read_exact_at", Result *out, LENT const int *fd, u64 at, u64 len) {
    Bytes b = {0, 0, 0, 0};
    u64 total = 0;
    int code = at > FILE_MAX || len > FILE_MAX - at ? EINVAL : read_some(*fd, at, len, &b, &total);
    if (fail(out, !code && total < len ? EIO : code, &no_text)) {
        if (!code) out->why.kind = UNEXPECTED_END;
        give(b.at, b.cap);
    } else {
        out->text = (Buf){b.at, b.used, b.cap};
    }
}

typedef struct { u8 failed; union { Bytes bytes; Failure why; }; } BytesResult;

STD(void, fs_read_limited, "fs_read_regular_bounded", BytesResult *out, LENT const Buf *path, u64 most, u8 how) {
    struct stat st;
    Bytes b = {0, 0, 0, 0};
    u64 total;
    int fd = open_at(text_of(path), open_flags[how], 0), code = fd < 0 ? errno : CODE(fstat(fd, &st));
    if (!code) code = S_ISREG(st.st_mode) ? (u64)st.st_size > most ? EINVAL : read_some(fd, 0, most + 1, &b, &total) : S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
    if (!code && b.used > most) code = EINVAL;
    if (fd >= 0) close(fd);
    if (fail((Result *)out, code, path)) give(b.at, b.cap);
    else out->bytes = b;
}

static int write_out(int fd, int64_t at, const u8 *from, u64 len) {
    while (len) {
        ssize_t n = at < 0 ? RETRY(write(fd, from, len)) : RETRY(pwrite(fd, from, len, at));
        if (n <= 0) return n ? errno : EIO;
        from += n;
        len -= n;
        if (at >= 0) at += n;
    }
    return 0;
}

STD(void, fs_write, "sys.SystemFs_43995c92", Result *out, LENT const int *fd, LENT const u8 *at, u64 len) { fail(out, write_out(*fd, -1, at, len), &no_text); }

STD(void, fs_write_at, "sys.SystemFs_d54af2ab", Result *out, LENT const int *fd, u64 at, LENT const u8 *from, u64 len) {
    int flags = fcntl(*fd, F_GETFL);
    bool wrong = at > FILE_MAX || len > FILE_MAX - at || flags < 0 || flags & O_APPEND;
    if (!fail(out, wrong ? EINVAL : write_out(*fd, at, from, len), &no_text)) out->number = len;
}

static int remove_at(Text path) {
    int code = ON_PATH(path, unlink(name));
    if (code != EPERM && code != EISDIR) return code;
    int second = ON_PATH(path, rmdir(name));
    return second == ENOTDIR ? code : second;
}

STD(void, fs_remove, "sys.SystemFs_75694dd8", Result *out, LENT const Buf *path) { fail(out, remove_at(text_of(path)), path); }
STD(void, fs_make_dir, "sys.SystemFs_e139afb6", Result *out, LENT const Buf *path, int mode) { fail(out, ON_PATH(text_of(path), mkdir(name, mode)), path); }

static int rename_to(Text from, Text to) {
    const char *old = c_path(from), *new = old ? c_path(to) : 0;
    return new ? CODE(rename(old, new)) : errno;
}

STD(void, fs_rename, "sys.SystemFs_999e6595", Result *out, LENT const Buf *from, LENT const Buf *to) { fail(out, rename_to(text_of(from), text_of(to)), from); }

typedef struct { u8 how; int64_t at; } When;  // 0: leave it, 1: now, 2: at so many nanoseconds

static struct timespec time_of(const When *w) {
    int64_t second = 1000000000, rest = w->at % second;
    if (w->how != 2) return (struct timespec){0, w->how ? UTIME_NOW : UTIME_OMIT};
    return (struct timespec){w->at / second - (rest < 0), rest < 0 ? rest + second : rest};
}

STD(void, fs_set_times, "sys.SystemFs_699d850a", Result *out, LENT const Buf *path, LENT const When *read, LENT const When *changed) {
    struct timespec times[2] = {time_of(read), time_of(changed)};
    fail(out, ON_PATH(text_of(path), utimensat(AT_FDCWD, name, times, 0)), path);
}

// mkdir -p; a link in the way counts as a folder.
STD(void, fs_make_dirs, "sys.SystemFs_b8a0b028", Result *out, LENT const Buf *path) {
    Text t = text_of(path);
    int code = t.len ? 0 : EINVAL;
    for (u64 i = 1; i <= t.len && !code; i++) {
        if ((i < t.len && t.at[i] != '/') || t.at[i - 1] == '/') continue;
        struct stat st;
        Text step = {t.at, i};
        code = ON_PATH(step, mkdir(name, 0777));
        if (code && !ON_PATH(step, lstat(name, &st)) && (S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))) code = 0;
    }
    fail(out, code, path);
}

typedef struct { Buf name; u8 kind; bool hidden; } Entry;

static int by_name(const void *a, const void *b) { return order(text_of(a), text_of(b)); }

STD(void, fs_list, "sys.SystemFs_8ce22152", Result *out, LENT const Buf *path) {
    const char *at = c_path(text_of(path));
    DIR *dir = at ? opendir(at) : 0;
    if (fail(out, dir ? 0 : errno, path)) return;
    Buf list = {0, 0, 0};
    struct dirent *e;
    while ((e = readdir(dir))) {
        const char *name = e->d_name;
        u64 len = strlen(name);
        struct stat st;
        if (!strcmp(name, ".") || !strcmp(name, "..") || valid((const u8 *)name, len) != len) continue;
        if (list.len == list.cap) {
            Block grown;
            vec_grow(&grown, list.at, list.len, list.cap, sizeof(Entry));
            list.at = grown.at;
            list.cap = grown.cap;
        }
        Entry *entry = (Entry *)list.at + list.len++;
        join(&entry->name, (const u8 *)name, len, 0, 0);
        entry->hidden = false;
        entry->kind = e->d_type == DT_REG ? FILE_KIND : e->d_type == DT_DIR ? DIR_KIND : e->d_type == DT_LNK ? LINK_KIND : OTHER_KIND;
        if (e->d_type == DT_UNKNOWN && !fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW)) entry->kind = mode_kind(st.st_mode);
    }
    closedir(dir);
    qsort(list.at, list.len, sizeof(Entry), by_name);
    out->text = list;
}

// The real path, link by link. What is missing at the end stays as written; ".." is only taken behind a real folder.
STD(void, fs_resolve, "sys.SystemFs_29efe89a", Result *out, LENT const Buf *path) {
    char link[4096];
    Text t = text_of(path);
    Bytes left = {0, 0, 0, 0}, real = {0, 0, 0, 0};  // still to walk, and walked
    struct stat st;
    int code = !t.len ? ENOENT : memchr(t.at, 0, t.len) ? EINVAL : 0;
    if (!code && *t.at != '/') {
        if (getcwd(link, sizeof link)) add(&left, link, strlen(link)), add(&left, "/", 1);
        else code = errno;
    }
    add(&left, t.at, t.len);
    Walk w = {left.at, left.used};
    for (int links = 0; !code;) {
        Text step = part(&w);
        if (!step.len) break;
        if (step.len == 1 && *step.at == '.') continue;
        if (is_up(step)) {
            if (!real.used) continue;
            code = ON_PATH(((Text){real.at, real.used}), lstat(name, &st));
            if (!code && !S_ISDIR(st.st_mode)) code = ENOTDIR;
            while (real.at[--real.used] != '/') {}
            continue;
        }
        u64 before = real.used;
        add(&real, "/", 1);
        add(&real, step.at, step.len);
        const char *name = c_path((Text){real.at, real.used});
        ssize_t n = name ? readlink(name, link, sizeof link) : -1;
        if (n < 0) {
            code = errno == EINVAL && name ? 0 : errno == ENOENT ? 0 : errno;
        } else if (n == sizeof link || valid((u8 *)link, n) != (u64)n) {
            code = EINVAL;
        } else if (++links > 40) {
            code = ELOOP;
        } else {
            Bytes next = {0, 0, 0, 0};
            real.used = n && *link == '/' ? 0 : before;
            add(&next, link, n);
            add(&next, "/", 1);
            add(&next, w.at, w.n);
            give(left.at, left.cap);
            left = next;
            w = (Walk){left.at, left.used};
        }
    }
    if (!real.used) add(&real, "/", 1);
    if (fail(out, code, path)) give(real.at, real.cap);
    else into_str(&out->text, &real);
    give(left.at, left.cap);
}

// ---- a file written beside its target and moved over it

typedef struct { Buf target, temp; int fd; } Staged;
typedef struct { u8 failed; union { Staged file; Failure why; }; } StagedResult;

STD(void, staged_new, "sys.AtomicFile.create", StagedResult *out, LENT const Buf *path, int mode) {
    static unsigned count;
    Text t = text_of(path);
    u64 dir = t.len;
    Buf temp;
    int fd = -1;
    while (dir && t.at[dir - 1] != '/') dir--;
    if (dir == t.len) errno = t.len ? EISDIR : ENOENT;
    for (int tries = 0; dir < t.len && fd < 0 && tries < 64; tries++) {
        join(&temp, t.at, dir, (const u8 *)".", 1);
        str_add(&temp, (Text){t.at + dir, t.len - dir});
        str_add(&temp, (Text){(const u8 *)".", 1});
        str_push_u64(&temp, (u64)getpid() * 1000 + count++);
        str_add(&temp, (Text){(const u8 *)".tmp", 4});
        fd = open_at(text_of(&temp), O_WRONLY | O_CREAT | O_EXCL, mode);
        if (fd >= 0) break;
        str_free(temp.at, temp.cap);
        if (errno != EEXIST) break;
    }
    if (fail((Result *)out, fd < 0 ? errno : 0, path)) return;
    copy(&out->file.target, path);
    out->file.temp = temp;
    out->file.fd = fd;
}

STD(void, staged_write, "sys.AtomicFile.write_all", Result *out, LENT const Staged *f, LENT const u8 *at, u64 len) { fail(out, write_out(f->fd, -1, at, len), &f->target); }

static void staged_end(Staged *f, bool keep) {
    if (!keep) remove_at(text_of(&f->temp));
    str_free(f->temp.at, f->temp.cap);
    str_free(f->target.at, f->target.cap);
}

STD(void, staged_drop, "sys.AtomicFile.abort", LENT Staged *f) {
    close(f->fd);
    staged_end(f, false);
}

STD(void, staged_commit, "sys.AtomicFile.commit", Result *out, LENT Staged *f) {
    int code = close(f->fd) ? errno : 0;
    if (!code) code = rename_to(text_of(&f->temp), text_of(&f->target));
    fail(out, code, &f->target);
    staged_end(f, !code);
}

STD(void, fs_replace, "sys.Fs.write_atomic", Result *out, LENT const Buf *path, LENT const u8 *at, u64 len) {
    StagedResult f;
    staged_new(&f, path, 0644);
    if (f.failed) {
        out->failed = 1;
        out->why = f.why;
        return;
    }
    staged_write(out, &f.file, at, len);
    if (out->failed) staged_drop(&f.file);
    else staged_commit(out, &f.file);
}

// ---- a box for one value of any type, lent to one caller at a time

enum { BOX_FREE = 1, BOX_LENT = 2 };  // in the second word of the box
typedef struct { u64 a, b, c; } Three;

STD(void, box_tag, "hot.hot_box_tag", Found *out) { *out = (Found){0, 0}; }
STD(u64, box_depth, "hot.hot_lease_unwind_depth", void) { return 0; }
STD(void, box_reserve, "rt.hot_slot_reserve", Found *out) { *out = (Found){1, BOX_FREE}; }
STD(u64, box_publish, "rt.hot_slot_publish", u64 slot, u64 state, u64 box) { (void)slot, (void)state; return box; }

STD(void, box_lend, "rt.hot_slot_lease_idle_scoped", Three *out, u64 box) {
    u64 *state = (u64 *)box + 1;
    if (*state != BOX_FREE) TRAP();
    *state = BOX_LENT;
    *out = (Three){box, box, 0};
}

STD(u64, box_claim, "rt.hot_slot_claim", u64 box, u64 state) {
    if (((u64 *)box)[1] != state) TRAP();
    return box;
}
STD(void, box_taken, "rt.hot_slot_mark_taken", u64 box) { ((u64 *)box)[1] = BOX_LENT; }
STD(void, box_put, "rt.hot_slot_finish_put", u64 box) { ((u64 *)box)[1] = BOX_FREE; }

STD(bool, box_lent, "rt.hot_slot_leased_ok", u64 box) { return ((u64 *)box)[1] == BOX_LENT; }
STD(void, box_back, "rt.hot_slot_unclaim_leased", u64 box) { ((u64 *)box)[1] = BOX_FREE; }
STD(void, box_back_linked, "rt.hot_slot_unclaim_and_unlink", u64 box) { box_back(box); }

// ---- the process

STD(void, error_text, "os.Errno.message", Buf *out, int code) {
    const char *s = strerror(code);
    join(out, (const u8 *)s, strlen(s), 0, 0);
}

extern int __blood_argc;
extern char **__blood_argv;

static void maybe_text(Buf *out, const char *s) {
    if (s && valid((const u8 *)s, strlen(s)) == strlen(s)) join(out, (const u8 *)s, strlen(s), 0, 0);
    else *out = (Buf){0, 0, NONE};
}

STD(void, env_get, "sys.SystemEnv_9af78802", Buf *out, LENT const Buf *name) {
    const char *key = c_path(text_of(name));
    maybe_text(out, key && !strchr(key, '=') ? getenv(key) : 0);
}

STD(void, arg_get, "sys.SystemEnv_fcb508b0", Buf *out, u64 i) {
    *out = (Buf){0, 0, NONE};
    if (i + 1 < (u64)__blood_argc) str_lossy(out, (const u8 *)__blood_argv[i + 1], strlen(__blood_argv[i + 1]));
}

static const Buf named_out = {(u8 *)"<stdout>", 8, 0}, named_err = {(u8 *)"<stderr>", 8, 0}, named_in = {(u8 *)"<stdin>", 7, 0};

STD(void, print, "sys.SystemStdio_37d0dc6e", Result *out, LENT const u8 *at, u64 len) { fail(out, write_out(1, -1, at, len), &named_out); }
STD(void, print_err, "sys.SystemStdio_b948dbbe", Result *out, LENT const u8 *at, u64 len) { fail(out, write_out(2, -1, at, len), &named_err); }

STD(void, print_err_line, "sys.SystemStdio_998afc3c", LENT const Buf *line) {
    Text t = text_of(line);
    Bytes b = {0, 0, 0, 0};
    add(&b, t.at, t.len);
    add(&b, "\n", 1);
    write_out(2, -1, b.at, b.used);
    give(b.at, b.cap);
}

STD(void, read_in, "sys.SystemStdio_86d901e6", Result *out, LENT Bytes *into) {
    u8 *to = grow(into, READ_STEP);
    ssize_t n = RETRY(read(0, to, READ_STEP));
    into->used -= READ_STEP - (n > 0 ? n : 0);
    if (!fail(out, n < 0 ? errno : 0, &named_in)) out->number = n;
}
