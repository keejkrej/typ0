#ifdef __APPLE__  // all of it; on Linux libcurl does everything
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "sys.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dns_sd.h>
#include <spawn.h>
extern char **environ;

// Connections without libcurl, which brings 300 libraries and 8 MB along, most of it for getaddrinfo. Names come from the system's resolver
// daemon, which getaddrinfo asks as well (VPN, split DNS, /etc/hosts), and TLS from the LibreSSL of macOS. Nothing here blocks: sys_wait
// watches the sockets, and src/wire.blood speaks HTTP over them. Whatever this cannot do ends in -2, and libcurl gets the request.
//
// macOS has libssl.48 without a header. The number is its ABI, which Apple keeps for its own tools (curl, nc, openssl); a program that asks
// for the library without a number is ended. The declarations are those of OpenSSL 1.1. Without the file or any of the functions: -2.

enum { NOBODY, DIALING, SHAKING, JUDGING, OPEN, LOST };
enum { WIRES = 512, ADDRESSES = 8, DIAL_MS = 15000, SILENT_MS = 300000, IDLE_MS = 60000, NEXT_MS = 250, SIX_MS = 50, UNZIP_MAX = 64 << 20,
       TURN = 4 << 20 };  // so much may one wire bring between two looks at the keys and the clock

typedef struct Wire {
    uint8_t stage, held, how, reused;
    uint8_t in, ended;  // there may be something to read; the other side has closed
    uint8_t known;      // of which family all addresses are here: 1 IPv4, 2 IPv6
    uint8_t six;        // the last address tried was one of IPv6
    uint8_t started, blocked, deaf, count;  // deaf: the resolver itself failed
    int8_t fault;
    uint16_t port;
    int fd, error, turn;  // turn: the bytes since the last such look
    int tries[ADDRESSES];  // for each address the socket on its way there, -1 before, -2 when it failed
    struct sockaddr_in6 to[ADDRESSES];
    uint64_t due, pace;  // when the patience ends, when the next address may be tried
    uint64_t naps;       // how long the computer had slept when it was last used
    DNSServiceRef names;
    void *tls;
    struct Unzip *zip;
    struct Verdict *verdict;  // what the chain waits for
    int8_t trusted;           // the verdict: 1 yes, -1 no
    char host[256], why[120];
} Wire;
static Wire *g_wires[WIRES];  // made when first needed, then they stay: an event may still name one
static int g_top;             // one more than the highest that was ever used
static char g_detour[120];    // why the last request that went to libcurl did so; never the name of a host

static void detour(const char *why) { snprintf(g_detour, sizeof(g_detour), "%s", why); }

static void lose(Wire *w, int fault, const char *why);
static void judged(Wire *w);

// ---- TLS
typedef struct Any Any;  // the types of the library stay opaque
static struct {
    const Any *(*method)(void);
    Any *(*context)(const Any *);
    long (*context_ctrl)(Any *, int, long, void *);
    int (*lowest)(Any *, uint16_t);
    int (*ciphers)(Any *, const char *);
    void (*check)(Any *, int, void *);
    void (*check_with)(Any *, int (*)(Any *, void *), void *);
    Any *(*make)(Any *);
    void (*free)(Any *);
    int (*set_fd)(Any *, int);
    long (*ctrl)(Any *, int, long, void *);
    int (*offer)(Any *, const uint8_t *, unsigned);
    void (*chosen)(const Any *, const uint8_t **, unsigned *);
    Any *(*param)(Any *);
    int (*connect)(Any *);
    int (*read)(Any *, void *, int);
    int (*write)(Any *, const void *, int);
    int (*error)(const Any *, int);
    long (*verified)(const Any *);
    Any *(*certificate)(const Any *);
    void (*flags)(Any *, unsigned);
    int (*name)(Any *, const char *, size_t);
    int (*address)(Any *, const char *);
    int (*verify)(Any *);
    Any *(*chain)(Any *);
    Any *(*store)(Any *);
    int (*issuer)(Any **, Any *, Any *);
    int (*add)(Any *, Any *);
    Any *(*issuer_name)(const Any *);
    int (*encode)(const Any *, uint8_t **);
    Any *(*decode)(Any **, const uint8_t **, long);
    int (*bytes)(const Any *, uint8_t **);
    void (*drop)(Any *);
    const char *(*reason)(long);
    int (*size)(const Any *);
    Any *(*at)(const Any *, int);
    void (*forget)(void);
    unsigned long (*last)(void);
    const char *(*text)(unsigned long);
    Any *(*source)(const Any *);
    void (*watch)(Any *, long (*)(Any *, int, const char *, int, long, long));
} ssl;
// Their names, in the same order.
static const char ssl_names[] =
    "TLS_client_method\0SSL_CTX_new\0SSL_CTX_ctrl\0SSL_CTX_set_min_proto_version\0SSL_CTX_set_cipher_list\0SSL_CTX_set_verify\0"
    "SSL_CTX_set_cert_verify_callback\0SSL_new\0SSL_free\0SSL_set_fd\0SSL_ctrl\0SSL_set_alpn_protos\0SSL_get0_alpn_selected\0SSL_get0_param\0"
    "SSL_connect\0SSL_read\0SSL_write\0SSL_get_error\0SSL_get_verify_result\0SSL_get_peer_certificate\0X509_VERIFY_PARAM_set_hostflags\0"
    "X509_VERIFY_PARAM_set1_host\0X509_VERIFY_PARAM_set1_ip_asc\0X509_verify_cert\0X509_STORE_CTX_get0_untrusted\0X509_STORE_CTX_get0_store\0"
    "X509_STORE_CTX_get1_issuer\0X509_STORE_add_cert\0X509_get_issuer_name\0i2d_X509_NAME\0d2i_X509\0i2d_X509\0X509_free\0"
    "X509_verify_cert_error_string\0sk_num\0sk_value\0ERR_clear_error\0ERR_get_error\0"
    "ERR_reason_error_string\0SSL_get_rbio\0BIO_set_callback\0";
enum { WANT_READ = 2, WANT_WRITE = 3, GOODBYE = 6, NEW_VERSION = 0x0303, PEER = 1, MODE = 33, HOST_NAME = 55, WITHOUT = 77 };
enum { STRICT = 4 | 32 };  // no star for a part of a word, and no name from the subject when the list of names has none
enum { UNSAFE = 4 };  // servers that let somebody else begin a connection and hand it over (RFC 5746), which newer versions refuse as well
enum { MODES = 1 | 2 | 16 };  // a write may take a part, go on from elsewhere, and an idle connection keeps no buffers
static const char ROOTS[] = "/etc/ssl/cert.pem";
static Any *g_tls;

// LibreSSL reads over some things that a server can send without end and without a certificate, and does not come back while more arrives: no key
// and no clock would be seen. No honest record takes this many reads of the socket in one call.
enum { READS = 1000, READING = 2 };
static int g_reads;
static long count_reads(Any *from, int what, const char *to, int size, long unused, long result) {
    (void)from; (void)to; (void)size; (void)unused;
    return what == READING && ++g_reads > READS ? -1 : result;
}
// Before every call of the library that reads or writes.
static void begin(void) {
    g_reads = 0;
    ssl.forget();
}
static struct { char host[256], why[120]; } g_refused[4];  // whose TLS failed here: libcurl asks the keychain, which knows the roots of a company

// ---- the verdict of macOS
// LibreSSL and its file do not know everything: certificates that were revoked or are in no public log, roots that Apple, a company or the user
// no longer trusts. /usr/bin/security asks trustd, as libcurl does, in 7 ms and in a process of its own. Only when both say yes the first byte
// of a request leaves. A yes counts for this process, this host and exactly this chain, for an hour.
//
// It reads the certificates from pipes, so that there is no file to swap or to forget. Nothing of what the server sends gets into the command
// line; the host is there, and must not start with a hyphen: after `-n -x` it would check no name at all.
static const char JUDGE[] = "/usr/bin/security";
enum { VERDICTS = 8, CHAIN = 8, CHAIN_MAX = 16000, JUDGE_MS = 3000, YES_MS = 3600000 };
enum { ASKED = 1, YES, LATE };  // LATE: nobody waits for it any more, but its process has not ended
typedef struct Verdict {
    int state;
    pid_t pid;
    uint64_t due;  // when the patience, or the yes, ends
    size_t size;
    uint8_t *chain;  // the certificates as they came, one after the other
    char host[256];
} Verdict;
static Verdict g_verdicts[VERDICTS];

static pid_t start_judge(const char *host, const uint8_t *chain, const int *sizes, int n) {
    static char paths[CHAIN][16];
    const char *argv[8 + 2 * CHAIN] = {"security", "verify-cert", "-q", "-p", "ssl", "-n", host};
    char *env[] = {NULL, NULL};
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t files;
    sigset_t all;
    pid_t pid = 0;
    int ends[CHAIN][2], made = 0, bad = 0;
    for (char **e = environ; *e; e++) if (!strncmp(*e, "HOME=", 5)) env[0] = *e;
    sigfillset(&all);
    if (posix_spawnattr_init(&attr)) return 0;
    if (posix_spawn_file_actions_init(&files)) { posix_spawnattr_destroy(&attr); return 0; }
    for (; made < n && !bad; made++) {
        if (pipe(ends[made])) { bad = 1; break; }
        // What does not fit into the pipe at once would wait for a reader that is not there yet.
        fcntl(ends[made][1], F_SETFL, O_NONBLOCK);
        fcntl(ends[made][1], F_SETNOSIGPIPE, 1);
        bad |= write(ends[made][1], chain, (size_t)sizes[made]) != sizes[made];
        bad |= posix_spawn_file_actions_addinherit_np(&files, ends[made][0]);
        chain += sizes[made];
        snprintf(paths[made], sizeof(paths[made]), "/dev/fd/%d", ends[made][0]);
        argv[7 + 2 * made] = "-c";
        argv[8 + 2 * made] = paths[made];
    }
    for (int fd = 0; fd < 3; fd++) bad |= posix_spawn_file_actions_addopen(&files, fd, "/dev/null", O_RDWR, 0);
    for (int i = 0; i < made; i++) close(ends[i][1]);
    bad |= posix_spawnattr_setsigdefault(&attr, &all);
    // Of the open files it gets only the ones named here. In a group of its own no Ctrl+C reaches it.
    bad |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    if (bad || posix_spawn(&pid, JUDGE, &files, &attr, (char **)argv, env)) pid = 0;
    for (int i = 0; i < made; i++) close(ends[i][0]);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    return pid;
}
static void settle(Verdict *v, int yes);
// Has macOS look at this chain, or remembers what it said. 0 when it cannot be asked.
static int judge(Wire *w, Any *chain) {
    int sizes[CHAIN], n = ssl.size(chain);
    size_t size = 0;
    uint64_t now = sys_now_ms();
    Verdict *room = NULL;
    if (*w->host == '-') return 0;
    for (int i = 0; i < n; i++) size += (size_t)(sizes[i] = ssl.bytes(ssl.at(chain, i), NULL));
    uint8_t *all = malloc(size), *to = all;
    if (!all) return 0;
    for (int i = 0; i < n; i++) ssl.bytes(ssl.at(chain, i), &to);
    for (Verdict *v = g_verdicts; v < g_verdicts + VERDICTS; v++) {
        if (v->state == YES && now >= v->due) v->state = NOBODY;
        if ((v->state == ASKED || v->state == YES) && v->size == size && !strcmp(v->host, w->host) && !memcmp(v->chain, all, size)) {
            free(all);
            if (v->state == YES) w->trusted = 1; else w->verdict = v;
            return 1;
        }
        if (v->state == NOBODY || (v->state == YES && (!room || (room->state == YES && v->due < room->due)))) if (!room || room->state) room = v;
    }
    pid_t pid = room ? start_judge(w->host, all, sizes, n) : 0;
    if (!pid) { free(all); return 0; }
    free(room->chain);
    *room = (Verdict){ASKED, pid, now + JUDGE_MS, size, all, {0}};
    memcpy(room->host, w->host, sizeof(room->host));
    w->verdict = room;
    // Its end comes as an event. When it was faster than this, its status is still there: nobody has waited for a child since.
    int status = 1;
    if (sys_net_watch_child(pid, room)) { while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} sys_wire_judged(room, status); }
    return 1;
}

// ---- TLS, continued
static Wire *g_shaking;  // whose chain the library asks about; nobody's when a server wants to start over with another one
// Of the 128 roots in the file only those join the store that issued something in the chain of this server: as objects of the library all of them
// would be 1.2 MB. Nothing is trusted that is not in the file, and the check itself is the library's own.
static int check_chain(Any *check, void *unused) {
    uint8_t names[CHAIN][512], root[8192];
    char line[256];
    int sizes[CHAIN] = {0}, inside = 0;
    unsigned bits = 0, count = 0;
    size_t have = 0;
    (void)unused;
    Any *chain = ssl.chain(check), *known = NULL;
    int links = chain ? ssl.size(chain) : 0;
    if (links < 1 || links > CHAIN) return 0;
    // Nobody has vouched for them yet, and LibreSSL before 4.4 copies the name of the issuer for each of certain entries of a certificate:
    // one of 92 KB took 2 GB and 13 s. What is larger than any honest chain is libcurl's.
    for (int i = 0; i < links; i++) {
        int size = ssl.bytes(ssl.at(chain, i), NULL);
        if (size < 1 || (have += (size_t)size) > CHAIN_MAX) return 0;
    }
    FILE *file = ssl.issuer(&known, check, ssl.at(chain, links - 1)) == 1 ? NULL : fopen(ROOTS, "r");
    if (known) ssl.drop(known);
    for (int i = 0; file && i < links; i++) {
        Any *name = ssl.issuer_name(ssl.at(chain, i));
        uint8_t *to = names[i];
        int size = ssl.encode(name, NULL);
        if (size > 0 && size <= (int)sizeof(names[i])) sizes[i] = ssl.encode(name, &to);
    }
    while (file && fgets(line, sizeof(line), file)) {
        if (!strncmp(line, "-----BEGIN CERT", 15)) { inside = 1; count = 0; have = 0; continue; }
        if (inside && *line == '-') {
            inside = 0;
            for (int i = 0; i < links; i++) {
                const uint8_t *from = root;
                if (!sizes[i] || !memmem(root, have, names[i], (size_t)sizes[i])) continue;
                Any *one = ssl.decode(NULL, &from, (long)have);
                if (one) { ssl.add(ssl.store(check), one); ssl.drop(one); }
                break;
            }
        }
        for (const char *c = line; inside && *c; c++) {
            int digit = *c >= 'A' && *c <= 'Z' ? *c - 'A' : *c >= 'a' && *c <= 'z' ? *c - 'a' + 26 : *c >= '0' && *c <= '9' ? *c - '0' + 52
                : *c == '+' ? 62 : *c == '/' ? 63 : -1;
            if (digit < 0) continue;
            bits = bits << 6 | (unsigned)digit;
            count += 6;
            if (count < 8) continue;
            count -= 8;
            if (have < sizeof(root)) root[have++] = (uint8_t)(bits >> count);
        }
    }
    if (file) fclose(file);
    ssl.forget();
    // The rest of the handshake goes on while macOS looks.
    return ssl.verify(check) == 1 && g_shaking && judge(g_shaking, chain);
}
static int tls_ready(void) {
    static int state;
    if (state) return state > 0;
    state = -1;
    void *file = dlopen("/usr/lib/libssl.48.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!file || !sys_names(file, ssl_names, &ssl)) return 0;
    g_tls = ssl.context(ssl.method());
    // An older server is libcurl's: these are the ciphers of TLS 1.2 without known weakness, those of 1.3 are always there.
    if (!g_tls || !ssl.lowest(g_tls, NEW_VERSION) || !ssl.ciphers(g_tls, "TLSv1.2+AEAD+ECDHE")) return 0;
    ssl.context_ctrl(g_tls, MODE, MODES, NULL);
    ssl.context_ctrl(g_tls, WITHOUT, UNSAFE, NULL);
    ssl.check(g_tls, PEER, NULL);
    ssl.check_with(g_tls, check_chain, NULL);
    state = 1;
    return 1;
}
static int refused(const char *host) {
    for (int i = 0; i < 4; i++) if (!strcmp(g_refused[i].host, host)) { detour(g_refused[i].why); return 1; }
    return 0;
}
static void refuse(Wire *w, const char *why) {
    static unsigned next;
    lose(w, -2, why);
    if (refused(w->host)) return;
    memcpy(g_refused[next % 4].host, w->host, sizeof(w->host));
    memcpy(g_refused[next++ % 4].why, w->why, sizeof(w->why));
}
// Tells it to all that wait for it. One that still shakes hands is in the middle of a call of the library, and learns it at the end of that.
static void settle(Verdict *v, int yes) {
    for (int i = 0; i < g_top; i++) {
        Wire *w = g_wires[i];
        if (w->verdict != v) continue;
        w->verdict = NULL;
        w->trusted = yes ? 1 : -1;
        if (w->stage == JUDGING) judged(w);
    }
}
void sys_wire_judged(void *of, int status) {
    Verdict *v = of;
    int yes = v->state == ASKED && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    waitpid(v->pid, NULL, WNOHANG);
    v->state = yes ? YES : NOBODY;
    v->due = sys_now_ms() + YES_MS;
    settle(v, yes);
}

// ---- the end of a wire
static void no_unzip(Wire *w);
static void hang_up(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}
static void stop_dialing(Wire *w) {
    if (w->names) DNSServiceRefDeallocate(w->names);
    w->names = NULL;
    for (int i = 0; i < w->count; i++) hang_up(&w->tries[i]);
}
static void drop(Wire *w) {
    stop_dialing(w);
    if (w->tls) ssl.free(w->tls);
    no_unzip(w);
    w->tls = NULL;
    w->verdict = NULL;
    hang_up(&w->fd);
    w->stage = NOBODY;
}
static void lose(Wire *w, int fault, const char *why) {
    snprintf(w->why, sizeof(w->why), "%s", why ? why : "The connection failed");
    drop(w);
    if (fault == -2) detour(w->why);
    if (!w->held) return;
    w->stage = LOST;
    w->fault = (int8_t)fault;
}

// ---- opening one
// How long the computer has slept since it started: one clock goes on meanwhile, the other does not.
static uint64_t naps(void) {
    uint64_t awake = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - awake) / 1000000;
}
static void ready(Wire *w) {
    w->naps = naps();
    w->stage = OPEN;
    w->in = 1;
    w->due = sys_now_ms() + (w->held ? SILENT_MS : IDLE_MS);
}
// The handshake is done. The connection opens when macOS trusts the chain too.
static void judged(Wire *w) {
    w->stage = JUDGING;
    if (w->trusted > 0) ready(w); else if (w->trusted < 0 || !w->verdict) refuse(w, "macOS does not trust the certificate");
}
static void shake(Wire *w) {
    begin();
    g_shaking = w;
    int r = ssl.connect(w->tls);
    g_shaking = NULL;
    if (r != 1) {
        int e = ssl.error(w->tls, r);
        if (e == WANT_READ) return;
        if (e == WANT_WRITE) { sys_net_watch(w->fd, w, 1); return; }
        long bad = ssl.verified(w->tls);
        unsigned long last = ssl.last();
        if (bad || last) refuse(w, bad ? ssl.reason(bad) : ssl.text(last));
        else lose(w, -2, "The server hung up during the TLS handshake");
        return;
    }
    const uint8_t *spoken = NULL;
    unsigned n = 0;
    Any *certificate = ssl.certificate(w->tls);
    ssl.chosen(w->tls, &spoken, &n);
    int good = certificate && !ssl.verified(w->tls) && (!n || (n == 8 && !memcmp(spoken, "http/1.1", 8)));
    if (certificate) ssl.drop(certificate);
    if (!good) refuse(w, "The server cannot be verified"); else judged(w);
}
static void connected(Wire *w, int fd) {
    stop_dialing(w);
    w->fd = fd;
    sys_net_watch(fd, w, 0);
    if (w->how & SYS_WIRE_TLS) {
        struct in6_addr number;
        Any *param = NULL;
        int named = !inet_pton(AF_INET, w->host, &number) && !inet_pton(AF_INET6, w->host, &number);
        w->stage = SHAKING;
        w->tls = ssl.make(g_tls);
        if (w->tls) param = ssl.param(w->tls);
        if (param) ssl.flags(param, STRICT);
        // Without the name in place nothing would be checked against it.
        if (!param || !(named ? ssl.name(param, w->host, 0) : ssl.address(param, w->host)) || (named && !ssl.ctrl(w->tls, HOST_NAME, 0, w->host)) ||
            ssl.offer(w->tls, (const uint8_t *)"\x08http/1.1", 9) || !ssl.set_fd(w->tls, fd)) {
            lose(w, -2, "TLS could not be set up");
            return;
        }
        ssl.watch(ssl.source(w->tls), count_reads);
        shake(w);
        return;
    }
    ready(w);
}
static int start(Wire *w, int i, uint64_t now) {
    const struct sockaddr *to = (const struct sockaddr *)&w->to[i];
    int v6 = to->sa_family == AF_INET6, on = 1, idle = 20, between = 5;
    w->started = 1;
    w->six = (uint8_t)v6;
    w->tries[i] = -2;
    w->pace = now;
    socklen_t len = v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    if ((w->how & SYS_WIRE_FAR) && sys_net_local(to, len)) { w->blocked = 1; return 0; }
    int fd = socket(to->sa_family, SOCK_STREAM, 0);
    if (fd < 0) { w->error = errno; return 0; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fd = sys_spare_low(fd);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &between, sizeof(between));
    // Where the way there is gone, after sleep or with another network, what was sent is never confirmed. The system would try for minutes.
    setsockopt(fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    if (connect(fd, to, len) && errno != EINPROGRESS) { w->error = errno; close(fd); return 0; }
    w->tries[i] = fd;
    w->pace = now + NEXT_MS;
    sys_net_watch(fd, w, 1);
    return 1;
}
// The next address in turn, one of IPv6 first, then the families alternate. -1 when all have had theirs.
static int next_address(const Wire *w) {
    int other = -1;
    for (int i = 0; i < w->count; i++) {
        if (w->tries[i] != -1) continue;
        if ((w->to[i].sin6_family == AF_INET6) != w->six) return i;
        if (other < 0) other = i;
    }
    return other;
}
static void dial(Wire *w) {
    uint64_t now = sys_now_ms();
    for (;;) {
        int flying = 0;
        for (int i = 0; i < w->count; i++) {
            int fd = w->tries[i], error = 0;
            socklen_t len = sizeof(error);
            if (fd < 0) continue;
            if (poll(&(struct pollfd){fd, POLLOUT, 0}, 1, 0) < 1) { flying = 1; continue; }
            if (!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) && !error) {
                w->tries[i] = -2;
                connected(w, fd);
                return;
            }
            w->error = error;
            hang_up(&w->tries[i]);
            w->tries[i] = -2;
            w->pace = now;  // the next one need not wait
        }
        int i = next_address(w);
        if (i >= 0 && now >= w->pace) { start(w, i, now); continue; }
        if (i >= 0 || flying || w->known != 3) return;
        if (w->error) lose(w, w->error == ECONNREFUSED || w->error == ETIMEDOUT ? -1 : -2, strerror(w->error));
        else lose(w, w->deaf ? -2 : -1, w->blocked ? "it leads to a local address" : "Could not resolve the name of the host");
        return;
    }
}
static void add_address(Wire *w, const struct sockaddr *a) {
    int v6 = a->sa_family == AF_INET6, same = 0;
    for (int i = 0; i < w->count; i++) same += (w->to[i].sin6_family == AF_INET6) == v6;
    // Half of the room is for each family, so that a long list of one leaves the other its turn.
    if (same >= ADDRESSES / 2) return;
    struct sockaddr_in6 *to = &w->to[w->count];
    memcpy(to, a, v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
    if (v6) to->sin6_port = htons(w->port); else ((struct sockaddr_in *)to)->sin_port = htons(w->port);
    w->tries[w->count++] = -1;
}
static int add_number(Wire *w, const char *text) {
    struct sockaddr_in four = {.sin_family = AF_INET};
    struct sockaddr_in6 six = {.sin6_family = AF_INET6};
    four.sin_len = sizeof(four); six.sin6_len = sizeof(six);
    if (inet_pton(AF_INET, text, &four.sin_addr) == 1) add_address(w, (struct sockaddr *)&four);
    else if (inet_pton(AF_INET6, text, &six.sin6_addr) == 1) add_address(w, (struct sockaddr *)&six);
    else return 0;
    w->known = 3;
    return 1;
}
static void DNSSD_API on_address(DNSServiceRef ref, DNSServiceFlags flags, uint32_t on, DNSServiceErrorType error, const char *name,
                                 const struct sockaddr *a, uint32_t ttl, void *of) {
    Wire *w = of;
    (void)ref; (void)on; (void)name; (void)ttl;
    // An error of the daemon itself comes without a family.
    if (!a || (a->sa_family != AF_INET && a->sa_family != AF_INET6)) { w->known = 3; w->deaf = 1; return; }
    int v6 = a->sa_family == AF_INET6;
    if (!error && (flags & kDNSServiceFlagsAdd)) add_address(w, a);
    w->known |= v6 ? 2 : 1;
    // Where only IPv4 has answered, IPv6 gets a moment more.
    if (!w->started) w->pace = sys_now_ms() + (w->known & 2 ? 0 : SIX_MS);
}
static int find_name(Wire *w) {
    // As RFC 6761 wants it: nobody is asked what this name means.
    if (!strcmp(w->host, "localhost")) { add_number(w, "::1"); return add_number(w, "127.0.0.1"); }
    if (add_number(w, w->host)) return 1;
    // With this flag it also says when there is no address, which otherwise is silence.
    if (DNSServiceGetAddrInfo(&w->names, kDNSServiceFlagsReturnIntermediates, 0, kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6, w->host, on_address, w)) {
        w->names = NULL;
        return 0;
    }
    int fd = DNSServiceRefSockFD(w->names);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    sys_net_watch(fd, w, 0);
    return 1;
}
static void step(Wire *w) {
    while (w->stage == DIALING && w->names && poll(&(struct pollfd){DNSServiceRefSockFD(w->names), POLLIN, 0}, 1, 0) > 0) {
        if (!DNSServiceProcessResult(w->names)) continue;
        DNSServiceRefDeallocate(w->names);
        w->names = NULL;
        w->known = 3;
        w->deaf = 1;
    }
    if (w->stage == DIALING) dial(w); else if (w->stage == SHAKING) shake(w);
}

// ---- between two requests
// The switch: 1 to use this without being asked, which TYP0_WIRE=0 undoes; with 0 it takes TYP0_WIRE=1.
enum { BY_ITSELF = 1 };
int32_t sys_wire_on(void) {
    static int state = -1;
    if (state < 0) {
        const char *wish = getenv("TYP0_WIRE");
        int on = wish && *wish ? *wish != '0' : BY_ITSELF;
        const char *why = !on ? BY_ITSELF ? "TYP0_WIRE is 0" : "TYP0_WIRE is not 1" : sys_net_proxy() ? "a proxy is set" : NULL;
        if (why) detour(why);
        state = !why;
    }
    return state;
}
static int usable(const char *host, int how) {
    if (!sys_wire_on()) return 0;
    if (!(how & SYS_WIRE_TLS)) return 1;
    if (!tls_ready()) { detour("this macOS has no libssl.48 that fits"); return 0; }
    return !refused(host);
}
// Whether a connection that nobody uses can take a request. What it says without one is a goodbye or a mistake.
static int alive(Wire *w) {
    uint8_t b;
    // After sleep the server or the way there has mostly forgotten it, and nothing tells.
    if (w->ended || naps() > w->naps + 1000) return 0;
    if (w->tls) {
        begin();
        int r = ssl.read(w->tls, &b, 1);
        return r <= 0 && ssl.error(w->tls, r) == WANT_READ;
    }
    return recv(w->fd, &b, 1, MSG_PEEK) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}
static int waiting(const char *host, int port, int how) {
    int found = -1;
    for (int i = 0; i < g_top; i++) {
        Wire *w = g_wires[i];
        if (!w->stage || w->held || w->port != port || w->how != how || strcmp(w->host, host)) continue;
        if (w->stage != OPEN) { if (found < 0) found = i; continue; }
        if (w->due > sys_now_ms() && alive(w)) return i;
        drop(w);
    }
    return found;
}
int32_t sys_wire_open(const uint8_t *name, size_t n, int32_t port, int32_t how) {
    char host[256];
    int hold = !(how & SYS_WIRE_AHEAD), i;
    how &= ~SYS_WIRE_AHEAD;
    if (!n || n >= sizeof(host) || memchr(name, 0, n)) return -2;
    memset(host, 0, sizeof(host));
    memcpy(host, name, n);
    if (!usable(host, how) || sys_net_events() < 0) return -2;
    i = waiting(host, port, how);
    if (i < 0) {
        for (i = 0; i < g_top && g_wires[i]->stage; i++) {}
        if (i == WIRES || (i == g_top && !(g_wires[i] = calloc(1, sizeof(Wire))))) return -1;
        if (i == g_top) g_top++;
        Wire *w = g_wires[i];
        memset(w, 0, sizeof(*w));
        memcpy(w->host, host, sizeof(host));
        w->stage = DIALING; w->held = (uint8_t)hold; w->how = (uint8_t)how; w->port = (uint16_t)port; w->fd = -1;
        w->due = sys_now_ms() + DIAL_MS;
        if (!find_name(w)) { drop(w); detour("the resolver of the system does not answer"); return -2; }
        dial(w);
        return i;
    }
    Wire *w = g_wires[i];
    if (hold) {
        w->held = 1;
        w->reused = w->stage == OPEN;
        w->due = sys_now_ms() + (w->reused ? SILENT_MS : DIAL_MS);
    }
    return i;
}
static Wire *wire_of(int32_t h) { return h >= 0 && h < g_top && g_wires[h]->held ? g_wires[h] : NULL; }

int32_t sys_wire_state(int32_t h) {
    Wire *w = wire_of(h);
    if (!w) return -1;
    return w->stage == OPEN ? 1 + w->reused : w->stage == LOST ? w->fault : 0;
}
int64_t sys_wire_send(int32_t h, const uint8_t *p, size_t n) {
    Wire *w = wire_of(h);
    size_t done = 0;
    if (!w || w->stage != OPEN) return -1;
    while (done < n) {
        ssize_t r;
        int later;
        if (w->tls) {
            begin();
            r = ssl.write(w->tls, p + done, n - done > 16384 ? 16384 : (int)(n - done));
            int e = r > 0 ? 0 : ssl.error(w->tls, (int)r);
            later = e == WANT_READ || e == WANT_WRITE;
        } else
        {
            r = send(w->fd, p + done, n - done, 0);
            if (r < 0 && errno == EINTR) continue;
            later = r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        if (r <= 0) {
            if (!later) return done ? (int64_t)done : -1;
            sys_net_watch(w->fd, w, 1);
            break;
        }
        done += (size_t)r;
    }
    if (done) w->due = sys_now_ms() + SILENT_MS;
    return (int64_t)done;
}
int64_t sys_wire_recv(int32_t h, uint8_t *to, size_t cap) {
    Wire *w = wire_of(h);
    ssize_t r;
    if (!w || w->stage != OPEN) return -2;
    if (!w->in || !cap || w->turn > TURN) return 0;
    if (w->tls) {
        begin();
        r = ssl.read(w->tls, to, cap > 1 << 20 ? 1 << 20 : (int)cap);
        int e = r > 0 ? 0 : ssl.error(w->tls, (int)r);
        if (e == WANT_WRITE) sys_net_watch(w->fd, w, 1);
        if (e == WANT_READ || e == WANT_WRITE) { w->in = w->ended; return 0; }
        // Many servers, the gateway among them, only close and leave out the goodbye of TLS. Anybody on the way can do that too: it ends no answer
        // that does not say itself how long it is.
        if (r <= 0) return e == GOODBYE ? -1 : -2;
    } else
    {
        do r = recv(w->fd, to, cap, 0); while (r < 0 && errno == EINTR);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { w->in = w->ended; return 0; }
        if (r <= 0) return r ? -2 : -1;
        if ((size_t)r < cap && !w->ended) w->in = 0;  // empty now; the kernel tells when it is not
    }
    w->due = sys_now_ms() + SILENT_MS;
    w->turn += (int)r;
    return r;
}
int64_t sys_wire_why(int32_t h, uint8_t *to, size_t cap) {
    Wire *w = wire_of(h);
    const char *why = w && w->stage == LOST ? w->why : h == -1 ? g_detour : NULL;
    size_t n = why ? strnlen(why, cap) : 0;
    if (n) memcpy(to, why, n);
    return (int64_t)n;
}
void sys_wire_close(int32_t h, int32_t keep) {
    Wire *w = wire_of(h);
    if (!w) return;
    w->held = w->reused = 0;
    no_unzip(w);
    if (keep > 0 && w->stage == OPEN && !w->ended) { w->due = sys_now_ms() + IDLE_MS; w->naps = naps(); return; }
    drop(w);
    for (int i = 0; keep < 0 && i < g_top; i++) {
        Wire *o = g_wires[i];
        if (o->stage == OPEN && !o->held && o->port == w->port && !strcmp(o->host, w->host)) drop(o);
    }
}

// ---- gzip: the libz that both systems have
typedef struct Unzip {  // z_stream of zlib.h, which has not changed since 1995
    const uint8_t *in;
    unsigned in_left;
    unsigned long in_total;
    uint8_t *out;
    unsigned out_left;
    unsigned long out_total;
    void *rest[8];
} Unzip;
_Static_assert(sizeof(Unzip) == 112, "z_stream");
static struct {
    int (*start)(Unzip *, int, const char *, int);
    int (*go)(Unzip *, int);
    int (*end)(Unzip *);
} zip;
int32_t sys_unzip_ready(void) {
    static int state;
    const char *path = "/usr/lib/libz.1.dylib";
    if (!state) {
        void *file = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
        state = file && sys_names(file, "inflateInit2_\0inflate\0inflateEnd\0", &zip) ? 1 : -1;
    }
    return state > 0;
}
static void no_unzip(Wire *w) {
    if (w->zip) zip.end(w->zip);
    free(w->zip);
    w->zip = NULL;
}
int64_t sys_wire_unzip(int32_t h, const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
    Wire *w = wire_of(h);
    if (!w || !sys_unzip_ready() || cap > 1 << 20 || n > 1 << 20) return -1;
    if (!w->zip) {
        w->zip = calloc(1, sizeof(Unzip));
        if (!w->zip) return -1;
        if (zip.start(w->zip, 15 + 16, "1", (int)sizeof(Unzip))) { free(w->zip); w->zip = NULL; return -1; }  // 16: only gzip, with its checksum
    }
    Unzip *z = w->zip;
    z->in = in; z->in_left = (unsigned)n; z->out = out; z->out_left = (unsigned)cap;
    int r = zip.go(z, 0);
    // -5 is no error: there was nothing to do. A server can send without end what unpacks to nothing, and nobody would get to see the clock.
    if ((r && r != 1 && r != -5) || z->out_total > UNZIP_MAX || z->in_total > UNZIP_MAX) return -1;
    return (int64_t)(n - z->in_left) << 32 | (int64_t)(cap - z->out_left) << 1 | (r == 1);
}

// ---- for sys_wait
void sys_wire_event(void *of, int fd, int ended) {
    Wire *w = of;
    w->in = 1;
    // It may still speak of a socket that lost the race to this one.
    if (ended && fd == w->fd) w->ended = 1;
    if (w->stage == DIALING || w->stage == SHAKING) step(w);
    else if (w->stage == OPEN && !w->held && !alive(w)) drop(w);
}
int32_t sys_wire_tick(void) {
    uint64_t now = g_top ? sys_now_ms() : 0, next = UINT64_MAX;
    for (Verdict *v = g_verdicts; g_top && v < g_verdicts + VERDICTS; v++) {
        if (v->state != ASKED) continue;
        if (now < v->due) { if (v->due < next) next = v->due; continue; }
        kill(v->pid, SIGKILL);
        v->state = LATE;
        settle(v, 0);
        next = now;
    }
    for (int i = 0; i < g_top; i++) {
        Wire *w = g_wires[i];
        if (w->stage == NOBODY || w->stage == LOST) continue;
        if (w->turn > TURN) next = now;
        w->turn = 0;
        // Who was stopped for a while finds here what came in the meantime.
        if (now >= w->due && w->stage == OPEN && w->held && poll(&(struct pollfd){w->fd, POLLIN, 0}, 1, 0) > 0) {
            w->in = 1;
            w->due = now + SILENT_MS;
            next = now;
        }
        if (now >= w->due) {
            // Somebody on the way may dislike how this shakes hands.
            lose(w, w->stage == SHAKING ? -2 : -1, w->stage == OPEN ? "The server has been silent for 5 minutes" : "The server did not answer for 15 seconds");
            if (w->held) next = now;
            continue;
        }
        if (w->stage == DIALING && now >= w->pace && next_address(w) >= 0) {
            dial(w);
            if (w->stage != DIALING) { next = now; continue; }
        }
        uint64_t at = w->stage == DIALING && w->pace < w->due && next_address(w) >= 0 ? w->pace : w->due;
        if (at < next) next = at;
    }
    if (next == UINT64_MAX) return -1;
    return next <= now ? 0 : (int32_t)(next - now);
}
#endif
