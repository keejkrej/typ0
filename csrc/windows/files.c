#include <io.h>
#include <fcntl.h>
#include "platform.h"

// Keep directory handles open without delete sharing while working on a leaf.
// Reject junctions, symbolic links, alternate streams and ambiguous DOS names.
typedef struct {
    wchar_t *path;
    HANDLE dirs[256];
    int count;
} Path;
static int finish(Path *p, int code) {
    while (p->count)
        drop(p->dirs[--p->count]);
    free(p->path);
    return code;
}
static int why(void) {
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
        return ENOENT;
    if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION)
        return EACCES;
    return EIO;
}
#define FLAGS (FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS)
static int prepare(Path *p, const byte_t *name, size_t n, int make) {
    wchar_t *s = p->path = wide(name, n);
    if (!s || n < 4 || !iswalpha(s[0]) || s[1] != ':' || wcschr(s + 2, ':'))
        return EINVAL;
    for (wchar_t *c = s; *c; c++)
        if (*c == '/')
            *c = '\\';
    if (s[2] != '\\')
        return EINVAL;
    for (wchar_t *part = s + 3;;) {
        wchar_t *end = wcschr(part, '\\');
        if (end)
            *end = 0;
        size_t len = wcslen(part);
        if (!len || part[len - 1] == '.' || part[len - 1] == ' ')
            return EINVAL;
        if (!end)
            return 0;
        if (p->count == _countof(p->dirs))
            return EINVAL;
        if (make && GetFileAttributesW(s) == INVALID_FILE_ATTRIBUTES)
            CreateDirectoryW(s, NULL);
        HANDLE h =
            CreateFileW(s, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FLAGS, NULL);
        if (h == INVALID_HANDLE_VALUE)
            return why();
        p->dirs[p->count++] = h;
        BY_HANDLE_FILE_INFORMATION b;
        if (!GetFileInformationByHandle(h, &b) || !(b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return EACCES;
        *end = '\\';
        part = end + 1;
    }
}
static int info(HANDLE h, uint64_t *out) {
    BY_HANDLE_FILE_INFORMATION b;
    FILE_BASIC_INFO t;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &b) ||
        !GetFileInformationByHandleEx(h, FileBasicInfo, &t, sizeof t))
        return EIO;
    if (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return EACCES;
    out[1] = ((uint64_t)b.nFileSizeHigh << 32) | b.nFileSizeLow;
    out[2] = (b.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644;
    out[3] = (b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
    out[4] = (t.LastWriteTime.QuadPart - 116444736000000000ULL) * 100;
    out[5] = (t.ChangeTime.QuadPart - 116444736000000000ULL) * 100;
    uint64_t stamp = ((uint64_t)b.nFileIndexHigh << 32) | b.nFileIndexLow;
    for (int i = 1; i < 6; i++)
        stamp = (stamp ^ out[i]) * 1099511628211ULL;
    out[0] = stamp | 1;
    return 0;
}
static int look(Path *p, uint64_t *facts) {
    HANDLE h = CreateFileW(p->path, FILE_READ_ATTRIBUTES, 7, NULL, OPEN_EXISTING, FLAGS, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return why();
    int rc = info(h, facts);
    drop(h);
    return rc;
}
int sys_file_look(const byte_t *name, size_t n, uint64_t *out, size_t cap) {
    Path p = {0};
    uint64_t facts[6] = {0};
    int rc = prepare(&p, name, n, 0);
    if (!rc)
        rc = look(&p, facts);
    memcpy(out, facts, min(cap, 6) * sizeof *out);
    return finish(&p, rc);
}
int64_t sys_file_read(const byte_t *name, size_t n, byte_t *buf, size_t cap) {
    Path p = {0};
    int rc = prepare(&p, name, n, 0);
    if (rc)
        return finish(&p, -rc);
    HANDLE h = CreateFileW(p.path, GENERIC_READ, 7, NULL, OPEN_EXISTING, FLAGS, NULL);
    uint64_t f[6];
    DWORD got = 0;
    if (h == INVALID_HANDLE_VALUE)
        rc = why();
    else if (info(h, f) || f[3] != 1)
        rc = EINVAL;
    else if (!ReadFile(h, buf, (DWORD)cap, &got, NULL))
        rc = why();
    drop(h);
    finish(&p, rc);
    return rc ? -rc : (int64_t)got;
}
int sys_file_save(const byte_t *name, size_t n, const byte_t *data, size_t size, uint32_t mode, uint64_t stamp) {
    Path p = {0};
    int rc = prepare(&p, name, n, 1);
    if (rc)
        return finish(&p, rc);
    wchar_t *tmp = calloc(n + 48, sizeof *tmp);
    if (!tmp)
        return finish(&p, ENOMEM);
    static unsigned seq;
    swprintf(tmp, n + 48, L"%s.tmp-%lu-%u", p.path, GetCurrentProcessId(), seq++);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        rc = why();
    else {
        DWORD wrote;
        if (!WriteFile(h, data, (DWORD)size, &wrote, NULL) || wrote != size)
            rc = EIO;
        drop(h);
        uint64_t facts[6] = {0};
        int found = look(&p, facts);
        if (!rc && ((found && found != ENOENT) || facts[0] != stamp))
            rc = -1;
        if (!rc && !(stamp ? ReplaceFileW(p.path, tmp, NULL, 0, NULL, NULL) : MoveFileW(tmp, p.path)))
            rc = why();
        if (rc)
            DeleteFileW(tmp);
    }
    free(tmp);
    return finish(&p, rc);
}
static int change(const byte_t *name, size_t n, uint64_t stamp, uint64_t ns, int remove) {
    Path p = {0};
    int rc = prepare(&p, name, n, 0);
    if (rc)
        return finish(&p, rc);
    HANDLE h = CreateFileW(p.path, FILE_READ_ATTRIBUTES | (remove ? DELETE : FILE_WRITE_ATTRIBUTES), 7, NULL,
                           OPEN_EXISTING, FLAGS, NULL);
    uint64_t f[6];
    if (h == INVALID_HANDLE_VALUE)
        rc = why();
    else if (info(h, f) || f[3] != 1 || (stamp && f[0] != stamp))
        rc = -1;
    else if (remove) {
        FILE_DISPOSITION_INFO d = {TRUE};
        if (!SetFileInformationByHandle(h, FileDispositionInfo, &d, sizeof d))
            rc = why();
    } else {
        uint64_t v = ns / 100 + 116444736000000000ULL;
        FILETIME ft = {(DWORD)v, (DWORD)(v >> 32)};
        if (!SetFileTime(h, NULL, &ft, &ft))
            rc = why();
    }
    drop(h);
    return finish(&p, rc);
}
int sys_file_remove(const byte_t *s, size_t n, uint64_t stamp, size_t keep) {
    return change(s, n, stamp, 0, 1);
}
int sys_file_date(const byte_t *s, size_t n, uint64_t ns) {
    return change(s, n, 0, ns, 0);
}
int sys_file_cut(int fd, uint64_t size) {
    FILE_END_OF_FILE_INFO end;
    end.EndOfFile.QuadPart = size;
    return SetFileInformationByHandle((HANDLE)(intptr_t)fd, FileEndOfFileInfo, &end, sizeof end) ? 0 : -1;
}
int sys_hold(const byte_t *s, size_t n) {
    wchar_t *path = wide(s, n);
    if (!path)
        return -1;
    HANDLE h =
        CreateFileW(path, GENERIC_WRITE, FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(path);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(h);
    return fd;
}
void sys_let_go(int lock) { _close(lock); }
// Use the portable Blood search and clone paths.
int sys_grep_scan(const byte_t *root, size_t rn, const byte_t *rels, size_t sn, const byte_t *needle, size_t nn,
                  int flags, byte_t *hits, size_t hn) {
    return -1;
}
int sys_clone(const byte_t *a, size_t an, const byte_t *b, size_t bn) {
    return -1;
}
void sys_fleet_room(int agents) {}

// Only remove typ0's own run folders. Never descend into a reparse point.
static void remove_tree(wchar_t *path, size_t cap) {
    size_t n = wcslen(path);
    if (n + MAX_PATH + 3 > cap)
        return;
    HANDLE h =
        CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FLAGS, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    BY_HANDLE_FILE_INFORMATION b;
    if (GetFileInformationByHandle(h, &b) && !(b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        wcscpy(path + n, L"\\*");
        WIN32_FIND_DATAW entry;
        HANDLE find = FindFirstFileW(path, &entry);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L".."))
                    continue;
                wcscpy(path + n + 1, entry.cFileName);
                if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    remove_tree(path, cap);
                else
                    DeleteFileW(path);
            } while (FindNextFileW(find, &entry));
            FindClose(find);
        }
        path[n] = 0;
    }
    drop(h);
    RemoveDirectoryW(path);
}
void sys_remove_run(const byte_t *runs, size_t rn, const byte_t *name, size_t nn) {
    static const char suffix[] = "/.local/state/typ0/runs";
    if (!nn || nn > 32 || rn < sizeof suffix || rn > 4096 ||
        memcmp(runs + rn - sizeof suffix + 1, suffix, sizeof suffix - 1))
        return;
    for (size_t i = 0; i < nn; i++)
        if (!isalnum(name[i]))
            return;
    byte_t full[4140];
    memcpy(full, runs, rn);
    full[rn] = '/';
    memcpy(full + rn + 1, name, nn);
    Path p = {0};
    if (!prepare(&p, full, rn + 1 + nn, 0)) {
        wchar_t *path = calloc(32768, sizeof *path);
        if (path) {
            wcscpy(path, p.path);
            remove_tree(path, 32768);
            free(path);
        }
    }
    finish(&p, 0);
}
