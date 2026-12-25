// Loopback OAuth for native apps (RFC 8252). Listen only while signing in.
#define _GNU_SOURCE
#include "sys.h"
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#define close closesocket
#define poll WSAPoll
#define strtok_r strtok_s
#define MSG_NOSIGNAL 0
#define read(fd,buf,n) recv(fd,buf,(int)(n),0)
typedef SOCKET socket_t;
#else
typedef int socket_t;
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

#endif

static socket_t listener = (socket_t)-1;

int32_t sys_oauth_begin(uint8_t *out, size_t cap) {
    unsigned char random[48];
#ifdef _WIN32
    WSADATA data;
    if (cap < 128 || BCryptGenRandom(NULL, random, sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG) ||
        WSAStartup(MAKEWORD(2,2), &data)) return -1;
#else
    if (cap < 128 || getentropy(random, sizeof random)) return -1;
#endif
    for (size_t i = 0; i < sizeof random; i++) snprintf((char *)out + i*2, 3, "%02x", random[i]);
    // 64 hex verifier, 32 hex state, then 32 raw challenge bytes.
#ifdef _WIN32
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, out, 64, out + 96, 32)) return -1;
#elif defined(__APPLE__)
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
    if (listener == (socket_t)-1) return -1;
#ifdef _WIN32
    SetHandleInformation((HANDLE)listener, HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(listener, F_SETFD, FD_CLOEXEC);
#endif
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
    while (listener != (socket_t)-1 && len == 32) {
        struct pollfd p = {.fd=listener, .events=POLLIN};
        uint64_t now = sys_now_ms();
        if (now >= end || poll(&p, 1, (int)(end-now)) <= 0) break;
        socket_t fd = accept(listener, NULL, NULL);
        if (fd == (socket_t)-1) break;
        char line[8192] = {0};
        size_t used = 0;
        p.fd = fd;
        while (used < sizeof line - 1 && poll(&p, 1, 1500) > 0) {
            int n = (int)read(fd, line+used, sizeof line-1-used);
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
        (void)send(fd, reply, (int)strlen(reply), MSG_NOSIGNAL);
        close(fd);
        if (valid) break;
    }
    if (listener != (socket_t)-1) close(listener);
    listener = -1;
    return result;
}

#ifdef _WIN32
void sys_random(uint8_t *out, size_t len) {
    if (BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ExitProcess(1);
}

static SOCKET door = INVALID_SOCKET, guests[8];
static unsigned asking, next_guest;

int32_t sys_door(int32_t open) {
    if (door != INVALID_SOCKET) {
        for (int i = 0; i < 8; i++) if (guests[i] != INVALID_SOCKET) closesocket(guests[i]);
        closesocket(door);
        door = INVALID_SOCKET;
        WSACleanup();
    }
    WSADATA data;
    if (!open || WSAStartup(MAKEWORD(2, 2), &data)) return -1;
    for (int i = 0; i < 8; i++) guests[i] = INVALID_SOCKET;
    door = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (door == INVALID_SOCKET) { WSACleanup(); return -1; }
    struct sockaddr_in at = {0};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof at;
    u_long nonblocking = 1;
    if (ioctlsocket(door, FIONBIO, &nonblocking) || bind(door, (struct sockaddr *)&at, size) ||
        listen(door, 8) || getsockname(door, (struct sockaddr *)&at, &size)) return sys_door(0);
    return ntohs(at.sin_port);
}

int64_t sys_door_read(uint8_t *buf, size_t cap) {
    SOCKET s;
    while ((s = accept(door, NULL, NULL)) != INVALID_SOCKET) {
        SOCKET *seat = &guests[next_guest++ % 8];
        if (*seat != INVALID_SOCKET) closesocket(*seat);
        *seat = s;
    }
    for (asking = 0; asking < 8; asking++) {
        if (guests[asking] == INVALID_SOCKET) continue;
        int n = recv(guests[asking], (char *)buf, (int)cap, 0);
        if (n > 0) return n;
        if (!n || WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(guests[asking]);
            guests[asking] = INVALID_SOCKET;
        }
    }
    return 0;
}

void sys_door_answer(const uint8_t *data, size_t len) {
    send(guests[asking], (const char *)data, (int)len, 0);
    closesocket(guests[asking]);
    guests[asking] = INVALID_SOCKET;
}
#endif
