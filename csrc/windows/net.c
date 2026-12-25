#include "platform.h"
#include <winhttp.h>

// The main loop owns one reference, the blocking WinHTTP worker the other.
// A cancelled request can unwind after its slot has already been reused.
typedef struct {
    volatile LONG refs, cancelled, status, retry, done;
    wchar_t *url, *headers;
    byte_t *body;
    DWORD length, error;
    SRWLOCK lock;
    size_t start, count;
    byte_t ring[65536];
} Request;
static Request *slots[256];
static void release(Request *r) {
    if (InterlockedDecrement(&r->refs))
        return;
    free(r->url);
    free(r->headers);
    free(r->body);
    free(r);
}
static DWORD WINAPI fetch(void *arg) {
    Request *r = arg;
    HINTERNET session = NULL, conn = NULL, req = NULL;
    URL_COMPONENTS u = {sizeof u};
    wchar_t host[256], path[16384], extra[16384];
    u.lpszHostName = host;
    u.dwHostNameLength = _countof(host);
    u.lpszUrlPath = path;
    u.dwUrlPathLength = _countof(path);
    u.lpszExtraInfo = extra;
    u.dwExtraInfoLength = _countof(extra);
    if (!WinHttpCrackUrl(r->url, 0, 0, &u))
        goto end;
    if (u.dwUrlPathLength + u.dwExtraInfoLength >= _countof(path)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        goto end;
    }
    wcscat(path, extra);
    session = WinHttpOpen(L"typ0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!session)
        goto end;
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 180000);
    conn = WinHttpConnect(session, host, u.nPort, 0);
    if (!conn)
        goto end;
    req = WinHttpOpenRequest(conn, r->length ? L"POST" : L"GET", path, NULL, NULL, NULL,
                             u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!req)
        goto end;
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy) ||
        !WinHttpSendRequest(req, r->headers, (DWORD)-1, r->body, r->length, r->length, 0) ||
        !WinHttpReceiveResponse(req, NULL))
        goto end;
    DWORD status, n = sizeof status;
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &n, NULL))
        goto end;
    DWORD retry;
    n = sizeof retry;
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER, NULL, &retry, &n, NULL))
        InterlockedExchange(&r->retry, retry);
    InterlockedExchange(&r->status, status);
    while (!r->cancelled) {
        byte_t buf[8192];
        if (!WinHttpReadData(req, buf, sizeof buf, &n))
            goto end;
        if (!n) {
            SetLastError(0);
            break;
        }
        for (size_t at = 0; at < n && !r->cancelled;) {
            AcquireSRWLockExclusive(&r->lock);
            size_t pos = (r->start + r->count) % sizeof r->ring;
            size_t take = min(n - at, min(sizeof r->ring - pos, sizeof r->ring - r->count));
            memcpy(r->ring + pos, buf + at, take);
            r->count += take;
            at += take;
            ReleaseSRWLockExclusive(&r->lock);
            if (!take)
                Sleep(5);
        }
    }
end:
    r->error = GetLastError();
    if (r->error)
        InterlockedExchange(&r->status, -1);
    InterlockedExchange(&r->done, 1);
    if (req)
        WinHttpCloseHandle(req);
    if (conn)
        WinHttpCloseHandle(conn);
    if (session)
        WinHttpCloseHandle(session);
    release(r);
    return 0;
}
void sys_net_warm(const byte_t *url, size_t len) {}
int sys_net_open(const byte_t *url, size_t len, const byte_t *headers, size_t hn, const byte_t *body, size_t bn) {
    int i = 0;
    while (i < _countof(slots) && slots[i])
        i++;
    if (i == _countof(slots) || bn > MAXDWORD || hn > 65535)
        return -1;
    Request *r = calloc(1, sizeof *r);
    if (!r)
        return -1;
    r->refs = 1;
    r->url = wide(url, len);
    byte_t *lines = malloc(hn * 2 + 1);
    if (!lines)
        goto fail;
    size_t j = 0;
    for (size_t k = 0; k < hn; k++) {
        if (headers[k] == '\n')
            lines[j++] = '\r';
        lines[j++] = headers[k];
    }
    r->headers = wide(lines, j);
    free(lines);
    if (!r->url || !r->headers)
        goto fail;
    if (bn) {
        r->body = malloc(bn);
        if (!r->body)
            goto fail;
        memcpy(r->body, body, bn);
        r->length = (DWORD)bn;
    }
    r->refs = 2;
    HANDLE t = CreateThread(NULL, 0, fetch, r, 0, NULL);
    if (!t) {
        r->refs = 1;
        goto fail;
    }
    CloseHandle(t);
    slots[i] = r;
    return i;
fail:
    release(r);
    return -1;
}
int net_ready(void) {
    for (int i = 0; i < _countof(slots); i++) {
        Request *r = slots[i];
        if (!r)
            continue;
        AcquireSRWLockShared(&r->lock);
        int ready = r->count || r->done;
        ReleaseSRWLockShared(&r->lock);
        if (ready)
            return 1;
    }
    return 0;
}
static Request *lookup(int h) {
    return (unsigned)h < _countof(slots) ? slots[h] : NULL;
}
int64_t sys_net_read(int h, byte_t *buf, size_t cap) {
    Request *r = lookup(h);
    if (!r)
        return -1;
    AcquireSRWLockExclusive(&r->lock);
    size_t n = min(cap, min(r->count, sizeof r->ring - r->start));
    memcpy(buf, r->ring + r->start, n);
    r->start = (r->start + n) % sizeof r->ring;
    r->count -= n;
    int done = r->done;
    ReleaseSRWLockExclusive(&r->lock);
    return n ? (int64_t)n : done ? -1 : 0;
}
int sys_net_status(int h) {
    return lookup(h) ? slots[h]->status : -1;
}
int sys_net_retry_after(int h) {
    return lookup(h) ? slots[h]->retry : 0;
}
int64_t sys_net_error(int h, byte_t *buf, size_t cap) {
    Request *r = lookup(h);
    if (!r || !r->done || !r->error)
        return 0;
    char s[64];
    int n = snprintf(s, sizeof s, "WinHTTP error %lu", r->error);
    size_t len = min((size_t)n, cap);
    memcpy(buf, s, len);
    return len;
}
void sys_net_close(int h) {
    Request *r = lookup(h);
    if (!r)
        return;
    slots[h] = NULL;
    InterlockedExchange(&r->cancelled, 1);
    release(r);
}
