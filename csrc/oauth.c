// Loopback OAuth for native apps (RFC 8252). Listen only while signing in.
#define _GNU_SOURCE
#include "sys.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

static int listener = -1;

int32_t sys_oauth_begin(uint8_t *out, size_t cap) {
    unsigned char random[48];
    if (cap < 128 || getentropy(random, sizeof random)) return -1;
    for (size_t i = 0; i < sizeof random; i++) sprintf((char *)out + i*2, "%02x", random[i]);
    // 64 hex verifier, 32 hex state, then 32 raw challenge bytes.
#ifdef __APPLE__
    CC_SHA256(out, 64, out + 96);
#else
    void *lib = dlopen("libcrypto.so.3", RTLD_LOCAL | RTLD_NOW);
    if (!lib) return -1;
    unsigned char *(*sha)(const unsigned char *, size_t, unsigned char *) = dlsym(lib, "SHA256");
    int ok = sha && sha(out, 64, out + 96);
    dlclose(lib);
    if (!ok) return -1;
#endif
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return -1;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    struct sockaddr_in addr = {.sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    for (int port = 1455; port <= 1457; port += 2) {
        addr.sin_port = htons(port);
        if (!bind(listener, (struct sockaddr *)&addr, sizeof addr) && !listen(listener, 4)) return port;
    }
    close(listener);
    listener = -1;
    return -1;
}

int32_t sys_oauth_callback(const uint8_t *state, size_t len, uint8_t *out, size_t cap) {
    uint64_t end = sys_now_ms() + 180000;
    int result = -1;
    while (listener >= 0 && len == 32) {
        struct pollfd p = {.fd=listener, .events=POLLIN};
        uint64_t now = sys_now_ms();
        if (now >= end || poll(&p, 1, (int)(end-now)) <= 0) break;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) break;
        char line[8192] = {0};
        size_t used = 0;
        p.fd = fd;
        while (used < sizeof line - 1 && poll(&p, 1, 1500) > 0) {
            ssize_t n = read(fd, line+used, sizeof line-1-used);
            if (n <= 0) break;
            used += n;
            if (strchr(line, '\n') || sys_now_ms() >= end) break;
        }
        const char prefix[] = "GET /auth/callback?";
        char *code = NULL;
        int valid = 0;
        if (!strncmp(line, prefix, sizeof prefix-1) && strchr(line, '\n')) {
            char *query = line + sizeof prefix-1;
            query[strcspn(query, " \r\n")] = 0;
            char *save;
            for (char *s = strtok_r(query, "&", &save); s; s = strtok_r(NULL, "&", &save)) {
                if (!strncmp(s,"state=",6)) valid = strlen(s+6)==len && !memcmp(s+6,state,len);
                if (!strncmp(s,"code=",5)) code = s+5;
            }
        }
        if (valid && code && *code && strlen(code) <= cap) {
            result = (int)strlen(code);
            memcpy(out,code,result); // still form-encoded
        }
        const char *reply = result > 0 ? "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nReturn to typ0 to finish signing in."
            : "HTTP/1.0 400 Bad Request\r\n\r\nInvalid callback.";
        (void)send(fd, reply, strlen(reply), MSG_NOSIGNAL);
        close(fd);
        if (valid) break;
    }
    if (listener >= 0) close(listener);
    listener = -1;
    return result;
}
