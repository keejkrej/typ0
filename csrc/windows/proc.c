#include "platform.h"

typedef struct {
    HANDLE process, job, in, out;
    int mcp;
} Child;
static Child children[512];
static int watching;

// Windows parses a single UTF-16 command line. Double backslashes before
// quotes and before the closing delimiter, including for empty arguments.
static wchar_t *quote(wchar_t *out, const wchar_t *arg) {
    *out++ = '"';
    for (;;) {
        size_t count = 0;
        while (*arg == '\\') {
            count++;
            arg++;
        }
        if (!*arg || *arg == '"')
            count *= 2;
        while (count--)
            *out++ = '\\';
        if (!*arg)
            break;
        if (*arg == '"')
            *out++ = '\\';
        *out++ = *arg++;
    }
    *out++ = '"';
    *out = 0;
    return out;
}
static wchar_t *command(const byte_t *argv, size_t n, int shell) {
    if (!n || n > 32767)
        return NULL;
    wchar_t *cmd = calloc(4 * n + 2 * MAX_PATH + 32, sizeof *cmd);
    if (!cmd)
        return NULL;
    wchar_t *end = cmd;
    if (shell) {
        wchar_t sh[MAX_PATH];
        DWORD bytes = sizeof sh - 24;
        if (RegGetValueW(HKEY_CURRENT_USER, L"SOFTWARE\\GitForWindows", L"InstallPath", RRF_RT_REG_SZ, NULL, sh,
                         &bytes)) {
            bytes = sizeof sh - 24;
            if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\GitForWindows", L"InstallPath", RRF_RT_REG_SZ, NULL, sh,
                             &bytes))
                goto fail;
        }
        wcscat(sh, L"\\bin\\sh.exe");
        end = quote(end, sh);
        wcscpy(end, L" -c");
        end += 3;
    }
    while (n) {
        const byte_t *z = memchr(argv, 0, n);
        size_t len = z ? (size_t)(z - argv) : n;
        if (shell && z)
            goto fail;
        wchar_t *arg = wide(argv, len);
        if (!arg)
            goto fail;
        if (end != cmd)
            *end++ = ' ';
        end = quote(end, arg);
        free(arg);
        if (!z)
            break;
        argv = z + 1;
        n -= len + 1;
    }
    return cmd;
fail:
    free(cmd);
    return NULL;
}

// Copy inherited variables except those overridden or removed by the caller.
static wchar_t *environment(const byte_t *env, size_t n) {
    wchar_t *base = GetEnvironmentStringsW();
    if (!base)
        return NULL;
    wchar_t *p = base;
    while (*p)
        p += wcslen(p) + 1;
    wchar_t *block = calloc(p - base + n + 3, sizeof *block);
    if (!block) {
        FreeEnvironmentStringsW(base);
        return NULL;
    }
    wchar_t *end = block;
    for (size_t i = 0; i < n;) {
        size_t len = strnlen((const char *)env + i, n - i);
        wchar_t *item = wide(env + i, len);
        if (!item) {
            free(block);
            FreeEnvironmentStringsW(base);
            return NULL;
        }
        wcscpy(end, item);
        end += wcslen(item) + 1;
        free(item);
        i += len + 1;
    }
    wchar_t *own = end;
    for (p = base; *p; p += wcslen(p) + 1) {
        size_t k = wcscspn(p, L"=");
        wchar_t *q = block;
        for (; q < own; q += wcslen(q) + 1)
            if (k && wcscspn(q, L"=") == k && !_wcsnicmp(p, q, k))
                break;
        if (q == own) {
            wcscpy(end, p);
            end += wcslen(p) + 1;
        }
    }
    FreeEnvironmentStringsW(base);
    wchar_t *dest = block;
    for (p = block; p < end;) {
        size_t len = wcslen(p) + 1;
        if (wcschr(p, L'=')) {
            memmove(dest, p, len * sizeof *p);
            dest += len;
        }
        p += len;
    }
    *dest = 0;
    return block;
}
static void dispose(Child *c) {
    drop(c->job);
    drop(c->process);
    drop(c->in);
    drop(c->out);
    *c = (Child){0};
}
enum { SHELL, MCP, DIRECT };
static int spawn(const byte_t *argv, size_t n, const byte_t *env, size_t en, const byte_t *cwd, size_t cn, int kind) {
    int i = 0;
    while (i < _countof(children) && children[i].process)
        i++;
    if (i == _countof(children))
        return -1;
    Child c = {0};
    wchar_t *cmd = command(argv, n, kind == SHELL), *dir = wide(cwd, cn), *vars = en ? environment(env, en) : NULL;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {0};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = {0};
    DWORD mode = PIPE_NOWAIT;
    int result = -1;
    if (!cmd || !dir || (en && !vars))
        goto done;
    c.job = CreateJobObjectW(NULL, NULL);
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!c.job || !SetInformationJobObject(c.job, JobObjectExtendedLimitInformation, &lim, sizeof lim))
        goto done;
    si.dwFlags = STARTF_USESTDHANDLES;
    if (!CreatePipe(&si.hStdInput, &c.in, &sa, 65536) || !CreatePipe(&c.out, &si.hStdOutput, &sa, 65536) ||
        !SetHandleInformation(c.in, HANDLE_FLAG_INHERIT, 0) || !SetHandleInformation(c.out, HANDLE_FLAG_INHERIT, 0))
        goto done;
    if (kind == SHELL) {
        drop(c.in);
        c.in = NULL;
        si.hStdError = si.hStdOutput;
    } else {
        if (!SetNamedPipeHandleState(c.in, &mode, NULL, NULL))
            goto done;
        si.hStdError = CreateFileW(L"NUL", GENERIC_WRITE, 7, &sa, OPEN_EXISTING, 0, NULL);
    }
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                        vars, cn ? dir : NULL, &si, &pi))
        goto done;
    c.process = pi.hProcess;
    c.mcp = kind == MCP;
    if (!AssignProcessToJobObject(c.job, c.process) || ResumeThread(pi.hThread) == (DWORD)-1) {
        TerminateProcess(c.process, 1);
        goto done;
    }
    children[i] = c;
    result = i;
done:
    drop(pi.hThread);
    drop(si.hStdInput);
    drop(si.hStdOutput);
    if (kind != SHELL)
        drop(si.hStdError);
    if (result < 0)
        dispose(&c);
    free(cmd);
    free(dir);
    free(vars);
    return result;
}
int sys_proc_spawn(const byte_t *s, size_t n, const byte_t *dir, size_t dn) {
    return spawn(s, n, NULL, 0, dir, dn, SHELL);
}
int sys_proc_spawn_in(const byte_t *s, size_t n, const byte_t *dir, size_t dn, const byte_t *f, size_t fn) {
    return fn ? -1 : sys_proc_spawn(s, n, dir, dn);
}
int sys_mcp_spawn(const byte_t *s, size_t n, const byte_t *env, size_t en, const byte_t *dir, size_t dn) {
    return spawn(s, n, env, en, dir, dn, MCP);
}
int sys_proc_exit(int i) {
    DWORD code;
    if (WaitForSingleObject(children[i].process, 0) == WAIT_TIMEOUT)
        return -1;
    return GetExitCodeProcess(children[i].process, &code) && code <= INT_MAX ? (int)code : 1;
}
int64_t sys_proc_read(int i, byte_t *buf, size_t cap) {
    DWORD n;
    HANDLE h = children[i].out;
    if (!PeekNamedPipe(h, NULL, 0, NULL, &n, NULL))
        return -1;
    if (!n)
        return 0;
    return ReadFile(h, buf, (DWORD)min(n, cap), &n, NULL) ? (int64_t)n : -1;
}
int64_t sys_mcp_read(int i, byte_t *buf, size_t cap) {
    return sys_proc_read(i, buf, cap);
}
int64_t sys_mcp_write(int i, const byte_t *buf, size_t len) {
    DWORD n;
    return WriteFile(children[i].in, buf, (DWORD)min(len, 16384), &n, NULL) ? (int64_t)n : -1;
}
void sys_mcp_watch(int delta) {
    watching += delta;
}
int child_ready(void) {
    for (int i = 0; i < _countof(children); i++) {
        Child *c = &children[i];
        if (!c->process || (c->mcp && !watching))
            continue;
        DWORD n;
        if (!PeekNamedPipe(c->out, NULL, 0, NULL, &n, NULL) || n || sys_proc_exit(i) >= 0)
            return 1;
    }
    return 0;
}
void sys_proc_kill(int i) {
    TerminateJobObject(children[i].job, 130);
}
void sys_proc_close(int i) {
    dispose(&children[i]);
}
void sys_mcp_close(int i) {
    sys_proc_close(i);
}
void sys_proc_shutdown(void) {
    for (int i = 0; i < _countof(children); i++)
        if (children[i].process)
            dispose(&children[i]);
}
int64_t sys_run(const byte_t *argv, size_t n, const byte_t *env, size_t en, const byte_t *input, size_t len,
                byte_t *out, size_t cap, uint32_t ms) {
    int i = spawn(argv, n, env, en, NULL, 0, DIRECT);
    if (i < 0)
        return -EIO;
    uint64_t start = sys_now_ms();
    size_t got = 0;
    int64_t result = -EIO;
    while (sys_now_ms() - start < ms) {
        int64_t sent = 0;
        if (len) {
            sent = sys_mcp_write(i, input, len);
            if (sent < 0)
                break;
            len -= sent;
            input += sent;
        }
        if (!len && children[i].in) {
            drop(children[i].in);
            children[i].in = NULL;
        }
        byte_t extra;
        int64_t read = sys_proc_read(i, got < cap ? out + got : &extra, got < cap ? cap - got : 1);
        if (read < 0 && sys_proc_exit(i) >= 0) {
            if (!sys_proc_exit(i) && !len)
                result = got;
            break;
        }
        if (read > 0) {
            if (got == cap)
                break;
            got += read;
        } else if (!sent)
            Sleep(2);
    }
    sys_proc_close(i);
    return result;
}

// Never silently run an unenforceable fence or signal an untracked PID.
int sys_fence_ready(const byte_t *f, size_t n) {
    return 0;
}
void sys_fence_warm(const byte_t *f, size_t n) {}
int run_interactive(const byte_t *cmd, size_t len) {
    wchar_t *line = command(cmd, len, 1);
    if (!line)
        return -1;
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {0};
    DWORD status = 1;
    if (CreateProcessW(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &status);
        drop(pi.hThread);
        drop(pi.hProcess);
    }
    free(line);
    return (int)status;
}

// Foreground jobs have KILL_ON_JOB_CLOSE, so they need no orphan log.
void sys_proc_log(const byte_t *path, size_t n) {}
static uint64_t creation(HANDLE h) {
    FILETIME start, exit, kernel, user;
    return h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT && GetProcessTimes(h, &start, &exit, &kernel, &user)
               ? ticks(start)
               : 0;
}
static void job_name(wchar_t *name, DWORD pid, uint64_t born) {
    swprintf(name, 80, L"Local\\typ0-%lu-%llu", pid, (unsigned long long)born);
}
uint64_t sys_proc_born(int pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    uint64_t born = creation(p);
    drop(p);
    return born;
}
int sys_proc_stop(int pid, uint64_t born) {
    if (!born || sys_proc_born(pid) != born)
        return -1;
    wchar_t name[80];
    job_name(name, pid, born);
    HANDLE job = OpenJobObjectW(JOB_OBJECT_TERMINATE, FALSE, name);
    int rc = job && TerminateJobObject(job, 130) ? 0 : -1;
    drop(job);
    return rc;
}
int sys_proc_detach(const byte_t *cmd, size_t n, const byte_t *cwd, size_t cn, const byte_t *f, size_t fn,
                    const byte_t *log, size_t ln) {
    if (fn)
        return -1;
    wchar_t *line = command(cmd, n, 1), *dir = wide(cwd, cn), *path = wide(log, ln);
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {0};
    int result = -1;
    if (!line || !dir || !path)
        goto done;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = CreateFileW(L"NUL", GENERIC_READ, 7, &sa, OPEN_EXISTING, 0, NULL);
    si.hStdOutput = si.hStdError =
        CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, &sa, CREATE_NEW, 0, NULL);
    if (si.hStdOutput == INVALID_HANDLE_VALUE || si.hStdInput == INVALID_HANDLE_VALUE)
        goto done;
    if (CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, dir, &si, &pi)) {
        wchar_t name[80];
        job_name(name, pi.dwProcessId, creation(pi.hProcess));
        HANDLE job = CreateJobObjectW(NULL, name);
        if (job && GetLastError() != ERROR_ALREADY_EXISTS && AssignProcessToJobObject(job, pi.hProcess) &&
            ResumeThread(pi.hThread) != (DWORD)-1)
            result = (int)pi.dwProcessId;
        else
            TerminateProcess(pi.hProcess, 1);
        drop(job);
    }
done:
    drop(pi.hThread);
    drop(pi.hProcess);
    drop(si.hStdInput);
    drop(si.hStdOutput);
    free(path);
    free(line);
    free(dir);
    return result;
}
