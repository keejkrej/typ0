#pragma once
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <wctype.h>
#include "sys.h"
#include "mcp.h"

typedef uint8_t byte_t;
static inline wchar_t *wide(const byte_t *s, size_t n) {
    if (n > INT_MAX || (n && memchr(s, 0, n)))
        return NULL;
    wchar_t *w = calloc(n + 1, sizeof *w);
    if (w && n && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, (int)n)) {
        free(w);
        return NULL;
    }
    return w;
}
static inline void drop(HANDLE h) {
    if (h && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
}
static inline uint64_t ticks(FILETIME t) {
    return ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
}
int net_ready(void);
int child_ready(void);
