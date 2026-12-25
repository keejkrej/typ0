// Launch typ0 inside a Windows pseudoconsole, type a command and exit.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            fprintf(stderr, "%s failed (%lu)\n", #expr, GetLastError());                                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

int main(int argc, char **argv) {
    // The login smoke test also installs this helper as a disposable claude.exe.
    if (argc > 1) {
        CHECK(argc == 4 && !strcmp(argv[1], "auth") && !strcmp(argv[2], "login") && !strcmp(argv[3], "--claudeai"));
        puts("Claude login started");
        return 0;
    }
    HANDLE input, keyboard, screen, output;
    HPCON console;
    CHECK(CreatePipe(&input, &keyboard, NULL, 0));
    CHECK(CreatePipe(&screen, &output, NULL, 0));
    COORD size = {100, 32};
    CHECK(SUCCEEDED(CreatePseudoConsole(size, input, output, 0, &console)));
    CloseHandle(input);
    CloseHandle(output);
    SIZE_T bytes = 0;
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof si;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    si.lpAttributeList = malloc(bytes);
    CHECK(InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes));
    CHECK(UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof console,
                                    NULL, NULL));
    PROCESS_INFORMATION pi;
    wchar_t cmd[] = L"build\\typ0.exe";
    SetEnvironmentVariableW(L"TYP0_BASE_URL", L"http://127.0.0.1:1/v1");
    SetEnvironmentVariableW(L"TYP0_RELEASES", L"http://127.0.0.1:1");
    SetEnvironmentVariableW(L"TYP0_MODEL", L"smoke/model");
    SetEnvironmentVariableW(L"AI_GATEWAY_API_KEY", L"test");
    SetStdHandle(STD_INPUT_HANDLE, NULL);
    SetStdHandle(STD_OUTPUT_HANDLE, NULL);
    SetStdHandle(STD_ERROR_HANDLE, NULL);
    CHECK(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi));
    DWORD total = 0, n, code = 1;
    int typed = 0;
    for (int i = 0; i < 500; i++) {
        char buf[4096];
        if (PeekNamedPipe(screen, NULL, 0, NULL, &n, NULL) && n) {
            CHECK(ReadFile(screen, buf, min(n, sizeof buf), &n, NULL));
            total += n;
        }
        if (!typed && total > 100 && i > 40) {
            CHECK(WriteFile(keyboard, "/quit\r", 6, &n, NULL));
            typed = 1;
        }
        if (WaitForSingleObject(pi.hProcess, 20) != WAIT_TIMEOUT)
            break;
    }
    CHECK(GetExitCodeProcess(pi.hProcess, &code));
    if (code == STILL_ACTIVE)
        TerminateProcess(pi.hProcess, 1);
    CloseHandle(keyboard);
    CloseHandle(screen);
    ClosePseudoConsole(console);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    printf("console bytes %lu, exit %lu\n", total, code);
    return !typed || code != 0;
}
