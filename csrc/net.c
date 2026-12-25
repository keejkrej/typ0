#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "sys.h"
#include <curl/curl.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif

// The way back: what wire.c cannot do goes through libcurl, on Linux everything with TLS. Every request runs in a thread, which writes the response into a pipe that the main thread reads. The pipe carries
// numbers of four bytes: the HTTP status (above its ten bits the seconds of Retry-After), then the length of each piece followed by its bytes, then 0 at the end. In place of
// any of them comes -1 when the transfer failed, and after it the reason.
#define CONN_COUNT 512
typedef struct Conn {
    struct Job *job;  // while it runs, under g_mu
    int used, fd, dry, ended, done;
    int32_t status, left, after;  // left: what remains of the current piece
    size_t at, have;
    uint8_t in[16384 - 64];  // so that all of it fills a page of macOS
} Conn;
static Conn *g_conns[CONN_COUNT];  // each is made when it is first needed and then stays
static int g_events = -1;  // the kqueue or epoll that sys_wait polls

static void keep_private(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }
// libcurl on macOS waits with select(), which only knows the numbers below 1024. With many requests they belong to it.
int sys_spare_low(int fd) {
    int high = fd < 128 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 1024);
    if (high < 0) return fd;
    close(fd);
    return high;
}
static int prefix_ci(const char *s, const char *p) {
    for (; *p; s++, p++) {
        unsigned char a = (unsigned char)*s;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (a != (unsigned char)*p) return 0;
    }
    return 1;
}
static int valid_url(const char *u) { return prefix_ci(u, "http://") || prefix_ci(u, "https://"); }
static char *copy_of(const void *p, size_t n) {
    char *s = n < (size_t)-1 ? malloc(n + 1) : NULL;
    if (s) { if (n) memcpy(s, p, n); s[n] = '\0'; }
    return s;
}

// ---- libcurl: every thread runs one request at a time and keeps its handle, so its connections stay open for the next one
static struct {
    CURLcode (*global_init)(long);
    CURL *(*easy_init)(void);
    void (*easy_cleanup)(CURL *);
    CURLcode (*easy_setopt)(CURL *, CURLoption, ...);
    void (*easy_reset)(CURL *);
    CURLcode (*easy_perform)(CURL *);
    CURLcode (*easy_getinfo)(CURL *, CURLINFO, ...);
    const char *(*easy_strerror)(CURLcode);
    struct curl_slist *(*slist_append)(struct curl_slist *, const char *);
    void (*slist_free_all)(struct curl_slist *);
} lib;
// Their names, in the same order.
static const char lib_names[] = "curl_global_init\0curl_easy_init\0curl_easy_cleanup\0curl_easy_setopt\0curl_easy_reset\0curl_easy_perform\0"
                                "curl_easy_getinfo\0curl_easy_strerror\0curl_slist_append\0curl_slist_free_all\0";
typedef struct Worker {
    struct Worker *next;
    struct Job *job;  // NULL while it is free
    int sock;  // of the connection made last, -1 when that is closed
    pthread_cond_t wake;
} Worker;
typedef struct Job {
    Worker *worker;
    Conn *conn;
    atomic_int cancel;
    int fd;  // where the response goes, -1 to only open a connection
    int shown, redirected, blocked;
    size_t body_len;
    char *url, *hdr, *body;
    CURL *easy;
} Job;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER, g_load_mu = PTHREAD_MUTEX_INITIALIZER;

int sys_names(void *file, const char *name, void *table) {
    int ok = 1;
    for (char *to = table; *name; name += strlen(name) + 1, to += sizeof(void *)) {
        void *found = dlsym(file, name);
        memcpy(to, &found, sizeof(found));
        ok &= found != NULL;
    }
    return ok;
}
// NULL when libcurl is there, or the reason
static const char *load_curl_locked(void) {
#if defined(__APPLE__)
    static const char *const paths[] = {"/usr/lib/libcurl.4.dylib", "libcurl.4.dylib"};
#else
    static const char *const paths[] = {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"};
#endif
    static char error[256];
    static int state;
    if (state) return state > 0 ? NULL : error;
    state = -1;
    void *file = NULL;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]) && !file; i++) file = dlopen(paths[i], RTLD_LAZY | RTLD_LOCAL);
    if (!file) { const char *e = dlerror(); snprintf(error, sizeof(error), "libcurl could not be loaded: %s", e ? e : ""); return error; }
    int ok = sys_names(file, lib_names, &lib);
    snprintf(error, sizeof(error), "libcurl could not be initialized");
#if defined(__APPLE__)
    // Secure Transport asks the system which certificates to trust.
    CURLsslset (*sslset)(curl_sslbackend, const char *, const curl_ssl_backend ***) = dlsym(file, "curl_global_sslset");
    if (sslset) sslset(CURLSSLBACKEND_SECURETRANSPORT, NULL, NULL);
#endif
    if (!ok || lib.global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return error;
    state = 1;
    return NULL;
}
static const char *load_curl(void) {
    pthread_mutex_lock(&g_load_mu);
    const char *why = load_curl_locked();
    pthread_mutex_unlock(&g_load_mu);
    return why;
}
static int ipv4_local(const uint8_t *p) {
    return p[0] == 0 || p[0] == 127 || p[0] == 10 ||
        (p[0] == 172 && p[1] >= 16 && p[1] <= 31) ||
        (p[0] == 192 && p[1] == 168) ||
        (p[0] == 169 && p[1] == 254) ||
        (p[0] == 100 && p[1] >= 64 && p[1] <= 127);
}
static int ipv6_local(const uint8_t *p) {
    int zero10 = 1;
    for (int i = 0; i < 10; i++) if (p[i]) zero10 = 0;
    if (zero10 && p[10] == 0xff && p[11] == 0xff) return ipv4_local(p + 12);
    if (zero10 && p[10] == 0 && p[11] == 0) return ipv4_local(p + 12);
    if ((p[0] & 0xfe) == 0xfc) return 1;
    if (p[0] == 0xfe && (p[1] & 0xc0) == 0x80) return 1;
    if (p[0] == 0xfe && (p[1] & 0xc0) == 0xc0) return 1;
    return 0;
}
int sys_net_local(const struct sockaddr *sa, uint32_t len) {
    if (sa->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
        return ipv4_local((const uint8_t *)&sin->sin_addr);
    }
    if (sa->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
        return ipv6_local((const uint8_t *)&sin6->sin6_addr);
    }
    return 1;
}
// Whether the host of `url` is written as a local address, so a connection to a local IP is the one the user meant and not a name that
// resolves there (DNS rebinding, a name pointing at cloud metadata). localhost, an IPv6 literal, and a local dotted IPv4 count.
static int url_host_local(const char *url) {
    const char *h = strstr(url, "://");
    if (!h) return 0;
    h += 3;
    const char *at = NULL;
    for (const char *p = h; *p && *p != '/' && *p != '?' && *p != '#'; p++) if (*p == '@') at = p + 1;
    if (at) h = at;
    if (*h == '[') return 1;
    size_t n = strcspn(h, ":/?#");
    if (n == 9 && prefix_ci(h, "localhost")) return 1;
    uint8_t ip[4] = {0};
    size_t part = 0, digits = 0, val = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || h[i] == '.') {
            if (!digits || part > 3 || val > 255) return 0;
            ip[part++] = (uint8_t)val;
            val = digits = 0;
        } else if (h[i] >= '0' && h[i] <= '9') {
            val = val * 10 + (size_t)(h[i] - '0');
            digits++;
        } else return 0;
    }
    return part == 4 && ipv4_local(ip);
}
// The model, MCP servers and a proxy may have a name for a local address. A URL for the fetch tool comes from the model: neither it nor a
// redirect may reach such an address, unless the URL itself is written as one.
static int fetches(const Job *j) { return strncmp(j->hdr, "User-Agent:", 11) == 0; }
int sys_net_proxy(void) {
    static const char *const names[] = {"https_proxy", "HTTPS_PROXY", "http_proxy", "all_proxy", "ALL_PROXY"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) { const char *set = getenv(names[i]); if (set && *set) return 1; }
    return 0;
}
static curl_socket_t opensocket_cb(void *ud, curlsocktype purpose, struct curl_sockaddr *address) {
    (void)purpose;
    Job *j = ud;
    j->blocked = sys_net_local(&address->addr, address->addrlen) && (j->redirected || (fetches(j) && !url_host_local(j->url) && !sys_net_proxy()));
    if (j->blocked) return CURL_SOCKET_BAD;
    curl_socket_t fd = socket(address->family, address->socktype, address->protocol);
    if (fd == CURL_SOCKET_BAD) return fd;
    keep_private(fd);
    pthread_mutex_lock(&g_mu); j->worker->sock = fd; pthread_mutex_unlock(&g_mu);
    return fd;
}
static int closesocket_cb(void *ud, curl_socket_t fd) {
    Worker *w = ud;
    pthread_mutex_lock(&g_mu);
    if (w->sock == fd) w->sock = -1;
    int r = close(fd);
    pthread_mutex_unlock(&g_mu);
    return r;
}
static size_t header_cb(char *line, size_t size, size_t n, void *ud) {
    if (size * n >= 9 && prefix_ci(line, "location:")) ((Job *)ud)->redirected = 1;
    return size * n;
}
static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return 0;
        p += w; n -= (size_t)w;
    }
    return 1;
}
// One write per piece, so that each wakes the reader once.
static int send_piece(Job *j, const char *p, int32_t n) {
    char out[2 * sizeof(int32_t) + CURL_MAX_WRITE_SIZE];
    size_t len = 0;
    if (!j->shown++) {
        long code = 0;
        lib.easy_getinfo(j->easy, CURLINFO_RESPONSE_CODE, &code);
        curl_off_t after = 0;
        if (lib.easy_getinfo(j->easy, CURLINFO_RETRY_AFTER, &after) || after < 0) after = 0;
        if (after > 1000000) after = 1000000;
        int32_t status = (code > 0 && code < 1024 ? (int32_t)code : 200) | (int32_t)after << 10;
        memcpy(out, &status, sizeof(status)); len = sizeof(status);
    }
    memcpy(out + len, &n, sizeof(n)); len += sizeof(n);
    if (n) memcpy(out + len, p, (size_t)n);
    return write_all(j->fd, out, len + (size_t)n);
}
static size_t write_cb(char *p, size_t size, size_t n, void *ud) {
    Job *j = ud;
    n *= size;
    for (size_t done = 0, k; j->fd >= 0 && done < n; done += k) {
        k = n - done < CURL_MAX_WRITE_SIZE ? n - done : CURL_MAX_WRITE_SIZE;
        if (!send_piece(j, p + done, (int32_t)k)) return 0;
    }
    return n;
}
static int progress_cb(void *ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    return atomic_load(&((Job *)ud)->cancel);
}
#define OPT(o, v) lib.easy_setopt(e, CURLOPT_##o, (v))
static const struct { uint16_t option, value; } ALWAYS[] = {
    {CURLOPT_NOSIGNAL, 1}, {CURLOPT_TCP_NODELAY, 1}, {CURLOPT_TCP_KEEPALIVE, 1}, {CURLOPT_TCP_KEEPIDLE, 20}, {CURLOPT_TCP_KEEPINTVL, 5},
    {CURLOPT_CONNECTTIMEOUT, 15}, {CURLOPT_BUFFERSIZE, 8192}, {CURLOPT_UPLOAD_BUFFERSIZE, 16384}, {CURLOPT_LOW_SPEED_LIMIT, 1},
    {CURLOPT_LOW_SPEED_TIME, 300}, {CURLOPT_MAXCONNECTS, 1}, {CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2}, {CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS}, {CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS},
    {CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS},
};
static void drop_job(Job *j) { free(j->body); free(j->url); free(j->hdr); free(j); }
static void run_job(Job *j, CURL **kept) {
    const char *why = load_curl();
    int get = j->fd >= 0 && !j->body_len;
    // A GET has a handle and a connection of its own: opensocket_cb looks where every connection leads, and one that is used again would not come by there.
    CURL *e = why ? NULL : !get && *kept ? *kept : lib.easy_init();
    struct curl_slist *list = NULL;
    if (!why && !e) why = "libcurl could not be initialized";
    if (e) {
        CURLcode rc = CURLE_OK;
        if (!get) { *kept = e; lib.easy_reset(e); }
        j->easy = e;
        for (char *p = j->hdr, *end; (end = strchr(p, '\n')); p = end + 1) {
            *end = '\0';
            if (end > p) list = lib.slist_append(list, p);
        }
        list = lib.slist_append(list, "Expect:");
        OPT(URL, j->url); OPT(HTTPHEADER, list); OPT(WRITEFUNCTION, write_cb); OPT(WRITEDATA, j);
        for (size_t i = 0; i < sizeof(ALWAYS) / sizeof(*ALWAYS); i++) lib.easy_setopt(e, (CURLoption)ALWAYS[i].option, (long)ALWAYS[i].value);
        if (get) {
            // Only the fetch tool, whose first header is this one. libcurl would repeat a key in a header like x-api-key to any host.
            OPT(FOLLOWLOCATION, (long)fetches(j)); OPT(MAXREDIRS, 5L); OPT(ACCEPT_ENCODING, "gzip"); OPT(HEADERFUNCTION, header_cb); OPT(HEADERDATA, j);
            rc = OPT(FORBID_REUSE, 1L);
        } else if (j->fd >= 0) {
            OPT(POST, 1L); OPT(POSTFIELDS, j->body); OPT(POSTFIELDSIZE_LARGE, (curl_off_t)j->body_len);
        } else { OPT(NOBODY, 1L); OPT(TIMEOUT, 15L); }
        if (j->fd >= 0) { OPT(NOPROGRESS, 0L); OPT(XFERINFOFUNCTION, progress_cb); OPT(XFERINFODATA, j); }
        if (!rc) rc = OPT(OPENSOCKETDATA, j);
        if (!rc) rc = OPT(OPENSOCKETFUNCTION, opensocket_cb);
        if (!rc) rc = OPT(CLOSESOCKETDATA, j->worker);
        if (!rc) rc = OPT(CLOSESOCKETFUNCTION, closesocket_cb);
        if (!rc) rc = lib.easy_perform(e);
        if (rc) why = j->blocked ? "it leads to a local address" : lib.easy_strerror(rc);
    }
    pthread_mutex_lock(&g_mu);
    if (j->conn && j->conn->job == j) j->conn->job = NULL;
    pthread_mutex_unlock(&g_mu);
    if (j->fd >= 0) {
        char fault[260] = {-1, -1, -1, -1};
        if (!why) send_piece(j, NULL, 0);
        else write_all(j->fd, fault, 4 + (size_t)snprintf(fault + 4, sizeof(fault) - 4, "%.255s", why));
        close(j->fd);
    }
    if (list) lib.slist_free_all(list);
    if (get && e) lib.easy_cleanup(e);
    drop_job(j);
}
static void *lib_thread(void *arg) {
    Worker *w = arg;
    CURL *kept = NULL;
    sigset_t all;
    sigfillset(&all);
    // Faults stay open: blocked ones would hang the thread, and the packed program unpacks its code on them.
    sigdelset(&all, SIGSEGV); sigdelset(&all, SIGBUS);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    load_curl();
    pthread_mutex_lock(&g_mu);
    for (;;) {
        while (!w->job) pthread_cond_wait(&w->wake, &g_mu);
        pthread_mutex_unlock(&g_mu);
        run_job(w->job, &kept);
        pthread_mutex_lock(&g_mu);
        w->job = NULL;
    }
    return NULL;
}
// The first free thread, a new one if need be: the oldest is the one that connected ahead, and has the connection of the last request.
static Worker *worker_locked(void) {
    static Worker *all;
    Worker **last = &all;
    for (; *last; last = &(*last)->next) if (!(*last)->job) return *last;
    Worker *w = calloc(1, sizeof(*w));
    pthread_t tid;
    pthread_attr_t attr;
    if (!w) return NULL;
    w->sock = -1;
    pthread_cond_init(&w->wake, NULL);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
#ifdef __APPLE__
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    int failed = pthread_create(&tid, &attr, lib_thread, w);
    pthread_attr_destroy(&attr);
    if (failed) { free(w); return NULL; }
    return *last = w;
}
// Takes copies of everything. `fd` gets the response, -1 to only open a connection.
static int lib_start(Conn *c, int fd, const void *u, size_t un, const void *h, size_t hn, const void *b, size_t bn) {
    Job *j = calloc(1, sizeof(*j));
    if (!j) return 0;
    j->conn = c; j->fd = fd; j->url = copy_of(u, un); j->hdr = copy_of(h, hn); j->body_len = bn; j->body = bn ? copy_of(b, bn) : NULL;
    if (j->url && j->hdr && (j->body || !bn) && valid_url(j->url)) {
        pthread_mutex_lock(&g_mu);
        Worker *w = j->worker = worker_locked();
        if (w) {
            if (c) c->job = j;
            w->job = j;
            pthread_cond_signal(&w->wake);
        }
        pthread_mutex_unlock(&g_mu);
        if (w) return 1;
    }
    drop_job(j);
    return 0;
}

// ---- reading a response
static void fill(Conn *c) {
    if (c->dry) return;
    memmove(c->in, c->in + c->at, c->have -= c->at);
    c->at = 0;
    size_t room = sizeof(c->in) - c->have;
    ssize_t n;
    do { n = read(c->fd, c->in + c->have, room); } while (n < 0 && errno == EINTR);
    if (n > 0) c->have += (size_t)n;
    if (n >= 0 ? (size_t)n < room && !c->ended : errno == EAGAIN) c->dry = 1;  // empty now; the kernel tells when it is not
    else if (n <= 0) c->done = 1;
}
// The next number, 0 when it has not arrived; the status is -1 from the first failure on.
static int number(Conn *c, int32_t *out) {
    if (c->have - c->at < sizeof(*out)) fill(c);
    if (c->have - c->at < sizeof(*out)) return 0;
    memcpy(out, c->in + c->at, sizeof(*out));
    c->at += sizeof(*out);
    if (*out < 0) { c->status = -1; c->done = 1; }
    return 1;
}
static Conn *conn_of(int32_t h) { return h >= 0 && h < CONN_COUNT && g_conns[h] && g_conns[h]->used ? g_conns[h] : NULL; }

void sys_net_warm(const uint8_t *u, size_t n) {
    if (n) { lib_start(NULL, -1, u, n, NULL, 0, NULL, 0); return; }
    pthread_mutex_lock(&g_mu);
    worker_locked();
    pthread_mutex_unlock(&g_mu);
}
int sys_net_events(void) {
#ifdef __APPLE__
    if (g_events < 0) g_events = kqueue();
#else
    if (g_events < 0) g_events = epoll_create1(EPOLL_CLOEXEC);
#endif
    return g_events;
}
#ifdef __APPLE__
// The events of wire.c and the ones here differ in the lowest bit of what they name.
void sys_net_watch(int fd, void *wire, int once_writable) {
    struct kevent ev;
    EV_SET(&ev, fd, once_writable ? EVFILT_WRITE : EVFILT_READ, EV_ADD | (once_writable ? EV_ONESHOT : EV_CLEAR), 0, 0, (char *)wire + 1);
    kevent(g_events, &ev, 1, NULL, 0, NULL);
}
int sys_net_watch_child(int pid, void *of) {
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT | NOTE_EXITSTATUS, 0, of);
    return kevent(g_events, &ev, 1, NULL, 0, NULL);
}
#endif
int32_t sys_net_open(const uint8_t *u, size_t un, const uint8_t *h, size_t hn, const uint8_t *b, size_t bn) {
    int32_t slot = 0;
    int p[2];
    while (g_conns[slot] && g_conns[slot]->used) if (++slot == CONN_COUNT) return -1;
    Conn *c = g_conns[slot] ? g_conns[slot] : (g_conns[slot] = malloc(sizeof(Conn)));
    if (!c) return -1;
    c->used = 0;
    if (sys_net_events() < 0 || pipe(p)) return -1;
    keep_private(p[0]); keep_private(p[1]);
    p[0] = sys_spare_low(p[0]); p[1] = sys_spare_low(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
#ifdef __APPLE__
    fcntl(p[1], F_SETNOSIGPIPE, 1);  // here the signal goes to the process, not to the thread that blocks it
#endif
    memset(c, 0, offsetof(Conn, in));
    if (!lib_start(c, p[1], u, un, h, hn, b, bn)) { close(p[0]); close(p[1]); return -1; }
    c->used = 1; c->fd = p[0];
#ifdef __APPLE__
    struct kevent ev;
    EV_SET(&ev, p[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, c);
    kevent(g_events, &ev, 1, NULL, 0, NULL);
#else
    struct epoll_event ev = {EPOLLIN | EPOLLET, {.ptr = c}};
    epoll_ctl(g_events, EPOLL_CTL_ADD, p[0], &ev);
#endif
    return slot;
}
int32_t sys_net_status(int32_t h) {
    Conn *c = conn_of(h);
    if (!c) return -1;
    if (!c->status && number(c, &c->status) && c->status > 0) {
        c->after = c->status >> 10;
        c->status &= 1023;
    }
    return c->status ? c->status : c->done ? -1 : 0;
}
int64_t sys_net_read(int32_t h, uint8_t *buf, size_t cap) {
    Conn *c = conn_of(h);
    size_t got = 0;
    if (!c || sys_net_status(h) < 0) return -1;
    if (!c->status) return 0;
    while (got < cap && !c->done) {
        if (!c->left) {
            if (got && c->have - c->at < sizeof(c->left)) break;
            if (!number(c, &c->left)) break;
            if (!c->left) c->done = 1;
            continue;
        }
        if (c->at == c->have) {
            if (got) break;
            fill(c);
            if (c->at == c->have) break;
        }
        size_t n = c->have - c->at;
        if (n > cap - got) n = cap - got;
        if (n > (size_t)c->left) n = (size_t)c->left;
        memcpy(buf + got, c->in + c->at, n);
        c->at += n; got += n; c->left -= (int32_t)n;
    }
    return got ? (int64_t)got : c->done ? -1 : 0;
}
int32_t sys_net_retry_after(int32_t h) {
    Conn *c = conn_of(h);
    return c ? c->after : 0;
}
int64_t sys_net_error(int32_t h, uint8_t *buf, size_t cap) {
    Conn *c = conn_of(h);
    if (!c || c->status >= 0) return 0;
    size_t n = c->have - c->at;
    if (n > cap) n = cap;
    if (n) memcpy(buf, c->in + c->at, n);
    return (int64_t)n;
}
void sys_net_close(int32_t h) {
    Conn *c = conn_of(h);
    if (!c) return;
    close(c->fd); c->used = 0;
    if (c->done) return;
    pthread_mutex_lock(&g_mu);
    if (c->job) {
        atomic_store(&c->job->cancel, 1);
        // libcurl looks at the flag once a second; a dead socket wakes it, and the server learns at once.
        if (c->job->worker->sock >= 0) shutdown(c->job->worker->sock, SHUT_RDWR);
        c->job = NULL;
    }
    pthread_mutex_unlock(&g_mu);
}
int32_t sys_net_wake_fd(void) { return g_events; }
#ifdef __APPLE__
static int take_events(const struct timespec *wait, struct pollfd *p) {
    struct kevent ev[16];
    int n = kevent(g_events, NULL, 0, ev, 16, wait);
    for (int i = 0; i < n; i++) {
        char *of = ev[i].udata;
        int ended = (ev[i].flags & EV_EOF) != 0;
        if (ev[i].filter == EVFILT_PROC) sys_wire_judged(of, (int)ev[i].data);
        else if ((uintptr_t)of & 1) sys_wire_event(of - 1, (int)ev[i].ident, ended);
        else if (of) { ((Conn *)of)->dry = 0; ((Conn *)of)->ended = ended; }
        if (p) p[of ? 1 : (int)ev[i].ident == p[0].fd ? 0 : 2].revents = ended ? POLLIN | POLLHUP : POLLIN;
    }
    return n;
}
int32_t sys_net_poll(struct pollfd *p, int32_t ms) {
    static int joined[3];
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    if (g_events < 0) return -2;
    for (int i = 0; i < 3; i += 2) {
        struct kevent ev;
        EV_SET(&ev, p[i].fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (p[i].fd >= 0 && !joined[i]) joined[i] = kevent(g_events, &ev, 1, NULL, 0, NULL) < 0 ? -1 : 1;
        if (joined[i] < 0) return -2;
    }
    return take_events(ms < 0 ? NULL : &t, p);
}
void sys_net_wake_drain(void) { take_events(&(struct timespec){0}, NULL); }
#else
int32_t sys_net_poll(struct pollfd *p, int32_t ms) { (void)p; (void)ms; return -2; }
void sys_net_wake_drain(void) {
    struct epoll_event ev[16];
    int n = epoll_wait(g_events, ev, 16, 0);
    while (n-- > 0) {
        Conn *c = ev[n].data.ptr;
        c->dry = 0; c->ended = (ev[n].events & EPOLLHUP) != 0;
    }
}
#endif

// The door of a sign-in. Browsers open connections that they may never use, so a silent one must not keep the others waiting.
static int g_door = -1, g_guests[8] = {-1, -1, -1, -1, -1, -1, -1, -1}, g_asking = -1;

static int door_socket(int fd) {
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC), fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

int32_t sys_door(int32_t open) {
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof at;
    for (int i = 0; i < 8; i++) if (g_guests[i] >= 0) close(g_guests[i]), g_guests[i] = -1;
    if (g_door >= 0) close(g_door);
    g_door = open ? door_socket(socket(AF_INET, SOCK_STREAM, 0)) : -1;
    if (g_door < 0 || bind(g_door, (struct sockaddr *)&at, size) || listen(g_door, 8) || getsockname(g_door, (struct sockaddr *)&at, &size)) return -1;
    return ntohs(at.sin_port);
}

int64_t sys_door_read(uint8_t *buf, size_t cap) {
    static unsigned next;
    for (int fd; g_door >= 0 && (fd = door_socket(accept(g_door, NULL, NULL))) >= 0;) {
        int *seat = &g_guests[next++ % 8];
        if (*seat >= 0) close(*seat);
        *seat = fd;
    }
    for (g_asking = 0; g_asking < 8; g_asking++) {
        ssize_t n = g_guests[g_asking] < 0 ? -1 : recv(g_guests[g_asking], buf, cap, 0);
        if (n > 0) return n;
        if (n == 0) close(g_guests[g_asking]), g_guests[g_asking] = -1;
    }
    return 0;
}

void sys_door_answer(const uint8_t *data, size_t len) {
    send(g_guests[g_asking], data, len, MSG_NOSIGNAL);
    close(g_guests[g_asking]);
    g_guests[g_asking] = -1;
}

void sys_random(uint8_t *out, size_t len) {
    if (getentropy(out, len) != 0) _exit(1);
}
