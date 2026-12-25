// Four passes over textual LLVM IR that make typ0 smaller and that LLVM does not have.
//
//   shrink2 std   IN.ll OUT.ll   the functions of csrc/std.c take the place of the std functions they are named after
//   shrink2 slots IN.ll OUT.ll   constant texts stop being built on the stack, and locals that are never in use at the same time
//                                share one place, which makes frames smaller and their offsets alike
//   shrink2 texts IN.ll OUT.ll   the headers of constant texts are made at the start of the program instead of being packed
//   shrink2 calls IN.ll OUT.ll   functions that many places call keep all registers, so that the callers move less out of the way
//
// Every name, type and attribute is read from the text, so an unknown form is left as it is.
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
typedef struct { const char *at; size_t len; } Str;

static void die(const char *why, Str what) {
    fprintf(stderr, "shrink2: %s: %.*s\n", why, (int)what.len, what.at);
    exit(1);
}

static void *room(size_t count, size_t size) {
    void *p = calloc(count + 1, size);
    if (!p) die("out of memory", (Str){"", 0});
    return p;
}

#define S(text) ((Str){text, sizeof(text) - 1})
#define PUSH(list, count, cap, ...) (*((count) == (cap) ? (list = realloc(list, ((cap) = (cap) ? (cap) * 2 : 16) * sizeof *(list))) : 0, &(list)[(count)++]) = __VA_ARGS__)

static bool same(Str a, Str b) { return a.len == b.len && !memcmp(a.at, b.at, a.len); }
static bool starts(Str s, Str with) { return s.len >= with.len && !memcmp(s.at, with.at, with.len); }
static Str skip(Str s, size_t n) { return (Str){s.at + n, s.len - n}; }

static Str trim(Str s) {
    while (s.len && isspace((unsigned char)*s.at)) s = skip(s, 1);
    while (s.len && isspace((unsigned char)s.at[s.len - 1])) s.len--;
    return s;
}

static const char *find(Str s, Str what) { return memmem(s.at, s.len, what.at, what.len); }
static bool has(Str s, Str what) { return find(s, what) != 0; }

// ---- names

typedef struct { Str *keys; int *values; size_t size, count; } Map;

static u64 hash(Str s) {
    u64 h = 1469598103934665603u;
    for (size_t i = 0; i < s.len; i++) h = (h ^ (unsigned char)s.at[i]) * 1099511628211u;
    return h ^ h >> 29;
}

// The same for a list of parameters, without the names of types: they change with the program's own types.
static u64 hash_params(Str s) {
    u64 h = 1469598103934665603u;
    for (size_t i = 0; i < s.len; i++) {
        h = (h ^ (unsigned char)s.at[i]) * 1099511628211u;
        if (s.at[i] == '%' && i + 2 < s.len && s.at[i + 1] >= 'A' && s.at[i + 1] <= 'Z' && s.at[i + 2] == '_')
            while (i + 1 < s.len && s.at[i + 1] != ')' && s.at[i + 1] != ' ' && s.at[i + 1] != ',') i++;
    }
    return h ^ h >> 29;
}

static int *look(Map *m, Str key, bool add) {
    if (m->count * 2 >= m->size) {
        Map next = {room(m->size * 2 + 64, sizeof(Str)), room(m->size * 2 + 64, sizeof(int)), m->size * 2 + 64, 0};
        for (size_t i = 0; i < m->size; i++) if (m->keys[i].at) *look(&next, m->keys[i], true) = m->values[i];
        free(m->keys);
        free(m->values);
        *m = next;
    }
    size_t i = hash(key) % m->size;
    while (m->keys[i].at && !same(m->keys[i], key)) i = (i + 1) % m->size;
    if (!m->keys[i].at) {
        if (!add) return 0;
        m->keys[i] = key;
        m->values[i] = -1;
        m->count++;
    }
    return &m->values[i];
}

static void forget(Map *m) {
    free(m->keys);
    free(m->values);
    *m = (Map){0};
}

// The name at `s`: %x, @x, %"x y" or @"x y", with its sign; empty when there is none.
static Str name_at(Str s) {
    if (s.len < 2 || (*s.at != '%' && *s.at != '@')) return (Str){0, 0};
    size_t i = 1;
    if (s.at[1] == '"') {
        for (i = 2; i < s.len && s.at[i] != '"'; i++) {}
        return (Str){s.at, i + 1};
    }
    while (i < s.len && (isalnum((unsigned char)s.at[i]) || strchr("$._-", s.at[i]))) i++;
    return i > 1 ? (Str){s.at, i} : (Str){0, 0};
}

// The next name in `*s` with the given sign; `*s` moves behind it. Strings such as c"..." are not looked into.
static Str next_name(Str *s, char sign) {
    while (s->len) {
        if (*s->at == '"') {
            size_t i = 1;
            while (i < s->len && s->at[i] != '"') i++;
            *s = skip(*s, i < s->len ? i + 1 : i);
            continue;
        }
        Str n = name_at(*s);
        if (n.len) {
            *s = skip(*s, n.len);
            if (*n.at == sign) return n;
            continue;
        }
        *s = skip(*s, 1);
    }
    return (Str){0, 0};
}

// The piece up to the next comma that is outside brackets; `*s` moves behind it.
static Str next_part(Str *s) {
    int depth = 0;
    size_t i = 0;
    for (; i < s->len; i++) {
        char c = s->at[i];
        if (c == '"') while (++i < s->len && s->at[i] != '"') {}
        else if (strchr("([{<", c)) depth++;
        else if (strchr(")]}>", c)) depth--;
        else if (c == ',' && !depth) break;
    }
    Str part = trim((Str){s->at, i < s->len ? i : s->len});
    *s = i < s->len ? skip(*s, i + 1) : (Str){s->at + s->len, 0};
    return part;
}

// The type at the start of `s`.
static Str type_at(Str s) {
    if (!s.len) return s;
    if (*s.at == '%') return name_at(s);
    size_t i = 0;
    if (strchr("{[<", *s.at)) {
        int depth = 0;
        for (; i < s.len; i++) {
            if (strchr("{[<", s.at[i])) depth++;
            if (strchr("}]>", s.at[i]) && !--depth) return (Str){s.at, i + 1};
        }
    }
    while (i < s.len && isalnum((unsigned char)s.at[i])) i++;
    return (Str){s.at, i};
}

typedef struct { u64 bytes, align; } Size;

static Map types;       // %name to a place in `bodies`
static Str *bodies;
static int body_count, body_cap;

static u64 number(Str s) {
    u64 n = 0;
    for (size_t i = 0; i < s.len && isdigit((unsigned char)s.at[i]); i++) n = n * 10 + (s.at[i] - '0');
    return n;
}

static u64 rounded(u64 n, u64 to) { return (n + to - 1) / to * to; }

// The size of a type, or 0 when it is not one of the usual kinds.
static Size size_of(Str t) {
    t = trim(t);
    if (!t.len) return (Size){0, 1};
    if (*t.at == '%') {
        int *body = look(&types, t, false);
        return body ? size_of(bodies[*body]) : (Size){0, 1};
    }
    if (same(t, S("ptr")) || same(t, S("double"))) return (Size){8, 8};
    if (same(t, S("float"))) return (Size){4, 4};
    if (*t.at == 'i') {
        u64 bytes = (number(skip(t, 1)) + 7) / 8, align = 1;
        while (align < bytes) align *= 2;
        return (Size){align, align};
    }
    if (*t.at == '[' || (*t.at == '<' && t.at[1] != '{')) {
        const char *x = find(t, S(" x "));
        if (!x) return (Size){0, 1};
        Size item = size_of((Str){x + 3, (size_t)(t.at + t.len - 1 - x - 3)});
        u64 count = number(skip(t, 1));
        if (*t.at == '[') return (Size){count * item.bytes, item.align};
        return (Size){count * item.bytes, count * item.bytes};
    }
    bool packed = *t.at == '<';
    if (*t.at != '{' && !packed) return (Size){0, 1};
    Str inside = packed ? (Str){t.at + 2, t.len - 4} : (Str){t.at + 1, t.len - 2};
    Size all = {0, 1};
    while (trim(inside).len) {
        Size f = size_of(next_part(&inside));
        if (packed) f.align = 1;
        all.bytes = rounded(all.bytes, f.align) + f.bytes;
        if (f.align > all.align) all.align = f.align;
    }
    all.bytes = rounded(all.bytes, all.align);
    return all;
}

// ---- the text, line by line

static Str *lines;
static int line_count, line_cap;
static char *text;

static void read_all(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot read", (Str){path, strlen(path)});
    fseek(f, 0, SEEK_END);
    size_t size = ftell(f);
    rewind(f);
    text = room(size, 1);
    if (fread(text, 1, size, f) != size) die("cannot read", (Str){path, strlen(path)});
    fclose(f);
    for (char *at = text, *end = text + size; at < end;) {
        char *stop = memchr(at, '\n', end - at);
        if (!stop) stop = end;
        PUSH(lines, line_count, line_cap, (Str){at, (size_t)(stop - at)});
        at = stop + 1;
    }
}

static char *print(const char *form, ...) {
    va_list args;
    va_start(args, form);
    char *s = 0;
    if (vasprintf(&s, form, args) < 0) die("out of memory", (Str){"", 0});
    va_end(args);
    return s;
}

static Str text_from(char *s) { return (Str){s, strlen(s)}; }

static FILE *out;
static void put(Str s) { fwrite(s.at, 1, s.len, out); }

// A function's signature, from "define" or "declare".
typedef struct { Str name, before, params; } Head;

static bool head_of(Str line, Head *h) {
    if (!starts(line, S("define ")) && !starts(line, S("declare "))) return false;
    Str rest = line;
    h->name = next_name(&rest, '@');
    if (!h->name.len || !rest.len || *rest.at != '(') return false;
    h->before = (Str){line.at, (size_t)(h->name.at - line.at)};
    int depth = 0;
    for (size_t i = 0; i < rest.len; i++) {
        if (rest.at[i] == '(') depth++;
        if (rest.at[i] == ')' && !--depth) {
            h->params = (Str){rest.at + 1, i - 1};
            return true;
        }
    }
    return false;
}

// What a function returns: the last type in front of its name.
static Str result_of(Str before) {
    before = trim(before);
    const char *end = before.at + before.len, *at = end;
    int depth = 0;
    while (at > before.at) {
        at--;
        if (strchr("}]>)", *at)) depth++;
        if (strchr("{[<(", *at)) depth--;
        if (!depth && at > before.at && at[-1] == ' ') break;
    }
    return (Str){at, (size_t)(end - at)};
}

typedef struct { Str callee, args; } Call;

static bool call_of(Str line, Call *c) {
    for (Str rest = line; rest.len;) {
        if (*rest.at == '"') {
            next_name(&rest, 0);
            continue;
        }
        Str n = name_at(rest);
        rest = skip(rest, n.len ? n.len : 1);
        if (!n.len || !rest.len || *rest.at != '(') continue;
        int depth = 0;
        for (size_t i = 0; i < rest.len; i++) {
            if (rest.at[i] == '(') depth++;
            if (rest.at[i] == ')' && !--depth) {
                *c = (Call){n, {rest.at + 1, i - 1}};
                return true;
            }
        }
    }
    return false;
}

static Str value_in(Str part) {
    Str v = {0, 0};
    for (Str n; (n = next_name(&part, '%')).len;) v = n;
    return v;
}

// ---- std: functions written in C instead of Blood's

typedef struct { Str label; int line; bool used; } Graft;

static bool all_hex(Str s) {
    for (size_t i = 0; i < s.len; i++) if (!isxdigit((unsigned char)s.at[i])) return false;
    return true;
}

// @"blood$std.path.join" from csrc/std.c, @"\01blood$std.path.join" on a Mac; Blood's own names end in $ and a hash.
static Str label_of(Str name) {
    if (name.len < 4 || name.at[1] != '"') return (Str){0, 0};
    Str s = {name.at + 2, name.len - 3};
    if (starts(s, S("\\01"))) s = skip(s, 3);
    return starts(s, S("blood$")) ? s : (Str){0, 0};
}

static bool is_original(Str label) { return label.len > 33 && label.at[label.len - 33] == '$' && all_hex(skip(label, label.len - 32)); }

static bool ends_in_digits(Str graft) { return graft.len > 9 && graft.at[graft.len - 9] == '_' && all_hex(skip(graft, graft.len - 8)); }

// Does the C function `graft` stand for the Blood function `label`? A generic one or a method has _ and a hash behind its name, and
// the C name may hold the first digits of that hash.
static bool stands_for(Str graft, Str label) {
    Str name = {label.at, label.len - 33};
    if (!starts(name, graft)) return false;
    Str rest = skip(name, graft.len);
    if (!rest.len) return true;
    if (ends_in_digits(graft)) return all_hex(rest);
    return *rest.at == '_' && rest.len > 20 && all_hex(skip(rest, 1));
}

static bool is_scalar(Str t) { return same(t, S("void")) || same(t, S("ptr")) || (t.len && *t.at == 'i'); }

// Calls the C function with the Blood function's parameters. The C side takes results of several words through a pointer.
static void put_call(Head blood, Head c) {
    Str blood_result = result_of(blood.before), c_result = result_of(c.before), left = blood.params, wants = c.params;
    bool by_pointer = !is_scalar(blood_result);
    char args[4096] = "";
    int used = 0, n = 0;
    if (by_pointer) {
        fprintf(out, "  %%out = alloca %.*s, align 8\n", (int)blood_result.len, blood_result.at);
        used = snprintf(args, sizeof args, "ptr %%out");
        next_part(&wants);
    }
    while (trim(wants).len) {
        Str want = next_part(&wants), give = next_part(&left), want_type = type_at(want), type = type_at(give);
        if (!type.len) die("too many parameters", c.name);
        Str rest = give, value = {0, 0};
        for (Str v; (v = next_name(&rest, '%')).len;) value = v;
        const char *extend = has(want, S("zeroext")) ? "zeroext " : has(want, S("signext")) ? "signext " : "";
        used += snprintf(args + used, sizeof args - used, "%s%.*s %s", used ? ", " : "", (int)want_type.len, want_type.at, extend);
        if (same(want_type, type)) {
            used += snprintf(args + used, sizeof args - used, "%.*s", (int)value.len, value.at);
        } else if (same(want_type, S("ptr")) && same(type, S("i64"))) {
            fprintf(out, "  %%p%d = inttoptr i64 %.*s to ptr\n", n, (int)value.len, value.at);
            used += snprintf(args + used, sizeof args - used, "%%p%d", n);
        } else {
            die("a parameter has another type", c.name);
        }
        n++;
        if (used > (int)sizeof args - 256) die("too many parameters", c.name);
    }
    if (same(c_result, S("void"))) {
        fprintf(out, "  call void %.*s(%s)\n", (int)c.name.len, c.name.at, args);
        if (same(blood_result, S("void"))) fprintf(out, "  ret void\n");
        else if (by_pointer) fprintf(out, "  %%r = load %.*s, ptr %%out, align 8\n  ret %.*s %%r\n", (int)blood_result.len, blood_result.at, (int)blood_result.len, blood_result.at);
        else fprintf(out, "  ret %.*s 0\n", (int)blood_result.len, blood_result.at);
        return;
    }
    if (!same(c_result, blood_result)) die("the result has another type", c.name);
    fprintf(out, "  %%r = call %.*s %.*s(%s)\n  ret %.*s %%r\n", (int)c_result.len, c_result.at, (int)c.name.len, c.name.at, args, (int)c_result.len, c_result.at);
}

// The Blood function's first line. A pointer that the C function promises not to keep gets the same promise here.
static void put_head(Str line, Head blood, Head c) {
    Str left = blood.params, wants = c.params;
    const char *from = line.at;
    if (!is_scalar(result_of(blood.before))) next_part(&wants);
    while (trim(wants).len) {
        Str want = next_part(&wants), give = next_part(&left), type = type_at(give);
        if (!same(type, S("ptr")) || !has(want, S("captures(address)")) || has(give, S("captures("))) continue;
        put((Str){from, (size_t)(type.at + type.len - from)});
        put(S(" captures(address)"));
        from = type.at + type.len;
    }
    put((Str){from, (size_t)(line.at + line.len - from)});
    fputc('\n', out);
}

// Attributes from clang without the quoted ones: a function for another processor is never inlined.
static void put_plain(Str line) {
    bool quoted = false;
    for (size_t i = 0; i < line.len; i++) {
        if (line.at[i] == '"') quoted = !quoted;
        else if (!quoted && !(line.at[i] == '=' && i && line.at[i - 1] == '"')) fputc(line.at[i], out);
    }
}

// Blood writes out `a == b` as a test of the lengths and a call of memcmp behind it. One call that does both is shorter, most of all when
// it takes the two strs by address. The blocks in between stay, with nothing leading to them.
static Str operand(Map *defs, Str pointer, int until) {
    int *line = look(defs, pointer, false);
    const char *slot = line ? find(lines[*line], S(", ptr ")) : 0;
    if (!slot || !has(lines[*line], S(" = select i1 %strsso_"))) return (Str){0, 0};
    Str name = name_at((Str){slot + 6, (size_t)(lines[*line].at + lines[*line].len - slot - 6)}), load = {0, 0};
    // the whole str was loaded a few lines before, and nothing has happened since
    for (int i = *line; i > 0 && i > *line - 12 && !load.len; i--) if (has(lines[i], S(" = load { ptr, i64, i64 }, ptr "))) {
        load = lines[i];
        for (int k = i; k < until; k++) if (has(lines[k], S("call ")) || has(lines[k], S("store "))) return (Str){0, 0};
    }
    Str from = {load.at, load.len}, loaded = {0, 0};
    for (Str n; (n = next_name(&from, '%')).len;) loaded = n;
    return name.len && same(name, loaded) ? name : (Str){0, 0};
}

static void compare_by_call(int first, int last, Str texts, Str bytes) {
    Map defs = {0};
    for (int i = first; i < last; i++) if (starts(lines[i], S("  %")) && has(lines[i], S(" = "))) *look(&defs, name_at(skip(lines[i], 2)), true) = i;
    for (int i = first; i + 2 < last; i++) {
        if (!starts(lines[i], S("veq_pre_"))) continue;
        int n = (int)number(skip(lines[i], 8));
        char *lengths = print("  %%veql_%d = icmp eq i64 ", n), *jump = print("  br i1 %%veql_%d, label %%veq_nz_%d, label %%veq_done_%d", n, n, n);
        char *compare = print("%%veqm_%d", n), *phi = print("[ false, %%veq_pre_%d ]", n);
        int *call = look(&defs, text_from(compare), false), at = i + 3;
        Call c;
        while (at < last && !find(lines[at], text_from(phi))) at++;
        if (call && at < last && starts(lines[i + 1], text_from(lengths)) && starts(lines[i + 2], text_from(jump)) && call_of(lines[*call], &c) && same(c.callee, S("@memcmp"))) {
            Str sizes = skip(lines[i + 1], strlen(lengths)), a_size = next_part(&sizes), b_size = trim(sizes);
            Str a = value_in(next_part(&c.args)), b = value_in(next_part(&c.args)), a_text = operand(&defs, a, i + 2), b_text = operand(&defs, b, i + 2);
            const char *old = find(lines[at], text_from(phi));
            if (a_text.len && b_text.len) lines[i + 2] = text_from(print("  %%veqs_%d = call i1 %.*s(ptr %.*s, ptr %.*s)\n  br label %%veq_done_%d", n, (int)texts.len, texts.at,
                (int)a_text.len, a_text.at, (int)b_text.len, b_text.at, n));
            else if (a.len && b.len) lines[i + 2] = text_from(print("  %%veqs_%d = call i1 %.*s(ptr %.*s, i64 %.*s, ptr %.*s, i64 %.*s)\n  br label %%veq_done_%d", n, (int)bytes.len, bytes.at,
                (int)a.len, a.at, (int)a_size.len, a_size.at, (int)b.len, b.at, (int)b_size.len, b_size.at, n));
            if (b.len) lines[at] = text_from(print("%.*s[ %%veqs_%d, %%veq_pre_%d ]%.*s", (int)(old - lines[at].at), lines[at].at, n, n,
                (int)(lines[at].at + lines[at].len - old - strlen(phi)), old + strlen(phi)));
        }
        free(lengths);
        free(jump);
        free(compare);
        free(phi);
    }
    forget(&defs);
}

static void graft_std(void) {
    Graft *grafts = 0;
    int count = 0, cap = 0;
    Head h;
    Str texts = {0, 0}, bytes = {0, 0}, expected = {0, 0};
    u64 digest = 0;
    for (int i = 0; i < line_count; i++) if (starts(lines[i], S("@")) && has(lines[i], S("blood$digest\" = ")) && has(lines[i], S(" c\""))) expected = (Str){find(lines[i], S(" c\"")) + 3, 16};
    for (int i = 0; i < line_count; i++) {
        if (!starts(lines[i], S("define ")) || !head_of(lines[i], &h)) continue;
        Str label = label_of(h.name);
        if (label.len && !is_original(label)) PUSH(grafts, count, cap, (Graft){label, i, false});
        if (same(label, S("blood$std.Eq_for_str"))) texts = h.name;
        if (same(label, S("blood$std.bytes.eq"))) bytes = h.name;
    }
    for (int i = 0; i < line_count && texts.len && bytes.len; i++) {
        if (!starts(lines[i], S("define "))) continue;
        int first = i + 1;
        while (!starts(lines[i], S("}"))) i++;
        compare_by_call(first, i, texts, bytes);
    }
    for (int i = 0; i < line_count; i++) {
        int g = count;
        Str label = {0, 0};
        if (starts(lines[i], S("define ")) && head_of(lines[i], &h)) label = label_of(h.name);
        if (label.len && is_original(label)) for (g = 0; g < count && !stands_for(grafts[g].label, label); g++) {}
        if (g == count) {
            if (starts(lines[i], S("attributes #")) && has(lines[i], S("\"no-trapping-math\""))) put_plain(lines[i]);
            else put(lines[i]);
            fputc('\n', out);
            continue;
        }
        Head c;
        head_of(lines[grafts[g].line], &c);
        put_head(lines[i], h, c);
        put_call(h, c);
        grafts[g].used = true;
        // the hash of a generic function changes with the program's own types
        bool generic = label.len > grafts[g].label.len + 33 && !ends_in_digits(grafts[g].label);
        digest += hash(generic ? grafts[g].label : label) ^ hash_params(h.params) * 3 ^ hash(result_of(h.before)) * 7;
        while (!starts(lines[++i], S("}"))) {}
        fputs("}\n", out);
    }
    for (int g = 0; g < count; g++) if (!grafts[g].used) die("csrc/std.c replaces a function that the program does not have", grafts[g].label);
    // A Blood name ends in the hash of its definition, so any change in a function that is replaced here shows.
    char *found = print("%016llx", (unsigned long long)digest);
    if (!same(expected, text_from(found))) die("Blood's std has changed: compare csrc/std.c with it, then write this digest there", text_from(found));
}

// ---- slots: what a function does with its locals

typedef struct {
    Str name, type;
    Size size;
    u64 grain;      // bytes per bit of a mask
    int line, uses, shares;  // `shares`: the slot whose place it takes, or -1
    bool escaped;   // its address is kept somewhere, so it is in use from the first touch on
    bool needed;    // something other than address arithmetic names it
} Slot;

typedef struct { int slot; int64_t at; int next; bool maybe; } Origin;  // a value points into `slot`, `at` bytes behind its start, or -1; `maybe`: or somewhere else
typedef struct { int line, slot; u64 use, kill; bool touch; } Effect;
typedef struct { int first, last, effect, effects, next[2], *more, more_count; } Block;
typedef struct { bool keeps, returns, reads, writes; u64 fills; } Param;

static Map params_of;  // a function's name to its place in `heads`
static Head *heads;
static int head_count, head_cap;

static Slot *slots;
static int slot_count, slot_cap;
static Origin *origins;
static int origin_count, origin_cap;
static Effect *effects;
static int effect_count, effect_cap;
static Block *blocks;
static int block_count, block_cap;
static Map values;     // a name to the head of its list of origins

static u64 bytes_mask(const Slot *s, int64_t at, u64 len, bool whole) {
    u64 mask = 0, end = at + len;
    if (at < 0 || !len) return 0;
    for (int g = 0; g < 64 && g * s->grain < s->size.bytes; g++) {
        u64 low = g * s->grain, high = low + s->grain < s->size.bytes ? low + s->grain : s->size.bytes;
        if (whole ? low >= (u64)at && high <= end : low < end && high > (u64)at) mask |= 1ull << g;
    }
    return mask;
}

static u64 all_of(const Slot *s) { return bytes_mask(s, 0, s->size.bytes, false); }

static int origins_of(Str name) {
    int *head = look(&values, name, false);
    return head ? *head : -1;
}

// `name` points where the list `from` points, `move` bytes further, or for a `choice` perhaps somewhere else; true when that is news.
static bool derive(Str name, int from, int64_t move, bool known, bool choice) {
    bool news = false;
    for (; from >= 0; from = origins[from].next) {
        int slot = origins[from].slot, i;
        int64_t at = known && origins[from].at >= 0 ? origins[from].at + move : -1;
        bool maybe = choice || origins[from].maybe;
        int *head = look(&values, name, true);
        for (i = *head; i >= 0 && origins[i].slot != slot; i = origins[i].next) {}
        if (i < 0) {
            PUSH(origins, origin_count, origin_cap, (Origin){slot, at, *head, maybe});
            *head = origin_count - 1;
            news = true;
        } else if ((origins[i].at != at && origins[i].at >= 0) || (maybe && !origins[i].maybe)) {
            if (origins[i].at != at) origins[i].at = -1;
            origins[i].maybe |= maybe;
            news = true;
        }
    }
    return news;
}

// Whether a value points into one slot and nowhere else.
static bool sure(int from) { return from >= 0 && origins[from].next < 0 && !origins[from].maybe; }

static void touch(int line, int from, u64 len, bool use, bool kill) {
    kill &= sure(from);  // of several places only one is written
    for (; from >= 0; from = origins[from].next) {
        Slot *s = &slots[origins[from].slot];
        int64_t at = origins[from].at;
        bool only = kill && at >= 0;
        Effect e = {line, origins[from].slot, 0, only ? bytes_mask(s, at, len, true) : 0, true};
        if (use) e.use = at < 0 || !len ? all_of(s) : bytes_mask(s, at, len, false);
        PUSH(effects, effect_count, effect_cap, e);
        s->uses++;
    }
}

static void need(Str s) {
    for (Str n; (n = next_name(&s, '%')).len;) for (int o = origins_of(n); o >= 0; o = origins[o].next) slots[origins[o].slot].needed = true;
}

static void escape(int from) {
    for (; from >= 0; from = origins[from].next) slots[origins[from].slot].escaped = true;
}

static void escape_all(Str s) {
    for (Str n; (n = next_name(&s, '%')).len;) escape(origins_of(n));
}

static Param param_of(Str p) {
    Param r = {.reads = has(p, S("readonly")) || has(p, S("readnone")), .writes = has(p, S("writeonly"))};
    const char *c = find(p, S("captures("));
    if (!c) {
        r.keeps = true;
    } else {
        Str inside = {c, (size_t)((char *)memchr(c, ')', p.at + p.len - c) - c)};
        const char *back = find(inside, S("ret:"));
        r.keeps = has((Str){c, back ? (size_t)(back - c) : inside.len}, S("provenance"));
        r.returns = back && has((Str){back, (size_t)(c + inside.len - back)}, S("provenance"));
    }
    const char *full = find(p, S("initializes((0, "));
    if (full) r.fills = number((Str){full + 16, 20});
    return r;
}

static Str signature(Str callee) {
    int *h = *callee.at == '@' ? look(&params_of, callee, false) : 0;
    return h ? heads[*h].params : (Str){0, 0};
}

static void read_call(int i, Str line, Str result, bool record, bool *news) {
    Call c;
    if (!call_of(line, &c)) {
        escape_all(line);
        return;
    }
    bool marker = starts(c.callee, S("@llvm.lifetime.")), copies = starts(c.callee, S("@llvm.memcpy.")) || starts(c.callee, S("@llvm.memmove."));
    Str want = signature(c.callee), args = c.args, all = c.args;
    u64 len = 0;
    if (copies || starts(c.callee, S("@llvm.memset."))) {
        next_part(&all);
        next_part(&all);
        Str n = next_part(&all);
        len = starts(n, S("i64 ")) ? number(skip(n, 4)) : 0;
    }
    for (int n = 0; args.len; n++) {
        Str arg = next_part(&args), param = next_part(&want);
        int from = origins_of(value_in(arg));
        if (from < 0) continue;
        if (marker) {
            for (int o = from; record && o >= 0; o = origins[o].next) PUSH(effects, effect_count, effect_cap, (Effect){i, origins[o].slot, 0, all_of(&slots[origins[o].slot]), false});
            continue;
        }
        Param p = param_of(param);
        if (starts(c.callee, S("@llvm.mem"))) {
            if (record) touch(i, from, len, n == 1, n == 0);
            continue;
        }
        if (p.keeps) escape(from);
        if (p.returns && result.len) *news |= derive(result, from, 0, false, true);
        if (!record) continue;
        const char *sret = find(arg, S("sret("));
        if (!sret) sret = find(param, S("sret("));
        if (sret) {
            Str t = {sret + 5, 0};
            for (int depth = 1; depth; t.len++) depth += (t.at[t.len] == '(') - (t.at[t.len] == ')');
            t.len--;
            touch(i, from, size_of(t).bytes, false, true);
        } else if (p.writes) {
            touch(i, from, p.fills, false, true);
        } else {
            touch(i, from, 0, true, false);
        }
    }
}

// Reads one instruction: where its result points, and with `record` what it does to the slots.
static void read_line(int i, bool record, bool *news) {
    Str line = trim(lines[i]), result = {0, 0}, rest = line;
    if (*line.at == '%') {
        result = name_at(line);
        rest = trim(skip(line, result.len));
        if (!starts(rest, S("= "))) return;
        rest = skip(rest, 2);
    }
    if (starts(rest, S("alloca "))) return;
    bool any = false;
    Str names = rest;
    for (Str n; !any && (n = next_name(&names, '%')).len;) any = origins_of(n) >= 0;
    if (!any) return;
    if (record && !starts(rest, S("getelementptr ")) && !has(rest, S("@llvm.lifetime."))) need(rest);
    if (starts(rest, S("tail call ")) || starts(rest, S("musttail call ")) || starts(rest, S("notail call ")) || starts(rest, S("call "))) {
        read_call(i, rest, result, record, news);
    } else if (starts(rest, S("getelementptr "))) {
        Str parts = skip(rest, 14), t = next_part(&parts), base = next_part(&parts), index = next_part(&parts), second = next_part(&parts);
        while (starts(t, S("inbounds ")) || starts(t, S("nuw ")) || starts(t, S("nusw "))) t = skip(t, (const char *)memchr(t.at, ' ', t.len) + 1 - t.at);
        bool constant = starts(index, S("i64 ")) && !has(index, S("%")) && index.at[4] != '-' && !parts.len;
        int64_t move = 0;
        if (constant && second.len) {
            // the one nested form worth knowing: a field of { ptr, i64, i64 }
            constant = same(t, S("{ ptr, i64, i64 }")) && same(index, S("i64 0")) && starts(second, S("i32 "));
            move = constant ? 8 * number(skip(second, 4)) : 0;
        } else if (constant) {
            move = number(skip(index, 4)) * size_of(t).bytes;
        }
        *news |= derive(result, origins_of(value_in(base)), move, constant, false);
    } else if (starts(rest, S("load "))) {
        Str parts = rest, type = next_part(&parts), from = next_part(&parts);
        const char *open = type.at + 5;
        while (starts((Str){open, (size_t)(type.at + type.len - open)}, S("volatile ")) || starts((Str){open, (size_t)(type.at + type.len - open)}, S("atomic "))) open = strchr(open, ' ') + 1;
        if (record) touch(i, origins_of(value_in(from)), size_of((Str){open, (size_t)(type.at + type.len - open)}).bytes, true, false);
    } else if (starts(rest, S("store "))) {
        Str parts = skip(rest, 6), what = next_part(&parts), to = next_part(&parts);
        escape_all(what);
        if (record) touch(i, origins_of(value_in(to)), has(what, S("atomic")) || has(what, S("volatile")) ? 0 : size_of(type_at(what)).bytes, false, true);
    } else if (starts(rest, S("icmp ")) || starts(rest, S("ret ")) || starts(rest, S("br ")) || starts(rest, S("switch "))) {
        return;
    } else if (starts(rest, S("atomicrmw ")) || starts(rest, S("cmpxchg ")) || !result.len) {
        escape_all(rest);
    } else {
        bool kept = starts(rest, S("select ")) || starts(rest, S("phi ")) || starts(rest, S("freeze ")) || starts(rest, S("extractvalue ")) || starts(rest, S("insertvalue "))
            || starts(rest, S("ptrtoint ")) || starts(rest, S("inttoptr "));
        bool choice = !starts(rest, S("freeze ")) && !starts(rest, S("ptrtoint ")) && !starts(rest, S("inttoptr "));
        for (Str n; (n = next_name(&rest, '%')).len;) *news |= derive(result, origins_of(n), 0, kept, choice);
    }
}

static bool is_label(Str line) {
    if (!line.len || isspace((unsigned char)*line.at) || *line.at == '}' || *line.at == ';') return false;
    const char *colon = *line.at == '"' ? memchr(line.at + 1, '"', line.len - 1) : 0;
    return memchr(colon ? colon : line.at, ':', line.at + line.len - (colon ? colon : line.at)) != 0;
}

static void read_blocks(int first, int last) {
    Map labels = {0};
    block_count = 0;
    PUSH(blocks, block_count, block_cap, (Block){.first = first});
    for (int i = first; i <= last; i++) {
        if (!is_label(lines[i])) continue;
        if (i > first) {
            blocks[block_count - 1].last = i - 1;
            PUSH(blocks, block_count, block_cap, (Block){.first = i});
        }
        size_t n = 0;
        if (*lines[i].at == '"') while (lines[i].at[++n] != '"') {}
        while (lines[i].at[n] != ':') n++;
        *look(&labels, (Str){lines[i].at, n}, true) = block_count - 1;
    }
    blocks[block_count - 1].last = last;
    for (int b = 0; b < block_count; b++) {
        int cap = 0, stop = blocks[b].last;
        while (stop > blocks[b].first && !trim(lines[stop]).len) stop--;
        if (starts(trim(lines[stop]), S("]"))) while (!starts(trim(lines[stop]), S("switch "))) stop--;
        Str end = trim(lines[stop]);
        bool leaves = starts(end, S("ret ")) || same(end, S("ret void")) || starts(end, S("unreachable"));
        if (!leaves && !starts(end, S("br ")) && !starts(end, S("switch "))) die("a block ends in an unknown way", end);
        blocks[b].more = 0;
        blocks[b].more_count = 0;
        for (int i = stop; i <= blocks[b].last; i++) {
            Str line = lines[i];
            for (const char *at; (at = find(line, S("label %")));) {
                Str n = name_at((Str){at + 6, (size_t)(line.at + line.len - at - 6)});
                int *to = look(&labels, skip(n, 1), false);
                if (to) PUSH(blocks[b].more, blocks[b].more_count, cap, *to);
                line = (Str){n.at + n.len, (size_t)(line.at + line.len - n.at - n.len)};
            }
        }
    }
    forget(&labels);
}

// Where every slot is in use: `live[b * slot_count + s]` holds the bytes someone still reads after block b, `seen` whether it was touched before.
static u64 *live;
static bool *seen;

static u64 before(u64 after, const Effect *e) { return (after & ~e->kill) | e->use; }

static void read_function(int first, int last) {
    forget(&values);
    slot_count = origin_count = effect_count = 0;
    for (int i = first; i <= last; i++) {
        Str line = trim(lines[i]);
        const char *a = find(line, S(" = alloca "));
        if (!a || *line.at != '%') continue;
        Str parts = {a + 10, (size_t)(line.at + line.len - a - 10)}, type = next_part(&parts);
        Size size = size_of(type);
        if (!size.bytes || (parts.len && !starts(trim(parts), S("align ")))) continue;
        u64 grain = rounded(size.bytes / 64 + (size.bytes % 64 != 0), 8);
        PUSH(origins, origin_count, origin_cap, (Origin){slot_count, 0, -1, false});
        *look(&values, name_at(line), true) = origin_count - 1;
        const char *align = find(parts, S("align "));
        if (align && number((Str){align + 6, 8}) > size.align) size.align = number((Str){align + 6, 8});
        PUSH(slots, slot_count, slot_cap, (Slot){name_at(line), type, size, grain, i, 0, -1, false, false});
    }
    if (!slot_count) return;
    for (bool news = true; news;) {
        news = false;
        for (int i = first; i <= last; i++) if (lines[i].len && *lines[i].at == ' ') read_line(i, false, &news);
    }
    bool none = false;
    for (int b = 0; b < block_count; b++) {
        blocks[b].effect = effect_count;
        for (int i = blocks[b].first; i <= blocks[b].last; i++) if (lines[i].len && *lines[i].at == ' ') read_line(i, true, &none);
        blocks[b].effects = effect_count - blocks[b].effect;
    }
    free(live);
    free(seen);
    live = room((size_t)block_count * slot_count, sizeof(u64));
    seen = room((size_t)block_count * slot_count, sizeof(bool));
    u64 *now = room(slot_count, sizeof(u64));
    for (bool news = true; news;) {
        news = false;
        for (int b = block_count - 1; b >= 0; b--) {
            for (int s = 0; s < slot_count; s++) now[s] = 0;
            // what the next blocks read on entry
            for (int n = 0; n < blocks[b].more_count; n++) {
                Block *to = &blocks[blocks[b].more[n]];
                u64 *entry = &live[(size_t)(to - blocks) * slot_count];
                for (int s = 0; s < slot_count; s++) now[s] |= entry[s];
            }
            for (int e = blocks[b].effect + blocks[b].effects - 1; e >= blocks[b].effect; e--) now[effects[e].slot] = before(now[effects[e].slot], &effects[e]);
            for (int s = 0; s < slot_count; s++) {
                u64 *old = &live[(size_t)b * slot_count + s];
                news |= *old != now[s];
                *old = now[s];
            }
        }
    }
    for (bool news = true; news;) {
        news = false;
        for (int b = 0; b < block_count; b++) {
            for (int s = 0; s < slot_count; s++) now[s] = seen[(size_t)b * slot_count + s];
            for (int e = blocks[b].effect; e < blocks[b].effect + blocks[b].effects; e++) if (effects[e].touch) now[effects[e].slot] = 1;
            for (int n = 0; n < blocks[b].more_count; n++) for (int s = 0; s < slot_count; s++) {
                bool *to = &seen[(size_t)blocks[b].more[n] * slot_count + s];
                if (now[s] && !*to) *to = news = true;
            }
        }
    }
    free(now);
}

// Fills `now` with what is read after block b.
static void after_block(int b, u64 *now) {
    for (int s = 0; s < slot_count; s++) now[s] = 0;
    for (int n = 0; n < blocks[b].more_count; n++) for (int s = 0; s < slot_count; s++) now[s] |= live[(size_t)blocks[b].more[n] * slot_count + s];
}

// ---- slots: constant texts

typedef struct { Str words[3]; } Constant;

static Constant *constants;
static int constant_count, constant_cap;

static int constant_of(const Str words[3]) {
    for (int i = 0; i < constant_count; i++) if (same(constants[i].words[0], words[0]) && same(constants[i].words[1], words[1]) && same(constants[i].words[2], words[2])) return i;
    PUSH(constants, constant_count, constant_cap, (Constant){{words[0], words[1], words[2]}});
    return constant_count - 1;
}

// The constant words that `store` puts into a slot from word `at` on; anything else empties the words it covers.
static void remember(Str words[3], Str store, int64_t at) {
    Str parts = skip(store, 6), what = next_part(&parts), type = type_at(what), value = trim(skip(what, type.len));
    u64 bytes = size_of(type).bytes;
    for (int w = 0; w < 3; w++) if (at < 0 || (w * 8 < at + (int64_t)bytes && w * 8 + 8 > at)) words[w] = (Str){0, 0};
    if (at < 0 || at % 8 || at + bytes > 24) return;
    if ((same(type, S("ptr")) && (*value.at == '@' || same(value, S("null")))) || (same(type, S("i64")) && !has(value, S("%")) && !has(value, S("(")))) {
        words[at / 8] = what;
    } else if (same(type, S("<2 x i64>")) && *value.at == '<') {
        Str inside = {value.at + 1, value.len - 2};
        words[at / 8] = next_part(&inside);
        words[at / 8 + 1] = trim(inside);
    }
}

// Calls that only read a constant text built on the stack get the address of a constant instead.
static bool lift_constants(void) {
    bool any = false;
    Str (*known)[3] = room(slot_count, sizeof *known);
    for (int b = 0; b < block_count; b++) {
        memset(known, 0, slot_count * sizeof *known);
        int e = blocks[b].effect, end = e + blocks[b].effects;
        while (e < end) {
            int i = effects[e].line, stop = e;
            while (stop < end && effects[stop].line == i) stop++;
            Str line = trim(lines[i]);
            Call c;
            if (starts(line, S("store ")) && stop == e + 1) {
                Str parts = skip(line, 6);
                next_part(&parts);
                int from = origins_of(value_in(next_part(&parts)));
                if (slots[effects[e].slot].size.bytes == 24) remember(known[effects[e].slot], line, sure(from) ? origins[from].at : -1);
            } else if (has(line, S("call ")) && !has(line, S("@llvm.")) && call_of(line, &c)) {
                Str room = known[effects[e].slot][2];
                if (starts(c.callee, S("@__blood_drop_t_Str_")) && sure(origins_of(value_in(c.args))) && starts(room, S("i64 ")) && (room.at[4] == '-' || same(room, S("i64 0")))) {
                    lines[i] = (Str){"", 0};  // a constant text owns nothing
                    any = true;
                    e = stop;
                    continue;
                }
                Str want = signature(c.callee), args = c.args;
                char *changed = 0;
                size_t used = 0;
                while (args.len) {
                    Str arg = next_part(&args), param = next_part(&want), v = value_in(arg);
                    int from = origins_of(v), s = from >= 0 ? origins[from].slot : -1;
                    Param p = param_of(param);
                    if (s < 0 || !same(v, slots[s].name) || p.keeps || p.returns || !p.reads) continue;
                    if (!known[s][0].len || !known[s][1].len || !known[s][2].len) continue;
                    char *next = print("%s%.*s@typ0.text.%d", changed ? changed : "", (int)(v.at - lines[i].at - used), lines[i].at + used, constant_of(known[s]));
                    free(changed);
                    changed = next;
                    used = v.at + v.len - lines[i].at;
                }
                if (changed) {
                    lines[i] = text_from(print("%s%.*s", changed, (int)(lines[i].len - used), lines[i].at + used));
                    any = true;
                }
                // whatever a call may write is no longer known
                args = c.args;
                want = signature(c.callee);
                while (args.len) {
                    Str arg = next_part(&args), param = next_part(&want);
                    for (int from = origins_of(value_in(arg)); from >= 0; from = origins[from].next) if (!param_of(param).reads) memset(known[origins[from].slot], 0, sizeof *known);
                }
            } else if (!has(line, S(" = load "))) {
                for (int k = e; k < stop; k++) memset(known[effects[k].slot], 0, sizeof *known);
            }
            e = stop;
        }
    }
    free(known);
    return any;
}

// Stores to bytes nobody reads afterwards.
static bool drop_stores(void) {
    bool any = false;
    u64 *now = room(slot_count, sizeof(u64));
    for (int b = 0; b < block_count; b++) {
        after_block(b, now);
        for (int e = blocks[b].effect + blocks[b].effects - 1; e >= blocks[b].effect; e--) {
            Effect *x = &effects[e];
            bool single = (e == 0 || effects[e - 1].line != x->line) && (e + 1 == effect_count || effects[e + 1].line != x->line);
            Str line = trim(lines[x->line]);
            if (single && !slots[x->slot].escaped && x->kill && !(now[x->slot] & x->kill) && starts(line, S("store ")) && !has(line, S("volatile")) && !has(line, S("atomic"))) {
                Str parts = skip(line, 6);
                Str what = next_part(&parts);
                u64 covered = bytes_mask(&slots[x->slot], origins[origins_of(value_in(next_part(&parts)))].at, size_of(type_at(what)).bytes, false);
                if (!(now[x->slot] & covered)) {
                    lines[x->line] = (Str){"", 0};
                    any = true;
                    continue;
                }
            }
            now[x->slot] = before(now[x->slot], x);
        }
    }
    free(now);
    return any;
}

// ---- slots: copies

static bool is_copy(Str line) { return has(line, S("@llvm.memcpy.")) || has(line, S("@llvm.memmove.")); }

static Str retain;  // what gives a copy its own block; empty as long as nobody calls typ0_clone
#define CLONE_PARAMS "ptr noalias nonnull writeonly captures(none) initializes((0, 24)) %to, ptr nonnull readonly captures(none) %from"

// `x.clone()` of a str is a copy of its three words and a call that gives the copy a block of its own: one call can do both.
static void join_clones(int first, int last) {
    for (int i = first; i <= last; i++) {
        Call c, m;
        if (!has(lines[i], S("call ")) || !call_of(lines[i], &c) || !starts(c.callee, S("@__blood_retain_t_Str_"))) continue;
        Str to = value_in(c.args);
        for (int k = i - 1; k >= first && lines[k].len && *lines[k].at == ' '; k--) {
            if (is_copy(lines[k]) && call_of(lines[k], &m)) {
                Str args = m.args, dest = next_part(&args), from = next_part(&args), len = next_part(&args), source = value_in(from);
                if (!source.len) source = next_name(&from, '@');
                if (!same(value_in(dest), to) || !same(len, S("i64 24")) || !source.len) break;
                lines[i] = text_from(print("  call fastcc void @typ0_clone(ptr %.*s, ptr %.*s)", (int)to.len, to.at, (int)source.len, source.at));
                lines[k] = (Str){"", 0};
                retain = c.callee;
                break;
            }
            if (has(lines[k], S("call ")) || has(lines[k], S("store "))) break;
        }
    }
}

// ---- slots: sharing

#define BIT(set, i) ((set)[(i) / 64] >> ((i) % 64) & 1)
#define ADD(set, i) ((set)[(i) / 64] |= 1ull << ((i) % 64))

static int row;       // words per set of slots
static u64 *clashes;  // row s: the slots in use at the same time as s

static void clash_all(const u64 *set, const u64 *with) {
    for (int s = 0; s < slot_count; s++) if (BIT(set, s)) for (int w = 0; w < row; w++) clashes[s * row + w] |= with[w];
}


static void find_clashes(void) {
    row = slot_count / 64 + 1;
    free(clashes);
    clashes = room((size_t)slot_count * row, sizeof(u64));
    u64 *now = room(slot_count, sizeof(u64)), *used = room(row, sizeof(u64)), *here = room(row, sizeof(u64));
    int *first = room(slot_count, sizeof(int));
    for (int b = 0; b < block_count; b++) {
        after_block(b, now);
        for (int s = 0; s < slot_count; s++) first[s] = seen[(size_t)b * slot_count + s] ? -1 : line_count;
        for (int e = blocks[b].effect; e < blocks[b].effect + blocks[b].effects; e++) if (effects[e].touch && effects[e].line < first[effects[e].slot]) first[effects[e].slot] = effects[e].line;
        int e = blocks[b].effect + blocks[b].effects;
        for (;;) {
            // behind the instruction in front of `e`, or at the start of the block
            int line = e > blocks[b].effect ? effects[e - 1].line : -1, stop = e;
            memset(used, 0, row * sizeof(u64));
            memset(here, 0, row * sizeof(u64));
            for (int s = 0; s < slot_count; s++) if ((now[s] || slots[s].escaped) && first[s] <= line) ADD(used, s);
            clash_all(used, used);
            if (line < 0) break;
            while (stop > blocks[b].effect && effects[stop - 1].line == line) stop--;
            // a copy may go to where it comes from, all others need their slots apart
            bool copy = is_copy(lines[line]) && e - stop == 2 && effects[stop].kill == all_of(&slots[effects[stop].slot]) && slots[effects[stop].slot].size.bytes == slots[effects[stop + 1].slot].size.bytes;
            for (int k = stop; k < e; k++) if (effects[k].touch) ADD(here, effects[k].slot);
            for (int k = stop; k < e; k++) {
                if (!effects[k].touch) continue;
                int s = effects[k].slot;
                for (int w = 0; w < row; w++) clashes[s * row + w] |= used[w] | (copy ? 0 : here[w]);
                for (int o = 0; o < slot_count; o++) if (BIT(used, o)) ADD(&clashes[o * row], s);
            }
            for (int k = e - 1; k >= stop; k--) now[effects[k].slot] = before(now[effects[k].slot], &effects[k]);
            e = stop;
        }
    }
    free(now);
    free(used);
    free(here);
    free(first);
}

static int home_of(int s) {
    while (slots[s].shares >= 0) s = slots[s].shares;
    return s;
}

static bool join_slots(int a, int b) {
    a = home_of(a);
    b = home_of(b);
    if (a == b) return true;
    if (BIT(&clashes[a * row], b)) return false;
    if (slots[a].size.bytes < slots[b].size.bytes) {
        int c = a;
        a = b;
        b = c;
    }
    slots[b].shares = a;
    slots[a].uses += slots[b].uses;
    slots[a].needed |= slots[b].needed;
    if (slots[b].size.align > slots[a].size.align) slots[a].size.align = slots[b].size.align;
    for (int w = 0; w < row; w++) clashes[a * row + w] |= clashes[b * row + w];
    for (int s = 0; s < slot_count; s++) if (BIT(&clashes[b * row], s)) ADD(&clashes[home_of(s) * row], a);
    return true;
}

static int by_place(const void *x, const void *y) {
    const Slot *a = &slots[*(const int *)x], *b = &slots[*(const int *)y];
    if (a->size.bytes != b->size.bytes) return a->size.bytes < b->size.bytes ? 1 : -1;
    if (a->uses != b->uses) return a->uses < b->uses ? -1 : 1;
    return a->line - b->line;
}

static int *place;

static void share(void) {
    find_clashes();
    for (int e = 0; e + 1 < effect_count; e++) {
        Effect *to = &effects[e], *from = &effects[e + 1];
        if (to->line != from->line || !is_copy(lines[to->line]) || to->slot == from->slot) continue;
        if (slots[to->slot].size.bytes == slots[from->slot].size.bytes && to->kill == all_of(&slots[to->slot])) join_slots(to->slot, from->slot);
    }
    place = realloc(place, (slot_count + 1) * sizeof *place);
    for (int s = 0; s < slot_count; s++) place[s] = s;
    qsort(place, slot_count, sizeof *place, by_place);
    for (int i = 0; i < slot_count; i++) {
        int s = place[i];
        if (slots[s].shares >= 0) continue;
        int best = -1;
        for (int k = 0; k < i; k++) {
            int h = place[k];
            if (slots[h].shares >= 0 || BIT(&clashes[s * row], h)) continue;
            if (best < 0 || slots[h].size.bytes < slots[best].size.bytes) best = h;
        }
        if (best >= 0) join_slots(best, s);
    }
}

// Writes a line with every slot's name replaced by the one it shares. Notes on aliasing would no longer be true.
static void put_shared(Str line) {
    Str cut = line;
    for (const char *bang; (bang = find(cut, S(", !")));) {
        Str note = {bang + 2, (size_t)(line.at + line.len - bang - 2)};
        if (starts(note, S("!noalias ")) || starts(note, S("!alias.scope ")) || starts(note, S("!tbaa"))) {
            const char *next = memchr(note.at, ',', note.len), *end = next ? next : line.at + line.len;
            char *joined = print("%.*s%.*s", (int)(bang - line.at), line.at, (int)(line.at + line.len - end), end);
            line = text_from(joined);
            cut = line;
        } else {
            cut = note;
        }
    }
    const char *from = line.at;
    Str rest = line;
    for (Str n; (n = next_name(&rest, '%')).len;) {
        int head = origins_of(n);
        if (head < 0 || !same(slots[origins[head].slot].name, n)) continue;
        Str home = slots[home_of(origins[head].slot)].name;
        put((Str){from, (size_t)(n.at - from)});
        put(home);
        from = n.at + n.len;
    }
    put((Str){from, (size_t)(line.at + line.len - from)});
    fputc('\n', out);
}

static void put_function(int first, int last) {
    bool placed = false;
    for (int i = first; i <= last; i++) {
        Str line = trim(lines[i]);
        int own = *lines[i].at == ' ' && line.len ? origins_of(name_at(line)) : -1;
        if (own >= 0 && slots[origins[own].slot].line == i) {
            // all of them stand where the first one stood: large ones first, so that the small and busy ones get the near offsets
            for (int k = 0; !placed && k < slot_count; k++) {
                Slot *s = &slots[place[k]];
                if (s->shares < 0 && s->needed) fprintf(out, "  %.*s = alloca %.*s, align %d\n", (int)s->name.len, s->name.at, (int)s->type.len, s->type.at, (int)s->size.align);
            }
            placed = true;
            continue;
        }
        Call c;
        if (has(line, S("@llvm.lifetime.")) && call_of(line, &c) && origins_of(value_in(c.args)) >= 0) continue;
        if (starts(line, S("%")) && has(line, S(" = getelementptr "))) {
            int o = origins_of(name_at(line));
            bool idle = o >= 0;
            for (; o >= 0; o = origins[o].next) idle &= !slots[home_of(origins[o].slot)].needed;
            if (idle) continue;
        }
        if (is_copy(line) && call_of(line, &c)) {
            Str args = c.args;
            int to = origins_of(value_in(next_part(&args))), from = origins_of(value_in(next_part(&args)));
            if (sure(to) && sure(from) && origins[to].at >= 0 && origins[to].at == origins[from].at
                && home_of(origins[to].slot) == home_of(origins[from].slot)) continue;
        }
        put_shared(lines[i]);
    }
}

static void share_slots(void) {
    for (int i = 0; i < line_count; i++) {
        Head h;
        if (*lines[i].at == '%' && has(lines[i], S(" = type "))) {
            Str name = name_at(lines[i]);
            const char *body = find(lines[i], S(" = type ")) + 8;
            PUSH(bodies, body_count, body_cap, (Str){body, (size_t)(lines[i].at + lines[i].len - body)});
            *look(&types, name, true) = body_count - 1;
        } else if (head_of(lines[i], &h)) {
            PUSH(heads, head_count, head_cap, h);
            *look(&params_of, h.name, true) = head_count - 1;
            if (starts(lines[i], S("define ")) && has(h.name, S("blood$std.rt.slab_"))) die("Blood's own allocator is back: csrc/std.c lacks a function that takes memory", h.name);
        }
    }
    PUSH(heads, head_count, head_cap, (Head){S("@typ0_clone"), S("define void "), S(CLONE_PARAMS)});
    *look(&params_of, S("@typ0_clone"), true) = head_count - 1;
    int before = 0, after = 0;
    for (int i = 0; i < line_count; i++) {
        if (!starts(lines[i], S("define "))) {
            put(lines[i]);
            fputc('\n', out);
            continue;
        }
        int first = i + 1, last = first;
        while (!starts(lines[last + 1], S("}"))) last++;
        join_clones(first, last);
        read_blocks(first, last);
        read_function(first, last);
        for (bool more = slot_count && lift_constants(); more;) {
            read_function(first, last);
            more = drop_stores();
        }
        put(lines[i]);
        fputc('\n', out);
        if (slot_count) {
            read_function(first, last);
            share();
            for (int s = 0; s < slot_count; s++) before++, after += slots[s].shares < 0 && slots[s].needed;
        }
        put_function(first, last);
        i = last;
    }
    for (int i = 0; i < constant_count; i++) {
        Str *w = constants[i].words;
        fprintf(out, "@typ0.text.%d = private unnamed_addr constant { ptr, i64, i64 } { %.*s, %.*s, %.*s }, align 8\n", i, (int)w[0].len, w[0].at, (int)w[1].len, w[1].at, (int)w[2].len, w[2].at);
    }
    if (retain.len) {
        const char *convention = has(heads[*look(&params_of, retain, false)].before, S(" fastcc ")) ? "fastcc " : "";
        fprintf(out, "define internal fastcc void @typ0_clone(%s) minsize optsize noinline nounwind {\n", CLONE_PARAMS);
        fprintf(out, "  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %%to, ptr align 8 %%from, i64 24, i1 false)\n");
        fprintf(out, "  call %svoid %.*s(ptr %%to)\n  ret void\n}\n", convention, (int)retain.len, retain.at);
    }
    fprintf(stderr, "shrink2: %d locals in %d places, %d constant texts\n", before, after, constant_count);
}

// ---- texts: the headers of constant texts are made when the program starts

// A text is an address, a length and a capacity, which is 0 for a constant one. Packed, the addresses and lengths of 1500 of them take 4 KB,
// although they follow from the texts, which lie one after the other with a zero behind each.
typedef struct { Str raw; int at; } Text;  // as the IR writes it, without the zero at the end, and its place among all texts

static Text *texts;
static int text_count, text_cap, *headers, header_count, header_cap;
static int words_size;

// How many bytes stand between the quotes; -1 with a zero among them.
static int plain_length(Str raw) {
    int n = 0;
    for (size_t i = 0; i < raw.len; i++, n++) {
        if (raw.at[i] != '\\') continue;
        if (raw.at[i + 1] == '0' && raw.at[i + 2] == '0') return -1;
        i += 2;
    }
    return n;
}

// The text that a line defines, without the zero at its end.
static bool text_of(Str line, Str *raw) {
    const char *from = starts(line, S("@")) ? find(line, S(" constant [")) : 0;
    if (!from) return false;
    Str rest = skip(line, from + 11 - line.at);
    while (rest.len && isdigit((unsigned char)*rest.at)) rest = skip(rest, 1);
    if (same(rest, S(" x i8] zeroinitializer, align 1"))) return *raw = (Str){line.at, 0}, same((Str){from + 11, (size_t)(rest.at - from - 11)}, S("1"));
    if (!starts(rest, S(" x i8] c\"")) || !starts(skip(rest, rest.len < 10 ? 0 : rest.len - 10), S("\", align 1"))) return false;
    *raw = (Str){rest.at + 9, rest.len - 19};
    if (raw->len >= 3 && !memcmp(raw->at + raw->len - 3, "\\00", 3)) raw->len -= 3;
    return plain_length(*raw) >= 0;
}

static Map raws, by_raw; // from the name of a constant to its line; from a text to its number

static int text_number(Str name, u64 length) {
    int *line = look(&raws, name, false);
    Str raw;
    if (!line || !text_of(lines[*line], &raw) || (u64)plain_length(raw) != length) return -1;
    int *known = look(&by_raw, raw.len ? raw : S("\\"), true);
    if (*known < 0) {
        PUSH(texts, text_count, text_cap, (Text){raw, words_size});
        words_size += length + 1;
        *known = text_count - 1;
    }
    return *known;
}

// The headers that a constant consists of: { ptr, i64, i64 } or <{ ptr, [16 x i8], ... }>. 0 when it is something else.
static int read_headers(Str line, int *into, int most) {
    const char *from = find(line, S(" constant "));
    if (!from) return 0;
    Str rest = trim((Str){from + 10, (size_t)(line.at + line.len - from - 10)}), type = type_at(rest);
    bool packed = starts(type, S("<{ ptr, [16 x i8]")), single = same(type, S("{ ptr, i64, i64 }"));
    if (!packed && !single) return 0;
    Str body = trim(skip(rest, type.len));
    const char *end = find(body, packed ? S(" }>") : S(" }"));
    if (!end || !starts(body, packed ? S("<{ ") : S("{ "))) return 0;
    body = (Str){body.at + (packed ? 3 : 2), (size_t)(end - body.at) - (packed ? 3 : 2)};
    int n = 0;
    while (trim(body).len) {
        Str address = trim(next_part(&body)), length = trim(next_part(&body));
        u64 bytes = 0;
        if (n == most || !starts(address, S("ptr @"))) return 0;
        if (single) {
            if (!same(trim(next_part(&body)), S("i64 0"))) return 0;
            bytes = number(skip(length, 4));
        } else if (starts(length, S("[16 x i8] c\""))) {
            // eight bytes of the length and eight zeros
            Str raw = skip(length, 12);
            u64 all[16];
            for (int i = 0; i < 16; i++) {
                if (*raw.at == '\\') all[i] = strtoul((char[]){raw.at[1], raw.at[2], 0}, 0, 16), raw = skip(raw, 3);
                else all[i] = (unsigned char)*raw.at, raw = skip(raw, 1);
                if (i > 2 && all[i]) return 0;
            }
            bytes = all[0] | all[1] << 8 | all[2] << 16;
        } else if (!same(length, S("[16 x i8] zeroinitializer"))) {
            return 0;
        }
        if ((into[n++] = text_number(skip(address, 4), bytes)) < 0) return 0;
    }
    return n;
}

// A constant text that is added to another needs no length either: the shared function finds the zero behind it.
static Str global_in(Str part) { return next_name(&part, '@'); }

static bool share_push(int i) {
    Call c;
    Str raw;
    if (!has(lines[i], S("call ")) || !(has(lines[i], S(" @typ0_str_push(")) || has(lines[i], S("blood$std.Show_for_str_"))) || !call_of(lines[i], &c)) return false;
    Str args = c.args, to = next_part(&args), from = next_part(&args), length = next_part(&args);
    if (length.len) { // the text to add to, the address and the length
        if (!same(c.callee, S("@typ0_str_push")) || !starts(length, S("i64 ")) || !isdigit((unsigned char)length.at[4])) return false;
    } else {          // a header, and the text to add to
        if (!starts(c.callee, S("@\"blood$std.Show_for_str_"))) return false;
        Str swap = to;
        to = from, from = swap;
        int *line = look(&raws, global_in(from), false);
        if (!line || !starts(lines[*line], S("@typ0.text."))) return false;
        Str parts = lines[*line];
        parts = skip(parts, find(parts, S("} { ")) + 4 - parts.at);
        from = next_part(&parts), length = next_part(&parts);
    }
    Str name = global_in(from);
    int *line = look(&raws, name, false);
    if (!line || !text_of(lines[*line], &raw) || !raw.len || (u64)plain_length(raw) != number(skip(length, 4))) return false;
    int text = text_number(name, number(skip(length, 4)));
    if (text < 0) return false;
    lines[i] = text_from(print("  call fastcc void @typ0_push_text(%.*s, ptr %.*s)", (int)to.len, to.at, (int)name.len, name.at));
    return true;
}

static void put_place(const char *of, int at) { fprintf(out, "getelementptr (i8, ptr @typ0.%s, i64 %d)", of, at); }

static void make_headers(void) {
    enum { MOST = 1000 };
    Map place = {0};  // of the constants that become headers
    int found[MOST], *one = 0, ones = 0, one_cap = 0;
    bool *gone = room(line_count, 1), mac = false;
    for (int i = 0; i < line_count; i++) {
        mac |= starts(lines[i], S("target triple = \"arm64-apple"));
        if (starts(lines[i], S("@"))) *look(&raws, name_at(lines[i]), true) = i;
    }
    int pushes = 0;
    Str push_kind = {"", 0};  // how typ0_str_push is called
    for (int i = 0; i < line_count; i++) {
        Head h;
        if (starts(lines[i], S("define ")) && head_of(lines[i], &h) && same(h.name, S("@typ0_str_push"))) push_kind = has(h.before, S(" fastcc ")) ? S("fastcc ") : push_kind;
        pushes += share_push(i);
    }
    // Headers that only stood for such a text are gone.
    int *uses = room(line_count, sizeof(int));
    for (int i = 0; i < line_count; i++) {
        Str rest = lines[i];
        if (starts(rest, S("@typ0.text."))) continue;
        for (Str n; (n = next_name(&rest, '@')).len;) if (starts(n, S("@typ0.text."))) uses[*look(&raws, n, false)]++;
    }
    for (int i = 0; i < line_count; i++) {
        if (!starts(lines[i], S("@"))) continue;
        if (starts(lines[i], S("@typ0.text.")) && !uses[i]) {
            gone[i] = true;
            continue;
        }
        int n = read_headers(lines[i], found, MOST), at = header_count;
        if (!n) continue;
        // one header serves all that want this text alone
        while (n == 1 && ones <= found[0]) PUSH(one, ones, one_cap, -1);
        if (n == 1 && one[found[0]] >= 0) at = one[found[0]];
        else for (int k = 0; k < n; k++) PUSH(headers, header_count, header_cap, found[k]);
        if (n == 1) one[found[0]] = at;
        *look(&place, name_at(lines[i]), true) = at;
        gone[i] = true;
    }
    if (!header_count) die("no constant texts", (Str){"", 0});
    // The texts lie in the order of their headers, so one that has several headers is there several times.
    words_size = 0;
    for (int i = 0; i < text_count; i++) texts[i].at = -1;
    for (int k = 0; k < header_count; k++) {
        if (texts[headers[k]].at < 0) texts[headers[k]].at = words_size;
        words_size += plain_length(texts[headers[k]].raw) + 1;
    }
    for (int i = 0; i < text_count; i++) if (texts[i].at < 0) texts[i].at = words_size, words_size += plain_length(texts[i].raw) + 1;
    for (int i = 0; i < line_count; i++) {
        Str raw;
        if (gone[i]) continue;
        if (text_of(lines[i], &raw) && has(lines[i], S(" private ")) && look(&by_raw, raw.len ? raw : S("\\"), false)) continue;
        for (Str rest = lines[i], from = rest, n;; from = rest) {
            n = next_name(&rest, '@');
            if (!n.len) { put(from); break; }
            int *header = look(&place, n, false), *line = header ? 0 : look(&raws, n, false), *known = 0;
            if (line && text_of(lines[*line], &raw) && has(lines[*line], S(" private "))) known = look(&by_raw, raw.len ? raw : S("\\"), false);
            put((Str){from.at, (size_t)(n.at - from.at)});
            if (header) put_place("texts", *header * 24);
            else if (known) put_place("words", texts[*known].at);
            else put(n);
        }
        fputc('\n', out);
        if (starts(lines[i], S("define ")) && has(lines[i], S(" @main("))) {
            if (!starts(lines[++i], S("entry:"))) die("main does not start as expected", lines[i]);
            fprintf(out, "entry:\n  call fastcc void @typ0_make_texts()\n");
        }
    }
    fprintf(out, "@typ0.texts = internal global [%d x { ptr, i64, i64 }] zeroinitializer, align 8\n@typ0.words = internal constant [%d x i8] c\"", header_count, words_size);
    int at = 0;
    for (int k = 0; k < header_count + text_count; k++) {
        Text *t = &texts[k < header_count ? headers[k] : k - header_count];
        if (k >= header_count && t->at != at) continue;  // it has a header
        put(t->raw);
        put(S("\\00"));
        at += plain_length(t->raw) + 1;
    }
    if (at != words_size) die("the texts are not where they should be", (Str){"", 0});
    // On macOS a section of its own keeps the linker from taking the texts apart.
    fprintf(out, "\"%s, align 1\n", mac ? ", section \"__TEXT,__texts\"" : "");
    fprintf(out,
        "define internal fastcc void @typ0_make_texts() minsize optsize noinline nounwind {\n"
        "entry:\n  br label %%next\n"
        "next:\n"
        "  %%to = phi ptr [ @typ0.texts, %%entry ], [ %%after, %%next ]\n"
        "  %%from = phi ptr [ @typ0.words, %%entry ], [ %%then, %%next ]\n"
        "  %%size = call i64 @strlen(ptr %%from)\n"
        "  store ptr %%from, ptr %%to, align 8\n"
        "  %%length = getelementptr i8, ptr %%to, i64 8\n"
        "  store i64 %%size, ptr %%length, align 8\n"
        "  %%zero = getelementptr i8, ptr %%from, i64 %%size\n"
        "  %%then = getelementptr i8, ptr %%zero, i64 1\n"
        "  %%after = getelementptr i8, ptr %%to, i64 24\n"
        "  %%end = icmp eq ptr %%after, getelementptr (i8, ptr @typ0.texts, i64 %d)\n"
        "  br i1 %%end, label %%done, label %%next\n"
        "done:\n  ret void\n}\n"
        "define internal fastcc void @typ0_push_text(ptr nonnull %%to, ptr %%text) minsize optsize noinline nounwind {\n"
        "  %%size = call i64 @strlen(ptr %%text)\n"
        "  call %.*svoid @typ0_str_push(ptr %%to, ptr %%text, i64 %%size)\n"
        "  ret void\n}\n", header_count * 24, (int)push_kind.len, push_kind.at);
    fprintf(stderr, "shrink2: %d headers and %d pushes of %d texts, %d bytes\n", header_count, pushes, text_count, words_size);
}

// ---- calls: who saves the registers

// A register saved at the start of a function takes one or two bytes, once; a value that a caller moves out of the way takes more, at each call.
// Not for functions whose address is taken, as their callers would not know, nor for results in more than one register.
enum { MANY_CALLS = 30 };

static void put_convention(Str line, size_t from, size_t name) {
    const char *old = find((Str){line.at + from, name - from}, S("fastcc "));
    if (old) from = old - line.at;
    fprintf(out, "%.*spreserve_mostcc ", (int)from, line.at);
    from += old ? 7 : 0;
    put(skip(line, from));
}

static void keep_registers(void) {
    Map names = {0}, kept = {0};
    int *uses = room(line_count, sizeof(int)), *calls = room(line_count, sizeof(int)), count = 0, changed = 0;
    size_t cap = line_count;
    for (int i = 0; i < line_count; i++) {
        Str rest = lines[i];
        Call c;
        for (Str n; (n = next_name(&rest, '@')).len;) {
            int *place = look(&names, n, true);
            if (*place < 0) *place = count++;
            if (count > (int)cap) die("too many names", n);
            uses[*place]++;
        }
        if (has(lines[i], S("call ")) && call_of(lines[i], &c) && *c.callee.at == '@') calls[*look(&names, c.callee, true)]++;
    }
    for (int i = 0; i < line_count; i++) {
        Head h;
        if (!starts(lines[i], S("define internal ")) || !head_of(lines[i], &h) || !is_scalar(result_of(h.before)) || has(h.before, S("preserve_mostcc "))) continue;
        int place = *look(&names, h.name, true);
        if (calls[place] >= MANY_CALLS && uses[place] == calls[place] + 1) *look(&kept, h.name, true) = 1;
    }
    for (int i = 0; i < line_count; i++) {
        Head h;
        Call c;
        if (starts(lines[i], S("define internal ")) && head_of(lines[i], &h) && look(&kept, h.name, false)) {
            put_convention(lines[i], 16, h.name.at - lines[i].at);
        } else if (has(lines[i], S("call ")) && call_of(lines[i], &c) && look(&kept, c.callee, false)) {
            put_convention(lines[i], find(lines[i], S("call ")) + 5 - lines[i].at, c.callee.at - lines[i].at);
            changed++;
        } else {
            put(lines[i]);
        }
        fputc('\n', out);
    }
    fprintf(stderr, "shrink2: %zu functions keep all registers at %d calls\n", kept.count, changed);
}

int main(int argc, char **argv) {
    if (argc != 4) die("usage: shrink2 std|slots|texts|calls IN.ll OUT.ll", (Str){"", 0});
    read_all(argv[2]);
    out = fopen(argv[3], "wb");
    if (!out) die("cannot write", text_from(argv[3]));
    if (!strcmp(argv[1], "std")) graft_std();
    else if (!strcmp(argv[1], "slots")) share_slots();
    else if (!strcmp(argv[1], "texts")) make_headers();
    else keep_registers();
    return fclose(out) != 0;
}
