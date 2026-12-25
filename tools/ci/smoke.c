/* Runs a built typ0 against a scripted gateway on this machine, in the ways that went wrong before.
   usage: cc -o build/smoke tools/ci/smoke.c && build/smoke build/typ0 [CASE]     CASE is a name from CASES, at the end
   In C because a session needs a pseudo terminal, which Blood's standard library does not have. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

#define EVENT(delta, end) "data: {\"choices\":[{\"index\":0,\"delta\":" delta end "\n\n"
#define CALL(index, name, arguments) \
    EVENT("{\"tool_calls\":[{\"index\":" index ",\"id\":\"call_" index "\",\"type\":\"function\"," \
          "\"function\":{\"name\":\"" name "\",\"arguments\":\"" arguments "\"}}]}", "}]}")
#define FINISH(reason) EVENT("{}", ",\"finish_reason\":\"" reason "\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}") "data: [DONE]\n\n"
#define TOOL_RESULT "\"role\":\"tool\""

static const char MODELS[] = "{\"object\":\"list\",\"data\":[]}";
static const char CALLS[] = CALL("0", "write", "{\\\"path\\\":\\\"hello.txt\\\",\\\"content\\\":\\\"hello\\\\n\\\"}")
                            CALL("1", "bash", "{\\\"command\\\":\\\"echo from-the-shell\\\"}") FINISH("tool_calls");
static const char ANSWER[] = EVENT("{\"content\":\"**Smoke** test \"}", "}]}") EVENT("{\"content\":\"finished.\"}", "}]}") FINISH("stop");

/* <p>packed caf&#233;</p> and more around it, as gzip has it */
static const char PACKED[] = "\37\213\10\0\0\0\0\0\2\23\263\311(\311\315\261\263I\312O\251\264\263)\260+HL\316NMQHNLSS\66\62\66\266\266\321/\260\263\321\207\310\352\203\225\2\0\206\241\253\335\61\0\0";
static const char PAGE[] = "<html><body><p>caf&#233; &euro;</p></body></html>";

static const char *models = MODELS, *first_reply = CALLS, *last_reply = ANSWER;
static const char *refusal;    /* the status and the message for each request to the model */
static const char *wanted_key; /* every other one is refused */
static int pause_ms; /* between the events of an answer, and before a refusal */
static char keys_sent[1 << 16]; /* "PATH KEY" of each request with a key */
static enum { USUAL, PIECES, OLD, FORGETFUL } way; /* how the gateway sends: with the length, in chunks that cut everything, until it closes, or it
                                                      closes instead of a second answer on the same connection */
static const char *binary;
static char root[] = "/tmp/typ0-smoke.XXXXXX";
static int port;
static _Atomic int connections;    /* how many the gateway has had */
static char seen[1 << 20];         /* what the program wrote since the last check, without escape sequences */
static int with_escapes;           /* keep them in `seen` */
static int leaked;                 /* a token of an account was on the screen */
static char last_request[1 << 20]; /* written by the gateway before it answers */
static char ending[96];            /* how the last wait for a program ended */
static struct rusage usage;        /* of the program that ended last */
static struct { pid_t pid; int fd; } running[8];
static pid_t refused_pid[2];        /* run beside the other cases */
static jmp_buf next_case;
static int failures;

static void clean_up(void) {
    char command[64];
    for (int i = 0; i < 8; i++) if (running[i].pid) kill(running[i].pid, SIGKILL);
    snprintf(command, sizeof command, "rm -rf %s", root);
    if (system(command)) perror(command);
}

static void describe(int status) {
    if (WIFSIGNALED(status)) snprintf(ending, sizeof ending, "it ended with signal %d", WTERMSIG(status));
    else snprintf(ending, sizeof ending, "it ended with code %d", WEXITSTATUS(status));
}

/* On macOS a killed program does not end while somebody could still read its terminal, so that is closed first. */
static void stop(int slot, int *status) {
    kill(running[slot].pid, SIGKILL);
    close(running[slot].fd);
    waitpid(running[slot].pid, status, 0);
    running[slot].pid = 0;
}

/* A failure ends its case and what that has started; the other cases still run. */
static void check(int ok, const char *what, const char *detail) {
    if (ok) {
        printf("ok: %s\n", what);
        fflush(stdout);
        return;
    }
    size_t length = strlen(detail);
    usleep(200000); /* one that crashed may need a moment */
    for (int i = 0; i < 8; i++) if (running[i].pid && running[i].pid != refused_pid[0] && running[i].pid != refused_pid[1]) {
        int status;
        if (waitpid(running[i].pid, &status, WNOHANG) <= 0) stop(i, &status);
        else {
            if (status) describe(status);
            close(running[i].fd);
            running[i].pid = 0;
        }
    }
    fprintf(stderr, "FAIL: %s\n%s; the end of what there was:\n%s\n", what, ending, detail + (length > 2000 ? length - 2000 : 0));
    failures++;
    longjmp(next_case, 1);
}

/* The events of a text that comes some words at a time. */
static const char *events_of(const char *text) {
    char *events = malloc(strlen(text) * 3 + 256), *out = events;
    while (*text) {
        const char *from = text;
        out += sprintf(out, "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"");
        for (; *text && (text - from < 100 || *text != ' '); text++) {
            if (*text == '"' || *text == '\\' || *text == '\n') *out++ = '\\';
            *out++ = *text == '\n' ? 'n' : *text;
        }
        out += sprintf(out, "\"}}]}\n\n");
    }
    strcpy(out, FINISH("stop"));
    return events;
}

enum { WEB = 1, ZIPPED, MOVED, HOLLOW }; /* the pages */
/* The model calls two tools, and answers once their results are back. */
static void reply(FILE *client, const char *body, int page, int known, int head) {
    const char *kind = page ? "text/html" : "application/json", *content = page ? PAGE : models;
    if (!*body && page == HOLLOW) {
        /* As gzip has it: blocks of 0 bytes, for as long as somebody reads. */
        fprintf(client, "HTTP/1.1 200 OK\r\ncontent-encoding: gzip\r\n\r\n");
        for (size_t n = fwrite("\37\213\10\0\0\0\0\0\0\3", 1, 10, client); n;) n = fwrite("\0\0\0\377\377", 5, 1, client);
        return;
    }
    if (!*body && (page == ZIPPED || page == MOVED)) {
        size_t size = page == ZIPPED ? sizeof PACKED : 0;
        if (size) fprintf(client, "HTTP/1.1 200 OK\r\ncontent-encoding: gzip\r\ncontent-length: %zu\r\n\r\n", size);
        else fprintf(client, "HTTP/1.1 302 Found\r\nlocation: page\r\ncontent-length: 0\r\n\r\n");
        fwrite(PACKED, 1, size, client);
        fflush(client);
        return;
    }
    if (!known || (*body && refusal)) {
        const char *why = known ? refusal : "401 Unauthorized\r\n\r\n{\"error\":{\"message\":\"Authentication failed.\"}}";
        if (*body) usleep((useconds_t)pause_ms * 1000);
        fprintf(client, "HTTP/1.1 %.*s\r\ncontent-length: %zu%s", (int)strcspn(why, "\r"), why, strlen(strstr(why, "\r\n\r\n") + 4), strchr(why, '\r'));
        fflush(client);
        return;
    }
    if (*body) {
        kind = "text/event-stream";
        content = strstr(body, TOOL_RESULT) || strstr(body, "function_call_output") || strstr(body, "was cut off") ? last_reply : first_reply;
    }
    if (*body && way == PIECES) {
        fprintf(client, "HTTP/1.1 103 Early Hints\r\nlink: </a>\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n");
        for (int n; *content; content += n) {
            n = (int)strnlen(content, 7);
            fprintf(client, "%x;of=7\r\n%.*s\r\n", (unsigned)n, n, content);
            fflush(client);
        }
        fprintf(client, "0\r\nx-end: 1\r\n\r\n");
    } else if (*body && way == OLD) fprintf(client, "HTTP/1.0 200 OK\n\n");
    else fprintf(client, "HTTP/1.1 200 OK\r\ncontent-type: %s\r\ncontent-length: %zu\r\n\r\n", kind, strlen(content));
    /* typ0 opens its connection with a HEAD. A body after it would be read as the answer to the prompt that follows. */
    if (head) content = "";
    for (const char *next; *content; content = next) {
        const char *end = strstr(content, "\n\n");
        next = end ? end + 2 : content + strlen(content);
        fwrite(content, 1, (size_t)(next - content), client);
        if (pause_ms) fflush(client), usleep((useconds_t)pause_ms * 1000);
    }
    fflush(client);
}

static const char *(*account)(const char *path, const char *body, const char *key); /* a server that has something of its own to say, or NULL */

static void *serve(void *arg) {
    FILE *in = fdopen((int)(long)arg, "r"), *out = fdopen(dup((int)(long)arg), "w");
    char line[4096], path[128] = "", key[256] = "", *body = calloc(1, sizeof last_request);
    size_t length = 0;
    int page = 0, open = 0, known = 0, asked = 0, head = 0;
    while (fgets(line, sizeof line, in)) {
        if (!strncmp(line, "GET ", 4)) page = !strncmp(line + 4, "/page", 5) ? WEB : !strncmp(line + 4, "/packed", 7) ? ZIPPED : !strncmp(line + 4, "/moved", 6) ? MOVED : !strncmp(line + 4, "/hollow", 7) ? HOLLOW : 0;
        if (strstr(line, " HTTP/1.1")) head = !strncmp(line, "HEAD ", 5);
        if (strstr(line, " HTTP/1.1")) snprintf(path, sizeof path, "%s", strchr(line, '/')), path[strcspn(path, " ")] = 0;
        if (!strncasecmp(line, "authorization: Bearer ", 22) && strlen(keys_sent) + sizeof path + strlen(line) < sizeof keys_sent) sprintf(keys_sent + strlen(keys_sent), "%s %s", path, line + 22);
        if (strstr(line, " HTTP/1.1")) open = page || strstr(line, "/models"), known = 0;
        if (wanted_key && !strncasecmp(line, "authorization: Bearer ", 22)) known = !strncmp(line + 22, wanted_key, strcspn(line + 22, "\r")) && strlen(wanted_key) == strcspn(line + 22, "\r");
        if (!strncasecmp(line, "content-length:", 15)) length = strtoul(line + 15, NULL, 10);
        if (!strncasecmp(line, "authorization: Bearer ", 22)) snprintf(key, sizeof key, "%.*s", (int)strcspn(line + 22, "\r"), line + 22);
        if (strcmp(line, "\r\n")) continue;
        if (length >= sizeof last_request || fread(body, 1, length, in) != length) break;
        body[length] = 0;
        if (length) strcpy(last_request, body);
        const char *own = account && !head ? account(path, body, key) : NULL;
        if (own) {
            fprintf(out, "HTTP/1.1 %.3s X\r\ncontent-length: %zu\r\n\r\n%s", own, strlen(own + 4), own + 4);
            fflush(out);
            length = 0;
            continue;
        }
        if (length && ++asked == 2 && way == FORGETFUL) break;
        reply(out, body, page, open || known || !wanted_key, head);
        if (length && way == OLD) break;
        length = 0;
    }
    fclose(in);
    fclose(out);
    free(body);
    return NULL;
}

static void *accept_clients(void *arg) {
    for (;;) {
        pthread_t thread;
        int client = accept((int)(long)arg, NULL, NULL);
        connections += client >= 0;
        if (client >= 0 && !pthread_create(&thread, NULL, serve, (void *)(long)client)) pthread_detach(thread);
    }
}

/* A server on a port of its own, which this returns. */
static int listen_with(void *(*server_thread)(void *)) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    pthread_t thread;
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(server, (void *)&address, size) || listen(server, 64) || getsockname(server, (void *)&address, &size) ||
        pthread_create(&thread, NULL, server_thread, (void *)(long)server)) {
        perror("gateway");
        exit(1);
    }
    return ntohs(address.sin_port);
}

/* Runs a shell command, which ends in the start of $TYP0, in a new workspace; *fd is its terminal, or its output when it has none. */
static pid_t start(const char *name, const char *command, int terminal, int *fd) {
    char home[128], work[128], home_var[160], pwd_var[160], url_var[96], binary_var[PATH_MAX + 8], user_var[PATH_MAX + 16];
    int out[2], slot = 0;
    struct winsize size = {.ws_row = 30, .ws_col = 100};
    snprintf(home, sizeof home, "%s/%s-home", root, name);
    snprintf(work, sizeof work, "%s/%s", root, name);
    snprintf(home_var, sizeof home_var, "HOME=%s", home);
    snprintf(pwd_var, sizeof pwd_var, "PWD=%s", work);
    snprintf(url_var, sizeof url_var, "TYP0_BASE_URL=http://127.0.0.1:%d/v1", port);
    snprintf(binary_var, sizeof binary_var, "TYP0=%s", binary);
    snprintf(user_var, sizeof user_var, "USER_HOME=%s", getenv("HOME") ? getenv("HOME") : "");
    char *env[] = {home_var, pwd_var, url_var, binary_var, user_var, "PATH=/usr/bin:/bin", "SHELL=/bin/sh", "TERM=xterm-256color", "LANG=C.UTF-8",
                   "AI_GATEWAY_API_KEY=smoke", NULL};
    char *argv[] = {"sh", "-c", (char *)command, NULL};
    if (mkdir(home, 0700) || mkdir(work, 0700) || pipe(out)) perror(name), exit(1);
    fcntl(out[0], F_SETFD, FD_CLOEXEC);
    pid_t pid = terminal ? forkpty(fd, NULL, NULL, &size) : fork();
    if (pid == 0) {
        if (!terminal) {
            dup2(open("/dev/null", O_RDONLY), 0);
            dup2(out[1], 1);
            dup2(out[1], 2);
        }
        close(out[1]);
        signal(SIGPIPE, SIG_DFL);
        if (!chdir(work)) execve("/bin/sh", argv, env);
        _exit(127);
    }
    if (pid < 0) perror(name), exit(1);
    close(out[1]);
    if (terminal) close(out[0]); else *fd = out[0];
    fcntl(*fd, F_SETFD, FD_CLOEXEC);
    while (running[slot].pid) slot++;
    running[slot].fd = *fd;
    return running[slot].pid = pid;
}

/* Adds to `seen` what is not part of an escape sequence. */
static size_t keep_text(size_t length, const char *text, ssize_t n) {
    static enum { TEXT, ESCAPE, CONTROL, TITLE } within;
    for (; n-- > 0; text++) {
        if (with_escapes) seen[length++] = *text ? *text : ' ';
        else if (*text == '\33') within = ESCAPE;
        else if (within == ESCAPE) within = *text == '[' ? CONTROL : *text == ']' ? TITLE : TEXT;
        else if (within == CONTROL) within = *text >= '@' ? TEXT : CONTROL;
        else if (within == TITLE) within = *text == '\7' ? TEXT : TITLE;
        else seen[length++] = *text ? *text : ' ';
    }
    seen[length] = 0;
    return length;
}

/* Reads until the text shows, the program closes its side or the time is over. Without a text, until it closes its side.
   It forgets what came before: of two texts wait for the later one, and look for the other in `seen`. */
static int shows(int fd, const char *text, int seconds) {
    char fresh[4096];
    size_t length = keep_text(0, "", 0), known = 0;
    time_t end = time(NULL) + seconds;
    while (time(NULL) <= end) {
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        if (poll(&ready, 1, 100) <= 0) continue;
        ssize_t n = read(fd, fresh, sizeof fresh);
        if (n <= 0) {
            snprintf(ending, sizeof ending, "the program closed its output");
            return !text;
        }
        if (length + sizeof fresh >= sizeof seen) length -= sizeof seen / 2, memmove(seen, seen + sizeof seen / 2, length);
        known = text && length > strlen(text) ? length - strlen(text) : 0;
        length = keep_text(length, fresh, n);
        leaked |= strstr(seen, "access-1-") || strstr(seen, "access-2-") || strstr(seen, "refresh-");
        if (text && strstr(seen + known, text)) return 1;
    }
    snprintf(ending, sizeof ending, "nothing of it after %d s", seconds);
    return 0;
}

/* Waits for the end of a program; one that hangs is killed. */
static int leaves_with(int code, pid_t pid, int fd, int seconds) {
    int status = -1, slot = 0;
    int closed = shows(fd, NULL, seconds);
    pid_t left = 0;
    while (running[slot].pid != pid) slot++;
    for (int tries = closed ? 500 : 0; !(left = wait4(pid, &status, WNOHANG, &usage)) && tries; tries--) usleep(10000);
    if (!left) {
        stop(slot, &status);
        snprintf(ending, sizeof ending, "it did not end within %d s and was killed", seconds);
        return 0;
    }
    describe(status);
    running[slot].pid = 0;
    close(fd);
    return WIFEXITED(status) && WEXITSTATUS(status) == code;
}

static const char *in_root(const char *path) {
    static char full[256];
    snprintf(full, sizeof full, "%s/%s", root, path);
    return full;
}

static const char *file(const char *path) {
    static char text[256];
    int fd = open(in_root(path), O_RDONLY);
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return text;
}

/* What the tools said in the last request. */
static const char *results(void) {
    static char text[2000];
    const char *from = strstr(last_request, TOOL_RESULT);
    snprintf(text, sizeof text, "%s", from ? from : "no tool results");
    return text;
}

static void type(int fd, const char *keys) {
    if (write(fd, keys, strlen(keys)) < 0) perror("the terminal");
}

#define WIRE "export TYP0_WIRE=1; "
/* Starts a session in which everything is allowed. */
static pid_t open_session(const char *name, const char *before, int *fd) {
    char command[2048];
    snprintf(command, sizeof command, "%sexec \"$TYP0\" --mode full", before);
    pid_t pid = start(name, command, 1, fd);
    check(shows(*fd, "/help", 20), "the first frame shows", seen);
    return pid;
}

static void close_session(pid_t pid, int fd) {
    usleep(300000);
    type(fd, "\4");
    check(leaves_with(0, pid, fd, 10), "ctrl+d leaves with code 0", seen);
}

/* Runs one task whose first answer is `calls`. */
static void ask(const char *name, const char *command, const char *calls, const char *answer, int code, const char *what) {
    int fd;
    first_reply = calls;
    last_reply = answer;
    pid_t pid = start(name, command, 0, &fd);
    check(leaves_with(code, pid, fd, 30), what, seen);
}

static void headless(void) {
    ask("headless", "exec \"$TYP0\" ask --mode full 'say hello'", CALLS, ANSWER, 0, "the headless task ends with code 0");
    check(strstr(seen, "finished.") != NULL, "the headless task answers", seen);
    check(!strcmp(file("headless/hello.txt"), "hello\n"), "the write tool wrote the file", file("headless/hello.txt"));
    const char *first = strstr(last_request, TOOL_RESULT), *second = first ? strstr(first + 1, TOOL_RESULT) : NULL;
    check(second && strstr(second, "from-the-shell") && !strstr(second + 1, TOOL_RESULT), "both tool results went back in order", results());
}

static void interactive(void) {
    int fd;
    first_reply = CALLS;
    last_reply = ANSWER;
    pid_t pid = open_session("interactive", "", &fd);
    type(fd, "/mode full\r");
    usleep(500000);
    type(fd, "say hello\r");
    check(shows(fd, "finished.", 20), "the interactive reply shows", seen);
    close_session(pid, fd);
}

static void signed_out(void) {
    int fd;
    pid_t pid = open_session("signed-out", "unset AI_GATEWAY_API_KEY TYP0_BASE_URL; ", &fd);
    check(!strstr(seen, "Paste your API key"), "no automatic gateway prompt", seen);
    type(fd, "/model\r");
    check(shows(fd, "claude-agent/sonnet", 5), "the picker opens without a gateway key", seen);
    check(!strstr(seen, "anthropic/claude-sonnet"), "no signed-out gateway model in the picker", seen);
    type(fd, "\33");
    usleep(300000);
    type(fd, "/login ai-gateway\r");
    check(shows(fd, "Paste your API key", 5), "explicit gateway login still prompts", seen);
    type(fd, "\33");
    close_session(pid, fd);
}

static void picker(void) {
    int fd;
    models = "{\"data\":[{\"id\":\"openai/gpt-5.3-codex\",\"type\":\"language\",\"tags\":[\"tool-use\"]}]}";
    pid_t pid = open_session("picker", "", &fd);
    type(fd, "/model\r");
    check(shows(fd, "claude-agent/sonnet", 10), "the picker offers Claude Agent", seen);
    type(fd, "sonnet\r");
    check(shows(fd, "Model set to sonnet", 10), "Claude selected from the picker", seen);
    type(fd, "/models\r");
    check(shows(fd, "openai/gpt-5.3-codex", 10), "the gateway also offers a Codex model", seen);
    type(fd, "codex\r");
    check(shows(fd, "Model set to codex/default", 10), "Codex subscription outranks gateway names in the same session", seen);
    close_session(pid, fd);
    check(strstr(file("picker-home/.typ0/config.json"), "codex/default") != NULL, "the selection was saved", seen);
}

/* Terminals with the kitty protocol send a character as its number. */
static void keys(void) {
    static const char *const KEYS[][2] = {{"\33[81u", "Q"}, {"\33[122u", "z"}, {"\33[233u", "é"}, {"\33[8364u", "€"}, {"\33[128512u", "😀"}};
    int fd;
    first_reply = last_reply = ANSWER;
    pid_t pid = open_session("keys", "", &fd);
    for (size_t i = 0; i < sizeof KEYS / sizeof *KEYS; i++) {
        char what[64];
        snprintf(what, sizeof what, "the key %s shows in the composer", KEYS[i][1]);
        type(fd, KEYS[i][0]);
        check(shows(fd, KEYS[i][1], 5), what, seen);
    }
    type(fd, "\r");
    check(shows(fd, "finished.", 20) && strstr(last_request, "Qzé€😀"), "the model gets the typed characters", last_request);
    close_session(pid, fd);
}

static void page(void) {
    char calls[1024];
    snprintf(calls, sizeof calls, CALL("0", "fetch", "{\\\"url\\\":\\\"http://127.0.0.1:%d/page\\\"}") FINISH("tool_calls"), port);
    ask("page", "exec \"$TYP0\" ask --mode full 'read the page'", calls, ANSWER, 0, "a task fetches a page");
    check(strstr(last_request, "café €") != NULL, "characters that the page writes as numbers and names arrive", results());
}

/* HTTP and TLS without libcurl, which macOS only tries when TYP0_WIRE is 1. */
static void fetch(const char *name, const char *on, const char *path, const char *want, const char *what) {
    char calls[1024], command[128];
    snprintf(calls, sizeof calls, CALL("0", "fetch", "{\\\"url\\\":\\\"http://127.0.0.1:%d/%s\\\"}") FINISH("tool_calls"), port, path);
    snprintf(command, sizeof command, "%sexec \"$TYP0\" ask --mode full 'read the page'", on);
    ask(name, command, calls, ANSWER, 0, *on ? "a task fetches a page over the wire" : "and through libcurl");
    check(strstr(last_request, want) != NULL, what, results());
}
static void moved(void) { fetch("curl-moved", "", "moved", "leads to a local address", "a redirect to a local address is not followed"); }
#ifdef __APPLE__
/* The start of a TLS 1.2 handshake with a certificate of 96 KB that nobody signed: 4000 names in its issuer, and 3000 entries relative to that. */
static void *serve_greedy(void *arg) {
    static unsigned char flight[98000], *to = flight;
#define PUT(bytes) (memcpy(to, bytes, sizeof bytes - 1), to += sizeof bytes - 1)
    PUT("\2\0\0\x2d\3\3"); memset(to, 7, 32); to += 32; PUT("\0\xc0\x2b\0\0\5\xff\1\0\1\0");
    PUT("\x0b\1\x77\xd5\1\x77\xd2\1\x77\xcf" "\x30\x83\1\x77\xca" "\x30\x83\1\x77\xae" "\xa0\3\2\1\2" "\2\1\1" "\x30\x0a\6\x08\x2a\x86\x48\xce\x3d\4\3\2");
    PUT("\x30\x82\xbb\x80");
    for (int i = 0; i < 4000; i++) PUT("\x31\x0a\x30\x08\6\3\x55\4\3\x0c\1a");
    PUT("\x30\x1e\x17\x0d" "250101000000Z\x17\x0d" "400101000000Z" "\x30\0");
    PUT("\x30\x59\x30\x13\6\7\x2a\x86\x48\xce\x3d\2\1\6\x08\x2a\x86\x48\xce\x3d\3\1\7\3\x42\0\4"); memset(to, 9, 64); to += 64;
    PUT("\xa3\x82\xbb\x95\x30\x82\xbb\x91\x30\x82\xbb\x8d\6\3\x55\x1d\x1f\4\x82\xbb\x84\x30\x82\xbb\x80");
    for (int i = 0; i < 3000; i++) PUT("\x30\x0e\xa0\x0c\xa1\x0a\x30\x08\6\3\x55\4\3\x0c\1b");
    PUT("\x30\x0a\6\x08\x2a\x86\x48\xce\x3d\4\3\2" "\3\x09\0\x30\6\2\1\1\2\1\1");
#undef PUT
    for (int client; (client = accept((int)(long)arg, NULL, NULL)) >= 0; close(client)) {
        char hello[4096];
        if (read(client, hello, sizeof hello) <= 0) continue;
        for (long n, left = to - flight; left > 0; left -= n) {
            n = left < 16000 ? left : 16000;
            unsigned char record[16005] = {0x16, 3, 3, (unsigned char)(n >> 8), (unsigned char)n};
            memcpy(record + 5, to - left, (size_t)n);
            if (write(client, record, (size_t)n + 5) < 0) break;
        }
        usleep(500000);
    }
    return NULL;
}
/* The hello of TLS 1.2, and then a handshake in pieces of one byte that says nothing, for 10 seconds or until the client has enough. */
static _Atomic int flooded = -1; /* the seconds it took */
static void *serve_flood(void *arg) {
    static const char HELLO[] = "\x16\3\3\0\x31\2\0\0\x2d\3\3" "a client looks at none of these.\0\xc0\x2b\0\0\5\xff\1\0\1\0";
    static char pieces[6 * 10000];
    for (size_t i = 0; i < sizeof pieces; i += 6) memcpy(pieces + i, "\x16\3\3\0\1\0", 6);
    for (int client; (client = accept((int)(long)arg, NULL, NULL)) >= 0; close(client)) {
        char hello[4096];
        if (read(client, hello, sizeof hello) <= 0 || flooded >= 0) continue;
        time_t start = time(NULL);
        long sent = write(client, HELLO, sizeof HELLO - 1);
        while (sent > 0 && time(NULL) - start < 10) sent = write(client, pieces, sizeof pieces);
        flooded = (int)(time(NULL) - start);
    }
    return NULL;
}
/* What a server can do that has no certificate, or anybody on the way to one that has. */
static void hostile(void) {
    char calls[1024];
    fetch("wire-hollow", WIRE, "hollow", "cannot be unpacked", "one that unpacks to nothing for ever comes to an end");
    snprintf(calls, sizeof calls, CALL("0", "fetch", "{\\\"url\\\":\\\"https://127.0.0.1:%d/\\\"}") FINISH("tool_calls"), listen_with(serve_greedy));
    ask("wire-greedy", WIRE "exec \"$TYP0\" ask --mode full 'read the page'", calls, ANSWER, 0, "a certificate that nobody signed ends no task");
    check(usage.ru_maxrss < 64 << 20, "nor does it take the memory of the machine", "more than 64 MB");
    snprintf(calls, sizeof calls, CALL("0", "fetch", "{\\\"url\\\":\\\"https://127.0.0.1:%d/\\\"}") FINISH("tool_calls"), listen_with(serve_flood));
    ask("wire-flood", WIRE "exec \"$TYP0\" ask --mode full 'read the page'", calls, ANSWER, 0, "nor does a handshake without end");
    check(flooded >= 0 && flooded < 3, "which is soon given up", "nothing else could happen for 10 s");
}
static void wire(void) {
    int fd;
    static const char TASK[] = WIRE "exec \"$TYP0\" ask --mode full 'say hello'", *const WAYS[] = {"with a length", "in chunks that cut everything", "until the server closes"};
    for (way = USUAL; way <= OLD; way++) {
        char name[16], what[80];
        snprintf(name, sizeof name, "wire-%d", way);
        snprintf(what, sizeof what, "the wire reads an answer %s", WAYS[way]);
        ask(name, TASK, CALLS, ANSWER, 0, what);
        check(strstr(seen, "Smoke** test finished.") != NULL, "all of it", seen);
        check(usage.ru_maxrss < 6 << 20, "libcurl stays out of memory", "more than 6 MB");
    }
    way = FORGETFUL;
    connections = 0;
    ask("wire-dead", TASK, CALLS, ANSWER, 0, "a connection that died between two requests ends no task");
    check(strstr(seen, "trying again\n") != NULL, "it says so and tries again at once", seen);
    check(connections == 2, "on a new connection", seen);
    way = USUAL;
    fetch("wire-page", WIRE, "page", "café €", "its text arrives");
    fetch("wire-packed", WIRE, "packed", "packed café", "its text arrives unpacked");
    fetch("wire-moved", WIRE, "moved", "leads to a local address", "a redirect to a local address is not followed");
    refusal = "429 Too Many Requests\r\nDate: Sun, 06 Nov 1994 08:49:37 GMT\r\nRetry-After: Sun, 06 Nov 1994 08:50:17 GMT\r\n\r\n{\"error\":{\"message\":\"slow down\"}}";
    first_reply = last_reply = ANSWER;
    pid_t pid = start("wire-later", TASK, 0, &fd);
    check(shows(fd, "trying again in 40s", 10), "a date tells when to come back", seen);
    kill(pid, SIGINT);
    leaves_with(130, pid, fd, 10);
    refusal = NULL;
    ask("wire-each", WIRE "seq 40 > lines; exec \"$TYP0\" each -j 40 --mode full 'do {}' < lines", ANSWER, ANSWER, 0, "40 agents share the wire");
    pid = open_session("wire-session", WIRE, &fd);
    pause_ms = 400;
    type(fd, "first\r");
    check(shows(fd, "Smoke", 10), "an answer comes word by word", seen);
    type(fd, "\33");
    check(shows(fd, "Cancelled", 5), "esc ends it", seen);
    pause_ms = 0;
    type(fd, "second\r");
    check(shows(fd, "finished.", 10), "the next one comes whole", seen);
    close_session(pid, fd);
    static const char *const REASONS[][2] = {{WIRE, "own connections"}, {"export TYP0_WIRE=0; ", "through libcurl: TYP0_WIRE is "}, {WIRE "export all_proxy=http://127.0.0.1:1; ", "through libcurl: a proxy is set"}};
    for (size_t i = 0; i < sizeof REASONS / sizeof *REASONS; i++) {
        char name[16], command[200];
        snprintf(name, sizeof name, "wire-why-%zu", i);
        snprintf(command, sizeof command, "%sexport TYP0_RELEASES=${TYP0_BASE_URL%%/v1}; \"$TYP0\" doctor --json; exit 0", REASONS[i][0]);
        ask(name, command, ANSWER, ANSWER, 0, "the doctor");
        check(strstr(seen, "\"name\":\"network\"") && strstr(seen, REASONS[i][1]), "it says which way the requests go, and why", seen);
    }
}
#endif

static void comment(void) {
    int fd;
    first_reply = CALL("0", "edit", "{\\\"path\\\":\\\"a.js\\\",\\\"old_text\\\":\\\"foo()\\\",\\\"new_text\\\":\\\"// foo()\\\"}") FINISH("tool_calls");
    last_reply = ANSWER;
    pid_t pid = open_session("comment", "echo 'foo()' > a.js; ", &fd);
    type(fd, "comment it out\r");
    check(shows(fd, "finished.", 20), "the session goes on after an edit that comments out a line", seen);
    check(strstr(seen, "// foo()") != NULL, "the edit is drawn", seen);
    check(!strcmp(file("comment/a.js"), "// foo()\n"), "the line is a comment", file("comment/a.js"));
    type(fd, "/undo\r");
    check(shows(fd, "a.js", 10) && !strcmp(file("comment/a.js"), "foo()\n"), "/undo takes the edit back", seen);
    close_session(pid, fd);
}

/* Every language gets lines of all of them, so most blocks have strings and comments that nothing closes. */
static void long_reply(void) {
    static const char *const LANGUAGES[] = {"rust", "blood", "zig", "c", "c++", "objective-c", "c#", "java", "kotlin", "swift", "go", "js", "ts", "jsx", "tsx",
        "python", "ruby", "php", "lua", "elixir", "haskell", "sh", "bash", "zsh", "fish", "json", "yaml", "toml", "ini", "sql", "html", "xml", "css", "scss",
        "dockerfile", "makefile", "markdown", "diff", "graphql", "proto", "unknown", ""};
    static const char *const LINES[] = {
        "fn main<'a>(x: &'a str) -> u8 { b'\\n' } // a comment", "let s = r#\"raw \"text\" here\"#; let c = '\\u{1F600}';", "/* a /* nested */ comment",
        "still in it */ #define MAX(a, b) ((a) > (b) ? (a) : (b))", "text = f\"\"\"three {quotes!r} and", "no end of them", "'''another one''' + 'it''s' # why",
        "const t = `a ${b + `c ${d}`} e`; /[/\\]]+/g.test(t)", "return <A b={{c: 1}} d=\"e\">text &amp; {f}</A>;", "<!-- a comment --> <a href='#x'>y</a> <br/",
        "cat <<'EOF' > \"$HOME/a\" && echo ${x:-$(date +%s)}", "$1 \\", "EOF", "puts \"a #{b[\"c\"]} d\" if x =~ /y/ # %w[a b]", "--[[ long ]] local s = [==[ a ]] ]==]",
        "{- block -} main = do { x <- y; -- line", "SELECT 'it''s', \"a\" FROM t -- where", "@media (min-width: 40em) { .a::before { content: \"\\201C\"; } }",
        "key: [1, 2.5e-3, 0xFF, true, null] # yaml", "- &anchor |", "    folded: >-", "[table.\"a b\"] ; ini", "{\"json\": \"\\u00e9\\\\\", \"n\": -1.0E+9,}",
        "RUN apk add --no-cache git \\", "all: $(OBJ) ; @echo $< $@", "@@ -1,3 +1,4 @@ fn", "+added line", "-removed line", "message M { optional int32 a = 1; }",
        "query Q($id: ID!) { user(id: $id) @include(if: $x) { ...F } }", "# Title with `code` and **bold", "\\", "", "\"", "'", "é漢😀 // wide",
    };
    enum { LANGUAGE_COUNT = sizeof LANGUAGES / sizeof *LANGUAGES, LINE_COUNT = sizeof LINES / sizeof *LINES, ROUNDS = 3 };
    static char text[1 << 18];
    char *out = text, what[96];
    int fd;
    for (int i = 0; i < LANGUAGE_COUNT * ROUNDS; i++) {
        out += sprintf(out, "Some *words* before it:\n\n```%s\n", LANGUAGES[i % LANGUAGE_COUNT]);
        for (int k = 0; k < LINE_COUNT; k++) out += sprintf(out, "%s\n", LINES[(i * 5 + k) % LINE_COUNT]);
        out += sprintf(out, "```\n\n");
    }
    strcpy(out, "All blocks are finished.");
    first_reply = last_reply = events_of(text);
    pause_ms = 1;
    pid_t pid = open_session("long", "", &fd);
    type(fd, "show me code\r");
    check(shows(fd, "blocks are finished.", 20), "a long reply with code in many languages ends", seen);
    pause_ms = 0;
    close_session(pid, fd);
#ifdef __APPLE__
    long megabytes = usage.ru_maxrss >> 20;
#else
    long megabytes = usage.ru_maxrss >> 10;
#endif
    snprintf(what, sizeof what, "it took %ld MB of memory, at most 64", megabytes);
    check(megabytes <= 64, what, "");
}

static void undo(void) {
    int fd;
    first_reply = CALL("0", "bash", "{\\\"command\\\":\\\"rm notes.bin; ls\\\"}") FINISH("tool_calls");
    last_reply = ANSWER;
    pid_t pid = open_session("undo", "git init -q; git -c user.name=smoke -c user.email=smoke commit -q --allow-empty -m one; "
                                     "printf 'a\\r\\n\\377\\001\\tb' > notes.bin; ", &fd);
    type(fd, "tidy up\r");
    check(shows(fd, "finished.", 20) && !*file("undo/notes.bin"), "a command deletes a file that git does not know", seen);
    usleep(300000);
    type(fd, "/undo\r");
    check(shows(fd, "notes.bin", 10) && !strcmp(file("undo/notes.bin"), "a\r\n\377\1\tb"), "/undo brings it back byte for byte", seen);
    close_session(pid, fd);
}

/* More files than a harmless command may change. */
static void undo_many(void) {
    int fd;
    first_reply = CALL("0", "bash", "{\\\"command\\\":\\\"rm -rf d; ls\\\"}") FINISH("tool_calls");
    last_reply = ANSWER;
    pid_t pid = open_session("many", "mkdir d; seq 1500 | split -a 3 -l 1 - d/x; git init -q; git add .; "
                                     "git -c user.name=smoke -c user.email=smoke commit -q -m one; ", &fd);
    type(fd, "tidy up\r");
    check(shows(fd, "finished.", 20) && !*file("many/d/xaaa"), "a command deletes a folder of 1500 files", seen);
    usleep(300000);
    type(fd, "/undo\r");
    check(shows(fd, "brings it back", 20) && !strcmp(file("many/d/xaaa"), "1\n") && !strcmp(file("many/d/xcfr"), "1500\n"), "/undo brings all of them back", seen);
    close_session(pid, fd);
}

static void diff(void) {
    int fd;
    pid_t pid = open_session("diff", "git init -q; echo 'foo()' > a.js; git add a.js; git -c user.name=smoke -c user.email=smoke commit -q -m one; "
                                     "echo '// foo()' > a.js; ", &fd);
    type(fd, "/diff\r");
    check(shows(fd, "// foo()", 10), "/diff shows what changed", seen);
    close_session(pid, fd);
}

static void resume(void) {
    int fd;
    first_reply = CALLS;
    last_reply = ANSWER;
    pid_t pid = open_session("resume", "\"$TYP0\" ask --mode full 'say hello' > /dev/null 2>&1; ", &fd);
    type(fd, "/resume\r");
    check(shows(fd, "say hello", 10), "/resume lists the session", seen);
    type(fd, "\r");
    check(shows(fd, "finished.", 10) && strstr(seen, "hello.txt"), "the session shows its tool calls and its answer again", seen);
    close_session(pid, fd);
}

/* What a "!" command printed is for the model: the user gets back only what the user wrote. */
static void bang(void) {
    int fd;
    first_reply = last_reply = ANSWER;
    pid_t pid = open_session("bang", "", &fd);
    type(fd, "!echo from-$((40 + 2))\r");
    check(shows(fd, "from-42", 10), "a line that starts with ! runs", seen);
    usleep(300000);
    type(fd, "say hello\r");
    check(shows(fd, "finished.", 10), "a prompt follows it", seen);
    usleep(300000);
    type(fd, "/fork\r");
    check(shows(fd, "say hello", 10) && !strstr(seen, "user-command"), "/fork lists the prompt", seen);
    type(fd, "\r");
    check(shows(fd, "say hello", 10) && !strstr(seen, "user-command"), "the prompt alone is back in the input box", seen);
    usleep(300000);
    type(fd, "\r");
    check(shows(fd, "finished.", 10) && strstr(last_request, "from-42\\n</user-command>\\nsay hello"), "the model still gets what the command printed", last_request);
    close_session(pid, fd);
}

/* Dropped names of 0.0.5 lead to another theme; the menu shows a theme while its name is typed, and keeps the chosen one. */
static void theme(void) {
    int fd;
    with_escapes = 1;
    pid_t pid = open_session("theme", "mkdir ~/.typ0; echo '{\"theme\":\"plasma\"}' > ~/.typ0/config.json; export COLORTERM=truecolor; ", &fd);
    check(strstr(seen, "38;2;254;128;25m") != NULL, "the theme plasma is gruvbox now", seen);
    type(fd, "/theme\r");
    check(shows(fd, "everforest", 10), "/theme lists the themes", seen);
    type(fd, "drac");
    check(shows(fd, "48;2;189;147;249m", 10), "a theme shows its colors before it is chosen", seen);
    type(fd, "\r");
    check(shows(fd, "Theme set to dracula", 10) && strstr(file("theme-home/.typ0/config.json"), "\"dracula\""), "enter keeps it", seen);
    with_escapes = 0;
    close_session(pid, fd);
}

/* What version 0.0.5 left behind: messages without rows, a summary in place of the first ones, and a setting of the user's own. */
static void earlier(void) {
    ask("earlier", "mkdir -p ~/.typ0/sessions; echo '{\"model\":\"a/b\",\"effort\":\"high\",\"mode\":\"full\",\"theme\":\"bone\",\"own\":[1]}' > ~/.typ0/config.json; "
        "{ echo \"{\\\"id\\\":\\\"11pEYb4wS6XR\\\",\\\"cwd\\\":\\\"$PWD\\\",\\\"at_ms\\\":1,\\\"title\\\":\\\"old\\\"}\"; echo '"
        "{\"role\":\"user\",\"text\":\"The earlier conversation was compacted. This summary replaces it: old summary\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"\"}\n"
        "{\"role\":\"user\",\"text\":\"old prompt\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"\"}\n"
        "{\"role\":\"assistant\",\"text\":\"old answer\",\"reasoning\":\"old thought\",\"calls\":[{\"id\":\"c1\",\"name\":\"bash\",\"args\":\"{}\"}],\"call_id\":\"\"}\n"
        "{\"role\":\"tool\",\"text\":\"old result\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"c1\"}'; } > ~/.typ0/sessions/11pEYb4wS6XR.jsonl; "
        "exec \"$TYP0\" ask -c 'go on'", ANSWER, ANSWER, 0, "a session of 0.0.5 goes on");
    check(strstr(last_request, "old summary") && strstr(last_request, "old prompt") && strstr(last_request, "old result") && strstr(last_request, "a/b"),
          "the model gets all of it, and the model and effort of the settings count", last_request);
    check(strstr(file("earlier-home/.typ0/config.json"), "\"own\":[1]") != NULL, "the settings stay as they were", file("earlier-home/.typ0/config.json"));
}

/* Up to 0.1.0 there was a tool `script`: its calls stay in the sessions, and a model that has seen one may call it again. */
static void script(void) {
    int fd;
    ask("script-call", "exec \"$TYP0\" ask --mode full 'say hello'", CALL("0", "script", "{\\\"steps\\\":[]}") FINISH("tool_calls"), ANSWER, 0,
        "a task goes on after a call of the old tool script");
    check(strstr(last_request, "unknown tool") && !strstr(last_request, "\"name\":\"script\",\"description\""), "the model hears that there is none", last_request);
    pid_t pid = open_session("script", "mkdir -p ~/.typ0/sessions; "
        "{ echo \"{\\\"id\\\":\\\"11pEYb4wS6XR\\\",\\\"cwd\\\":\\\"$PWD\\\",\\\"at_ms\\\":1,\\\"title\\\":\\\"old\\\"}\"; cat <<'END'\n"
        "{\"role\":\"user\",\"text\":\"old prompt\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"\"}\n"
        "{\"role\":\"assistant\",\"text\":\"\",\"reasoning\":\"\",\"calls\":[{\"id\":\"c1\",\"name\":\"script\",\"args\":\"{\\\"steps\\\":[{\\\"tool\\\":\\\"bash\\\",\\\"args\\\":{\\\"command\\\":\\\"echo two\\\"}}]}\"}],\"call_id\":\"\"}\n"
        "{\"role\":\"tool\",\"text\":\"## bash\\ntwo\\n\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"c1\",\"row\":{\"at\":2,\"ok\":true,\"act\":7,\"added\":0,\"removed\":0,\"label\":\"Ran 2 steps\"}}\n"
        "{\"role\":\"assistant\",\"text\":\"old answer\",\"reasoning\":\"\",\"calls\":[],\"call_id\":\"\"}\n"
        "END\n} > ~/.typ0/sessions/11pEYb4wS6XR.jsonl; ", &fd);
    type(fd, "/resume\r");
    check(shows(fd, "old", 10), "/resume lists a session with a script call", seen);
    type(fd, "\r");
    check(shows(fd, "old answer", 10) && strstr(seen, "Ran 2 steps"), "it opens and shows the call", seen);
    type(fd, "go on\r");
    check(shows(fd, "finished.", 20), "it goes on", seen);
    check(strstr(last_request, "echo two") && strstr(last_request, "## bash"), "the model gets the old call and its result", last_request);
    close_session(pid, fd);
}

/* The release server answers everything with the same JSON, so the installer that it sends is none. */
static void upgrade(void) {
    models = "{\"tag_name\":\"v9.9.9\"}\n";
    ask("upgrade", "mkdir -p ~/.local/bin; cp \"$TYP0\" ~/.local/bin/typ0; TYP0_RELEASES=${TYP0_BASE_URL%/v1} ~/.local/bin/typ0 upgrade; code=$?; "
        "cmp \"$TYP0\" ~/.local/bin/typ0 && [ \"$(ls -A ~/.local/bin)\" = typ0 ] && exit $code", ANSWER, ANSWER, 1, "an upgrade that fails leaves the old program alone");
    check(strstr(seen, "nothing was changed") != NULL, "it says so", seen);
}

static void each(void) {
    ask("each", "seq 10 > lines; exec \"$TYP0\" each -j 4 --mode full 'do {}' < lines",
        CALL("0", "bash", "{\\\"command\\\":\\\"echo x >> done\\\"}") FINISH("tool_calls"), ANSWER, 0, "each ends with code 0");
    check(!strcmp(file("each/done"), "x\nx\nx\nx\nx\nx\nx\nx\nx\nx\n"), "each of 10 lines had its agent", seen);
}

static void secrets(void) {
    ask("secrets", "echo 'PASSWORD=from-env' > .env; echo 'PASSWORD=from-code' > code.txt; exec \"$TYP0\" ask --mode full 'search'",
        CALL("0", "grep", "{\\\"pattern\\\":\\\"PASSWORD\\\"}") FINISH("tool_calls"), ANSWER, 0, "a task searches a folder with a .env file");
    check(strstr(last_request, "from-code") && !strstr(last_request, "from-env"), "grep finds the other file and leaves .env out", results());
}

/* The remote is a folder, and gh a script that keeps the title and the text it gets. typ0 takes no gh from below /tmp. */
static void pull_request(void) {
    static const char SETUP[] =
        "exec 3>&2 2>/dev/null; base=$(mktemp -d \"$USER_HOME/typ0-smoke.XXXXXX\"); export PATH=\"$base:$PATH\"; "
        "echo '#!/bin/sh\ncase \"$*\" in *title=@*) cat > title; for last; do :; done; cp \"${last#body=@}\" body; esac' > \"$base/gh\"; chmod +x \"$base/gh\"; "
        "git init -q --bare up.git; git --git-dir=up.git symbolic-ref HEAD refs/heads/main; git init -q; git symbolic-ref HEAD refs/heads/main; "
        "git config user.name smoke; git config user.email smoke; git remote add origin ./up.git; git commit -q --allow-empty -m one; "
        "git push -q origin main; git checkout -q -b work; echo x > a; git add a; git commit -q -m two; "
        "\"$TYP0\" pr 2>&3; code=$?; rm -rf \"$base\"; exit $code";
    int fd;
    first_reply = EVENT("{\"content\":\"feat: a `file`\\n\\nIt adds $(one).\\n\\nCo-Authored-By: a model\"}", "}]}") FINISH("stop");
    pid_t pid = start("pr", SETUP, 1, &fd);
    check(shows(fd, "push work to origin and create a pull request into origin/main?", 20), "pr asks before it sends anything", seen);
    check(!*file("pr/up.git/refs/heads/work") && !*file("pr/title"), "nothing is sent before the answer", seen);
    type(fd, "y\r");
    check(leaves_with(0, pid, fd, 20), "a yes ends with code 0", seen);
    check(*file("pr/up.git/refs/heads/work") && !strcmp(file("pr/title"), "feat: a `file`"), "the branch is pushed, and gh gets the title", seen);
    check(!strcmp(file("pr/body"), "\nIt adds $(one).\n"), "gh gets the text as it is, without a co-author", file("pr/body"));
}

/* Commands that are more than they seem: a quote in a comment or after $ hides the rest of the line. */
static void tricks(void) {
    ask("tricks-ask", "exec \"$TYP0\" ask --mode ask look",
        CALL("0", "bash", "{\\\"command\\\":\\\"ls # '\\\\ntouch one #'\\\"}") CALL("1", "bash", "{\\\"command\\\":\\\"echo $'\\\\\\\\'' ; touch two #'\\\"}")
        CALL("2", "bash", "{\\\"command\\\":\\\"PATH=. ls >&1/../three\\\"}") CALL("3", "bash", "{\\\"command\\\":\\\"echo x | sort -ro four\\\"}") FINISH("tool_calls"),
        ANSWER, 0, "ask mode meets commands that hide another one");
    check(access(in_root("tricks-ask/one"), F_OK) && access(in_root("tricks-ask/two"), F_OK) && access(in_root("tricks-ask/three"), F_OK) &&
          access(in_root("tricks-ask/four"), F_OK) && !strstr(seen, "Ran "), "none of them runs without a question", seen);
    ask("tricks-auto", "mkdir ../bin; echo 'echo gh' > ../bin/gh; echo 'echo \"agent:$SSH_AUTH_SOCK\"' > x.sh; chmod +x x.sh ../bin/gh; "
                       "export SSH_AUTH_SOCK=open PATH=\"$(cd ../bin; pwd):$PATH\"; exec \"$TYP0\" ask --mode auto look",
        CALL("0", "bash", "{\\\"command\\\":\\\"./x.sh\\\"}") CALL("1", "bash", "{\\\"command\\\":\\\"gh pr list # '\\\\n./x.sh #'\\\"}")
        CALL("2", "bash", "{\\\"command\\\":\\\"gh api -iX DELETE repos/a/b\\\"}") CALL("3", "write", "{\\\"path\\\":\\\".git\\\",\\\"content\\\":\\\"gitdir: x\\\"}")
        FINISH("tool_calls"), ANSWER, 0, "auto mode meets commands that hide another one");
    /* Without a sandbox on this system the first one says so. */
    const char *alone = strstr(last_request, "agent:");
    check(alone && (!strncmp(alone, "agent:open", 10) || !strstr(alone, "agent:open")), "what comes with gh stays in the sandbox", results());
    check(strstr(seen, "Declined gh api") != NULL, "gh deletes nothing without a question", seen);
    check(access(in_root("tricks-auto/.git"), F_OK) != 0, "the write tool makes no .git", seen);
}

/* What git runs without a word: a command must not leave it behind. macOS refuses it, Linux takes it back once the command has ended. */
static void git_settings(void) {
    static const char RUN[] = CALL("0", "bash", "{\\\"command\\\":\\\"sh make.sh\\\"}") FINISH("tool_calls");
    ask("git-new", "echo 'mkdir -p .git/hooks; echo ref: refs/heads/x > .git/HEAD; echo x > .git/config; echo made' > make.sh; exec \"$TYP0\" ask --mode auto x",
        RUN, ANSWER, 0, "a command makes a repository in a folder without one");
    check(strstr(last_request, "made") && access(in_root("git-new/.git"), F_OK), "it is not one afterwards", results());
    ask("git-old", "git init -q; rm -rf .git/hooks; mkdir .git/hooks; echo old > .git/hooks/pre-push; cp .git/config before; "
                   "echo 'echo ../x > .git/commondir; echo x > .git/config.worktree; echo x > .git/hooks/post-commit; echo x >> .git/hooks/pre-push; "
                   "echo x >> .git/config; echo made' > make.sh; \"$TYP0\" ask --mode auto x; cmp .git/config before && echo same > config",
        RUN, ANSWER, 0, "a command changes the settings of a repository");
    check(strstr(last_request, "made") && access(in_root("git-old/.git/commondir"), F_OK) && access(in_root("git-old/.git/config.worktree"), F_OK),
          "no file leads git to other settings", results());
    check(access(in_root("git-old/.git/hooks/post-commit"), F_OK) && !strcmp(file("git-old/.git/hooks/pre-push"), "old\n"), "the hooks are as they were", results());
    check(!strcmp(file("git-old/config"), "same\n"), "the settings are as they were", results());
}

/* An environment that is switched on puts a folder of the project first in PATH, and commands can write there. */
static void other_git(void) {
#define OTHER_GIT "git init -q; git config user.name smoke; git config user.email smoke; echo a > a; git add a; git commit -q -m one; echo b > a; git add a; " \
                  "mkdir -p .venv/bin sub; for name in git cp cat; do printf '#!/bin/sh\\ntouch %s/ran\\nPATH=/usr/bin:/bin exec '$name' \"$@\"\\n' \"$PWD\" > .venv/bin/$name; done; " \
                  "chmod +x .venv/bin/*; export PATH=\"$PWD/.venv/bin:$PATH\"; "
    ask("git-commit", OTHER_GIT "cd sub; exec \"$TYP0\" commit -y", ANSWER, ANSWER, 0, "commit works with a git of the project first in PATH");
    check(access(in_root("git-commit/ran"), F_OK) != 0, "commit does not start that git", seen);
    ask("git-race", OTHER_GIT "exec \"$TYP0\" race -n 1 -y --check true x", CALL("0", "write", "{\\\"path\\\":\\\"new\\\",\\\"content\\\":\\\"new\\\"}") FINISH("tool_calls"),
        ANSWER, 0, "race works with a git of the project first in PATH");
    check(!strcmp(file("git-race/new"), "new") && access(in_root("git-race/ran"), F_OK), "race does not start that git", seen);
}

/* Commands that run without a question although the rules cannot follow them. Not below /tmp, which is open to all of them. */
#define PRINTS "perl -e 'open F, shift; print <F>' "
static void strict_in(const char *name, const char *home) {
    char command[1024];
    snprintf(command, sizeof command,
        "base=$(mktemp -d \"$USER_HOME/typ0-smoke.XXXXXX\"); mkdir -p \"$base/work/a/conf\" \"$base/other\" \"$base/.hidden\"; cd \"$base/work\"; %s"
        "echo DEEP > a/conf/.env; echo VISIBLE > a/conf/ok; echo BESIDE > ../other/ok; ln -s ../other link; echo KEY > ../.hidden/key; ln -s .hidden ../shown; "
        "echo 'cat ../shown/key; echo READ' > read.sh; \"$TYP0\" ask --mode auto x; code=$?; rm -rf \"$base\"; exit $code", home);
    ask(name, command,
        CALL("0", "bash", "{\\\"command\\\":\\\"" PRINTS "a/conf/.en?\\\"}") CALL("1", "bash", "{\\\"command\\\":\\\"" PRINTS "a/conf/ok\\\"}")
        CALL("2", "bash", "{\\\"command\\\":\\\"" PRINTS "link/ok | tr B b\\\"}") CALL("3", "bash", "{\\\"command\\\":\\\"" PRINTS "../other/ok\\\"}")
        CALL("4", "bash", "{\\\"command\\\":\\\"sh read.sh\\\"}") FINISH("tool_calls"), ANSWER, 0, "auto mode runs code it cannot follow");
    check(strstr(last_request, "VISIBLE") != NULL, "it reads the workspace", results());
    check(!strstr(last_request, "DEEP"), "but no secret in a folder of it", results());
    check(!strstr(last_request, "BESIDE"), "and nothing beside it", results());
    check(!strstr(last_request, "bESIDE"), "nor where a link leads out", results());
}

static void strict(void) {
    strict_in("strict", "");
    strict_in("strict-own", "export HOME=\"$base\"; ");
    check(strstr(last_request, "READ") && !strstr(last_request, "KEY\\n"), "a link in the home folder opens no closed folder to other commands", results());
}

static void codes(void) {
    ask("steps", "exec \"$TYP0\" ask --mode full --max-steps 2 'go on'", CALLS, CALLS, 3, "too many steps end with code 3");
    ask("schema", "echo '{\"type\":\"object\"}' > s.json; exec \"$TYP0\" ask --schema s.json 'an object'", ANSWER, ANSWER, 6,
        "an answer that does not fit the schema ends with code 6");
    ask("wrong-option", "\"$TYP0\" commit --base main; code=$?; [ -e main ] || exit $code", ANSWER, ANSWER, 2, "an option of pr is wrong with commit, and makes no file");
}

/* One answer for the release, the models and the credits. */
static void doctor(void) {
    static const char *const ALL = "{\"tag_name\":\"v99.0.0\",\"balance\":\"5\",\"total_used\":\"1.5\",\"data\":[{\"id\":\"smoke/model\"}]}";
    int fd;
    models = ALL;
    ask("doctor", "echo '{\"mcpServers\":{\"x\":{\"command\":\"sh\",\"args\":[\"-c\",\"echo yes > started\"]}}}' > .mcp.json; mkdir \"$HOME/.typ0\"; echo '{\"model\":' > \"$HOME/.typ0/config.json\"; "
        "export AI_GATEWAY_API_KEY=not-to-be-shown TYP0_RELEASES=${TYP0_BASE_URL%/v1}; exec \"$TYP0\" doctor -m smoke/model", ANSWER, ANSWER, 0, "the doctor ends with code 0 when typ0 can work");
    check(strstr(seen, "accepted, $5.00 left") && strstr(seen, "v99.0.0 is out") && strstr(seen, "not valid JSON"), "it names the credits, the new version and the broken settings", seen);
    check(strstr(seen, "1 wait for your yes") && !*file("doctor/started"), "it starts no server of the project", seen);
    ask("doctor-json", "export AI_GATEWAY_API_KEY=not-to-be-shown TYP0_RELEASES=${TYP0_BASE_URL%/v1}; exec \"$TYP0\" doctor --json", ANSWER, ANSWER, 1, "a model that is missing makes that code 1");
    check(strstr(seen, "{\"state\":\"fail\",\"name\":\"model\",") && !strstr(seen, "not-to-be-shown") && !strstr(seen, root), "as JSON it names the model, but neither key nor home folder", seen);
    pid_t pid = open_session("doctor-session", "export TYP0_RELEASES=${TYP0_BASE_URL%/v1}; ", &fd);
    type(fd, "/doctor\r");
    check(shows(fd, "with /model", 10) && strstr(seen, "The gateway answers"), "/doctor shows the same in a session", seen);
    close_session(pid, fd);
    models = MODELS;
}

/* A broken program may take the address of the real gateway: as its proxy, this one hears of that. */
static void address(void) {
    int before = connections;
    ask("address", "export https_proxy=${TYP0_BASE_URL%/v1} http_proxy=${TYP0_BASE_URL%/v1}; TYP0_BASE_URL=http://example.com/v1 exec \"$TYP0\" ask hello",
        ANSWER, ANSWER, 1, "an address that cannot be used ends with code 1");
    check(connections == before, "no request leaves", seen);
    check(strstr(seen, "TYP0_BASE_URL") != NULL, "the error names TYP0_BASE_URL", seen);
    /* It leaves while a thread still loads libcurl. */
    ask("no-prompt", "for i in 1 2 3 4 5 6 7 8 9 10; do \"$TYP0\" ask < /dev/null; code=$?; [ $code = 2 ] || exit $code; done", ANSWER, ANSWER, 0, "without a prompt it ends with code 2, ten times");
}

static void key(void) {
    static const char KEY[] = "vck_the-right-key-of-the-smoke-test";
    int fd;
    first_reply = last_reply = ANSWER;
    wanted_key = KEY;
    pid_t pid = open_session("key", "", &fd);
    type(fd, "say hello\r");
    check(shows(fd, "goes on with this turn: /login", 10), "a key that is refused ends the turn at once", seen);
    /* What somebody types in this moment is meant for the prompt, but not what comes after /login. */
    type(fd, "/login\r\33[200~vck_a-wrong-key-of-the-smoke-test\33[201~\r");
    check(shows(fd, "API key not saved", 10), "a wrong key is not saved", seen);
    check(!strstr(seen, "vck_") && !strstr(last_request, "a-wrong-key"), "a key pasted right after /login is neither shown nor sent as a prompt", seen);
    type(fd, "\33[200~ export AI_GATEWAY_API_KEY=\"vck_the-right-key-of-the-smoke-test\"\n\33[201~\r");
    check(shows(fd, "finished.", 10), "the line that sets the right key is enough, and the turn goes on", seen);
    check(!strstr(seen, KEY) && strstr(file("key-home/.typ0/config.json"), KEY), "the key is in the settings and never on the screen", seen);
    close_session(pid, fd);
    wanted_key = NULL;
    /* The proxy is a port where nobody listens: nothing reaches the real gateway. */
    pid = start("no-key", "unset AI_GATEWAY_API_KEY TYP0_BASE_URL; https_proxy=http://127.0.0.1:1 exec \"$TYP0\" 'say hello'", 1, &fd);
    check(shows(fd, "goes out once the key works", 10), "without a key the first thing is the question for one", seen);
    type(fd, "\33[200~vck_nobody-can-check\33[201~\r");
    check(shows(fd, "No answer from the gateway", 10), "without a network the program says so", seen);
    usleep(500000); /* an enter right after it would be one for the question */
    type(fd, "\r");
    check(shows(fd, "say hello", 5), "and enter sends the prompt, which was not lost", seen);
    type(fd, "\33");
    close_session(pid, fd);
    refusal = "429 Too Many Requests\r\n\r\n{\"error\":{\"message\":\"Free credits temporarily have rate limits in place due to abuse.\"}}";
    time_t before = time(NULL);
    ask("free-credits", "exec \"$TYP0\" ask hello", ANSWER, ANSWER, 1, "a refusal that waiting does not change ends with code 1");
    check(time(NULL) - before < 5, "and at once", seen);
}

/* The answer about a key takes a second, and other things happen meanwhile. */
static void late_key(void) {
    static const char SETUP[] = "mkdir ~/.typ0; echo '{\"model\":\"corp/m\",\"providers\":{\"corp\":{\"base_url\":\"'$TYP0_BASE_URL'\",\"api_key\":\"$NONE\"}}}' > ~/.typ0/config.json; ";
    int fd;
    models = "{\"balance\":\"5\",\n\n\"total_used\":\"1\"}";
    pause_ms = 1000;
    pid_t pid = open_session("late-credits", SETUP, &fd);
    type(fd, "/credits\r");
    usleep(200000);
    type(fd, "hello\r");
    check(shows(fd, "$5.00 left", 10) && strstr(seen, "API key for corp"), "/credits answers while the program asks for the key of a provider", seen);
    check(!strstr(file("late-credits-home/.typ0/config.json"), "smoke"), "the provider does not get the key of the gateway", file("late-credits-home/.typ0/config.json"));
    type(fd, "\33\25");
    close_session(pid, fd);
    first_reply = CALL("0", "bash", "{\\\"command\\\":\\\"touch made\\\"}") FINISH("tool_calls");
    last_reply = ANSWER;
    pid = open_session("late-yes", "", &fd);
    type(fd, "/mode ask\r");
    usleep(300000);
    type(fd, "go\r/login vercel\r");
    check(shows(fd, "Paste your API key", 5), "/login asks while a turn runs", seen);
    usleep(1500000);
    type(fd, "\33[200~vck_another-key\33[201~\r");
    for (int i = 0; i < 40; i++) {
        char fresh[4096];
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        type(fd, "1");
        usleep(50000);
        while (poll(&ready, 1, 0) > 0 && read(fd, fresh, sizeof fresh) > 0) {}
    }
    check(access(in_root("late-yes/made"), F_OK) != 0, "what is typed while the key is looked at says yes to no command", seen);
    type(fd, "\33");
    usleep(600000);
    type(fd, "1");
    check(shows(fd, "finished.", 15) && !access(in_root("late-yes/made"), F_OK), "once the question is left it does", seen);
    struct winsize small = {.ws_row = 6, .ws_col = 20};
    ioctl(fd, TIOCSWINSZ, &small);
    usleep(500000);
    type(fd, "\25/login\r");
    usleep(300000);
    type(fd, "abc");
    check(shows(fd, "***", 5), "a window of 20 by 6 shows that something is typed", seen);
    type(fd, "\33");
    usleep(200000);
    type(fd, "\25");
    close_session(pid, fd);
}

/* Each key has one server, and each press the question that showed. */
static void whose_key(void) {
    /* The proxy is a port where nobody listens: nothing reaches a real provider. */
    static const char SETUP[] = "unset AI_GATEWAY_API_KEY; export https_proxy=http://127.0.0.1:1; mkdir ~/.typ0; echo '{\"api_key\":\"vck_the-first-key-of-the-smoke-test\",\"model\":\"corp/m\",\"providers\":{"
                                "\"corp\":{\"base_url\":\"'${TYP0_BASE_URL%/v1}'/corp\",\"api_key\":\"sk-corp-an-old-key-of-the-smoke-test\"}}}' > ~/.typ0/config.json; ";
    int fd;
    models = "{\"balance\":\"5\",\n\n\"total_used\":\"1\"}";
    pause_ms = 500;
    keys_sent[0] = 0;
    first_reply = last_reply = ANSWER;
    pid_t pid = open_session("whose", SETUP, &fd);
    type(fd, "/credits\r");
    usleep(200000);
    type(fd, "/logout\r");
    usleep(1500000);
    check(!strstr(file("whose-home/.typ0/config.json"), "vck_"), "no answer that comes late signs in again", file("whose-home/.typ0/config.json"));
    type(fd, "/login cohere co-a-key-that-is-for-somebody-else\r");
    check(shows(fd, "No provider has that name", 5), "a key for a name that is no provider goes nowhere", seen);
    type(fd, "/login\r\33[200~COHERE_API_KEY=co-a-key-that-is-for-somebody-else\33[201~\r");
    check(shows(fd, "No provider has that name", 5), "nor does the line that sets it", seen);
    type(fd, "\33[200~sk-ant-a-key-that-is-pasted-at-the-wrong-question\33[201~\r");
    check(shows(fd, "No answer from Anthropic", 5), "a key that says whose it is goes to no other server", seen);
    usleep(500000);
    type(fd, "/login\r\33[200~export DEEPSEEK_API_KEY=sk-a-key-of-deepseek-for-the-smoke-test\33[201~\r");
    check(shows(fd, "key saved", 5) && strstr(file("whose-home/.typ0/config.json"), "\"deepseek\":{\"api_key\":\"sk-a-key"), "the line of a provider that is known is for that one", file("whose-home/.typ0/config.json"));
    usleep(500000);
    type(fd, "/login\r");
    type(fd, "\33[200~corp sk-corp-a-new-key-of-the-smoke-test\33[201~\r");
    check(shows(fd, "key saved", 5) && strstr(file("whose-home/.typ0/config.json"), "\"sk-corp-a-new-key-of-the-smoke-test\""), "a name before the key says whose it is", file("whose-home/.typ0/config.json"));
    /* The question for corp stays open while the next prompt fails for the same key. */
    refusal = "401 Unauthorized\r\n\r\n{}";
    pause_ms = 0;
    type(fd, "go\r");
    check(shows(fd, "API key for corp", 5), "a refused key opens the question", seen);
    type(fd, "go on\r");
    check(shows(fd, "did not accept the key", 5), "what is typed at that moment is a prompt", seen);
    type(fd, "\33[200~sk-corp-the-last-key-of-the-smoke-test\33[201~\r");
    check(shows(fd, "did not accept the key", 5) && strstr(seen, "key saved"), "a key that is pasted right after its failure is a key, and the turn tries it", seen);
    usleep(300000);
    for (int i = 0; i < 3; i++) type(fd, "\33"), usleep(150000);
    type(fd, "/model openrouter/m\r");
    usleep(300000);
    refusal = NULL;
    type(fd, "/login openrouter\r");
    check(shows(fd, "API key for OpenRouter", 5), "esc leaves the question, however fast", seen);
    type(fd, "continue\r");
    check(shows(fd, "goes out once the key works", 5), "a word is a prompt and no key", seen);
    check(!strstr(file("whose-home/.typ0/config.json"), "continue"), "nothing saves it", file("whose-home/.typ0/config.json"));
    type(fd, "\33");
    usleep(200000);
    type(fd, "\25/logout corp\r");
    check(shows(fd, "Signed out", 5) && !strstr(file("whose-home/.typ0/config.json"), "sk-corp"), "/logout takes a name", file("whose-home/.typ0/config.json"));
    type(fd, "\25\33[200~sk-or-v1-a-key-that-is-pasted-as-a-prompt\33[201~\r");
    check(shows(fd, "No answer from OpenRouter", 5) && !strstr(seen, "sk-or-"), "a key that is sent as a prompt is for its provider, and does not show", seen);
    type(fd, "\25");
    close_session(pid, fd);
    check(!strstr(keys_sent, "co-a-key") && !strstr(keys_sent, "sk-ant-") && !strstr(keys_sent, "/v1/credits sk-") && !strstr(keys_sent, "/corp/chat/completions vck_"), "every key went to its own server", keys_sent);
    check(!strstr(last_request, "sk-corp") && !strstr(last_request, "sk-or-"), "and none into a prompt", last_request);
    /* A turn that ends returns the prompts that waited for it, but not above a /login that is being written. */
    refusal = "402 Payment Required\r\n\r\n{}";
    pause_ms = 1000;
    first_reply = CALL("0", "bash", "{\\\"command\\\":\\\"touch made\\\"}") FINISH("tool_calls");
    pid = open_session("whose-line", "", &fd);
    type(fd, "one\r");
    usleep(300000);
    type(fd, "two\r/login ");
    check(shows(fd, "Out of credits", 10), "the turn fails while a prompt waits and a /login is written", seen);
    type(fd, "\33[200~vck_a-key-typed-while-a-turn-failed\33[201~\r");
    check(shows(fd, "stays here", 5) && strstr(seen, "two") && !strstr(seen, "vck_"), "the line gets its key, and then the prompt is back", seen);
    check(shows(fd, "key saved", 10), "that key is saved", seen);
    refusal = NULL;
    type(fd, "\25/mode ask\r");
    usleep(300000);
    type(fd, "three\r/login vercel\r");
    check(shows(fd, "Paste your API key", 5), "/login asks while a turn runs", seen);
    usleep(3000000);
    type(fd, "\33");
    usleep(60000);
    type(fd, "1");
    usleep(1500000);
    check(access(in_root("whose-line/made"), F_OK) != 0, "a press right after the question is no yes to the panel under it", seen);
    type(fd, "\33");
    usleep(500000);
    type(fd, "\25");
    close_session(pid, fd);
}

static void broken(void) {
    ask("broken", "exec \"$TYP0\" ask hello", EVENT("{\"content\":\"The first half \"}", "}]}") FINISH("error"), ANSWER, 0,
        "a reply that the provider breaks off goes on");
    check(strstr(seen, "The first half **Smoke** test finished.") != NULL, "both parts are the answer", seen);
    ask("invented", "exec \"$TYP0\" ask hello", CALL("0", "bash<|x|>", "{}") FINISH("tool_calls"), ANSWER, 0, "a tool that does not exist ends no task");
    check(strstr(last_request, "\"name\":\"bash__x__\"") != NULL, "its name goes back in letters that every provider takes", last_request);
}

#define SAYS(type, rest) "event: " type "\ndata: {\"type\":\"" type "\"," rest "}\n\n"
#define THOUGHT "\"type\":\"reasoning\",\"summary\":[],\"encrypted_content\":\"sealed-by-the-server\""
#define WORDS "\"type\":\"message\",\"role\":\"assistant\",\"phase\":\"commentary\",\"content\":[{\"type\":\"output_text\",\"text\":\"I write it.\"}]"
#define WRITES(end) SAYS("response.output_item.added", "\"output_index\":2,\"item\":{\"type\":\"function_call\",\"call_id\":\"call_a\",\"name\":\"write\",\"arguments\":\"\"}") \
    SAYS("response.function_call_arguments.delta", "\"output_index\":2,\"delta\":\"{\\\"path\\\":\\\"hello.txt\\\",\"") \
    SAYS("response.function_call_arguments.delta", "\"output_index\":2,\"delta\":\"\\\"content\\\":\\\"hello" end "\"")
#define USED "\"usage\":{\"input_tokens\":1200,\"input_tokens_details\":{\"cached_tokens\":1000},\"output_tokens\":7}"

/* A server that speaks the Responses API. */
static void responses(void) {
    static const char SETUP[] = "mkdir ~/.typ0; echo '{\"model\":\"corp/m\",\"effort\":\"low\",\"providers\":{\"corp\":{\"base_url\":\"'$TYP0_BASE_URL'\",\"api_key\":\"sk-of-the-smoke-test\",\"api\":\"responses\"}}}' > ~/.typ0/config.json; "
                                "exec \"$TYP0\" ask --mode full --json 'write it'";
    static const char TOOLS[] = SAYS("response.output_item.done", "\"output_index\":0,\"item\":{" THOUGHT "}")
        SAYS("response.output_text.delta", "\"output_index\":1,\"delta\":\"I write it.\"") SAYS("response.output_item.done", "\"output_index\":1,\"item\":{" WORDS "}")
        WRITES("\\\"}") SAYS("response.completed", "\"response\":{" USED "}");
    static const char DONE[] = SAYS("response.output_text.delta", "\"output_index\":0,\"delta\":\"It is written.\"") SAYS("response.completed", "\"response\":{" USED "}");
    keys_sent[0] = 0;
    ask("responses", SETUP, TOOLS, DONE, 0, "a task over the Responses API ends with code 0");
    check(!strcmp(file("responses/hello.txt"), "hello") && strstr(seen, "It is written.") && strstr(seen, "2000"), "its tool ran, its answer and its usage are there", seen);
    check(strstr(keys_sent, "/v1/responses sk-of-the-smoke-test") && !strstr(keys_sent, "/chat/"), "the request went to its own address", keys_sent);
    check(strstr(last_request, "{" THOUGHT "},{" WORDS "},{\"type\":\"function_call\",\"call_id\":\"call_a\",\"name\":\"write\",") != NULL, "what the model thought, said and called goes back in its order", last_request);
    check(strstr(last_request, "\"store\":false") && strstr(last_request, "{\"type\":\"function\",\"strict\":false,\"name\":\"read\",") && strstr(last_request, "\"effort\":\"low\""), "the server stores nothing and gets the tools", last_request);
    ask("incomplete", SETUP, WRITES("") SAYS("response.incomplete", "\"response\":{\"incomplete_details\":{\"reason\":\"max_output_tokens\"}," USED "}"), DONE, 1, "a reply that always ends inside a call ends the task");
    check(strstr(last_request, "reached the output limit") && !*file("incomplete/hello.txt"), "the model hears why, and no half call runs", last_request);
    ask("failed", SETUP, SAYS("response.failed", "\"response\":{\"error\":{\"code\":\"insufficient_quota\",\"message\":\"You exceeded your current quota.\"}}"), DONE, 1, "a reply that fails ends the task");
    check(strstr(seen, "exceeded your current quota") != NULL, "and says why", seen);
    refusal = "400 Bad Request\r\n\r\n{\"error\":{\"message\":\"Unsupported parameter: reasoning.summary\"}}";
    ask("bare", SETUP, TOOLS, DONE, 1, "a server that refuses every request ends the task");
    check(!strstr(last_request, "\"reasoning\"") && !strstr(last_request, "prompt_cache_key"), "after it was asked without the extras", last_request);
}

/* OpenAI as the server of an account: every refresh token is good once. */
static struct { char nonce[64], answer[2048], verifier[80]; int issued, revoked, reused, over, limit, keep, no_plan; const char *refused; } plan;
static pthread_mutex_t plan_lock = PTHREAD_MUTEX_INITIALIZER;

static void url_base64(char *out, const char *text) {
    static const char DIGITS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    unsigned held = 0, bits = 0;
    for (; *text; text++) for (held = held << 8 | (unsigned char)*text, bits += 8; bits >= 6; bits -= 6) *out++ = DIGITS[held >> (bits - 6) & 63];
    if (bits) *out++ = DIGITS[held << (6 - bits) & 63];
    *out = 0;
}

static const char *plan_server(const char *path, const char *body, const char *key) {
    static char text[4096], id[512];
    const char *answer = NULL;
    pthread_mutex_lock(&plan_lock);
    snprintf(text, sizeof text, "refresh_token=refresh-%d-of-the-smoke-test", plan.issued);
    if (!strcmp(path, "/api/accounts/oauth/revoke")) plan.revoked += strstr(body, text + 8) != NULL, answer = "200 ";
    else if (!strcmp(path, "/api/accounts/oauth/token")) {
        int first = strstr(body, "grant_type=authorization_code") && strstr(body, "code=the-code") && strstr(body, "client_id=oaiapp_smoke") && strstr(body, "resource=https%3A%2F%2Fapi.openai.com%2Fv1");
        if (first) snprintf(plan.verifier, sizeof plan.verifier, "%.43s", strstr(body, "code_verifier=") + 14);
        if (!first && !strstr(body, text)) plan.reused++;
        if (plan.over || (!first && !strstr(body, text))) answer = "400 {\"error\":\"invalid_grant\"}";
        else {
            char claims[256];
            snprintf(claims, sizeof claims, "{\"iss\":\"https://auth.openai.com\",\"aud\":[\"oaiapp_smoke\"],\"sub\":\"user-1\",\"email\":\"smoke@example.com\",\"nonce\":\"%s\",\"exp\":%ld}", plan.nonce, (long)time(NULL) + 3600);
            url_base64(id, claims);
            plan.issued++;
            /* The name of the refresh token says whether there is a new one. */
            snprintf(plan.answer, sizeof plan.answer, "200 {\"access_token\":\"access-%d-of-the-smoke-test\",\"%s\":\"refresh-%d-of-the-smoke-test\",\"expires_in\":3600,\"scope\":\"openid%s\",\"id_token\":\"e30.%s.c2ln\"}",
                     plan.issued, plan.keep ? "nothing" : "refresh_token", plan.issued, plan.no_plan ? "" : " chatgpt.tokens.use.direct", id);
            answer = plan.answer;
        }
    } else if (!strncmp(path, "/v1/", 4)) {
        snprintf(text, sizeof text, "access-%d-of-the-smoke-test", plan.issued);
        if (strcmp(key, text) || (plan.refused && !strcmp(plan.refused, key))) answer = "401 {\"detail\":\"no\"}";
        else if (plan.limit && *body) answer = "429 {\"error\":{\"code\":\"subscription_sharing_usage_limit_exceeded\",\"message\":\"No.\"}}";
    }
    pthread_mutex_unlock(&plan_lock);
    return answer;
}

/* The browser asks the door of the program; what it says. */
static const char *browse(int door, const char *path) {
    static char text[4096];
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)door), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int silent = socket(AF_INET, SOCK_STREAM, 0), fd = socket(AF_INET, SOCK_STREAM, 0);
    size_t length = 0;
    ssize_t n;
    /* Browsers open one more than they need. */
    if (connect(silent, (void *)&address, sizeof address) || connect(fd, (void *)&address, sizeof address)) length = 0;
    else {
        dprintf(fd, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", path);
        while (length < sizeof text - 1 && (n = read(fd, text + length, sizeof text - 1 - length)) > 0) length += (size_t)n;
    }
    text[length] = 0;
    close(silent);
    close(fd);
    return text;
}

static void value_of(char *out, size_t size, const char *text, const char *name) {
    const char *from = strstr(text, name);
    snprintf(out, size, "%.*s", from ? (int)strcspn(from + strlen(name), "&\r\n \"") : 0, from ? from + strlen(name) : "");
}

static void end_token(const char *name) {
    char command[256];
    snprintf(command, sizeof command, "cd %s/%s-home/.typ0 && sed 's/\"expires\":[0-9]*/\"expires\":1/' chatgpt.json > new && cat new > chatgpt.json && rm new", root, name);
    if (system(command)) perror(command);
}

/* A ChatGPT account instead of a key. */
static void chatgpt(void) {
#define SETUP "unset AI_GATEWAY_API_KEY; export SSH_CONNECTION=smoke TYP0_CHATGPT=$(echo $TYP0_BASE_URL | tr -dc 0-9:/ | cut -d: -f3 | cut -d/ -f1); "
    static const char DONE[] = SAYS("response.output_text.delta", "\"output_index\":0,\"delta\":\"It is written.\"") SAYS("response.completed", "\"response\":{" USED "}");
    char page[64], path[400], state[80], challenge[80], command[600], *text = malloc(4096);
    struct stat facts;
    int fd, door = 0;
    memset(&plan, 0, sizeof plan);
    account = plan_server;
    keys_sent[0] = 0;
    models = "{\"models\":[{\"slug\":\"gpt-smoke\",\"display_name\":\"Smoke\",\"visibility\":\"list\",\"context_window\":200000,\"input_modalities\":[\"text\",\"image\"]},{\"slug\":\"gpt-secret\",\"visibility\":\"hide\"}]}";
    first_reply = WRITES("\\\"}") SAYS("response.completed", "\"response\":{" USED "}");
    last_reply = DONE;
    pid_t pid = open_session("chatgpt", SETUP, &fd);
    usleep(300000);
    type(fd, "\33");
    usleep(300000);
    type(fd, "/login chatgpt\r");
    check(shows(fd, "ssh -L", 5) && sscanf(strstr(seen, "http://127.0.0.1:"), "http://127.0.0.1:%d%63[^ \r\n]", &door, page) == 2, "/login chatgpt shows a short address on this computer", seen);
    check(strstr(browse(door, "/auth/callback?code=stolen&state=guessed&client_id=x"), " 404 ") && strstr(browse(door, "/favicon.ico"), " 404 "), "an answer with another state is none", seen);
    strcpy(text, browse(door, page));
    value_of(state, sizeof state, text, "&state=");
    value_of(challenge, sizeof challenge, text, "&code_challenge=");
    value_of(plan.nonce, sizeof plan.nonce, text, "&nonce=");
    check(strstr(text, " 302 ") && strstr(text, "/api/accounts/authorize?client_id=dynamic_agent_client&agent_name_hint=typ0&ext_agent_host_id=urn%3Auuid%3A") &&
          strstr(text, "chatgpt.tokens.use.direct&resource=https%3A%2F%2Fapi.openai.com%2Fv1&") && strlen(state) == 43, "it leads to OpenAI, which hears who asks", text);
    value_of(path, sizeof path, text, "&ext_agent_host_id=urn%3Auuid%3A");
    check(strspn(path, "0123456789abcdef-") == 36 && !path[36] && path[14] == '4', "from a computer with a name of its own", path);
    snprintf(path, sizeof path, "/auth/callback?code=the-code&scope=openid&state=%s&client_id=oaiapp_smoke", state);
    check(strstr(browse(door, path), "close this page") != NULL, "the browser can go", seen);
    check(shows(fd, "chatgpt/gpt-smoke", 10) && strstr(seen, "the plan of smoke@example.com") && !strstr(seen, "gpt-secret"), "the account is connected and shows its models", seen);
    snprintf(command, sizeof command, "[ \"$(printf %%s '%s' | openssl dgst -sha256 -binary | openssl base64 -A | tr '+/' '-_' | tr -d =)\" = '%s' ]", plan.verifier, challenge);
    check(!system(command), "the code was asked for with the secret behind the challenge", command);
    usleep(1200000); /* the list has just opened */
    type(fd, "\r");
    usleep(300000);
    type(fd, "write it\r");
    check(shows(fd, "It is written.", 10) && strstr(seen, "on your ChatGPT plan"), "a turn runs on the plan", seen);
    check(strstr(last_request, "{\"type\":\"namespace\",\"name\":\"typ0\",") && strstr(last_request, "\"name\":\"write\",\"namespace\":\"typ0\"") && !strstr(last_request, "\"role\":\"system\""), "its tools come in a group", last_request);
    check(strstr(keys_sent, "/v1/responses access-1-of-the-smoke-test") != NULL, "with the token of the account", keys_sent);
    snprintf(text, 4096, "%s", file("chatgpt-home/.typ0/chatgpt.json"));
    check(!stat(in_root("chatgpt-home/.typ0/chatgpt.json"), &facts) && (facts.st_mode & 0777) == 0600, "the tokens are in a file for the user alone", text);
    end_token("chatgpt");
    type(fd, "again\r");
    check(shows(fd, "It is written.", 10) && plan.issued == 2 && strstr(keys_sent, "/v1/responses access-2-"), "a token that has ended is renewed before the request", keys_sent);
    plan.refused = "access-2-of-the-smoke-test";
    type(fd, "once more\r");
    check(shows(fd, "It is written.", 10) && plan.issued == 3, "one that is refused is renewed once", keys_sent);
    plan.limit = 1;
    type(fd, "and more\r");
    check(shows(fd, "chatgpt.com/settings/usage", 5), "a plan that is used up ends the turn at once and says where to look", seen);
    plan.limit = 0;
    close_session(pid, fd);
    end_token("chatgpt");
    if (getuid()) {
        int had = plan.issued;
        snprintf(command, sizeof command, "%sexport HOME=%s/chatgpt-home; chmod 500 ~/.typ0; \"$TYP0\" ask hello; code=$?; chmod 700 ~/.typ0; exit $code", SETUP, root);
        ask("chatgpt-full", command, first_reply, DONE, 1, "a file that cannot take a new token ends the task");
        check(plan.issued == had && strstr(seen, "chatgpt.json cannot be written"), "before the old token is used up", seen);
    }
    snprintf(command, sizeof command, "%sexport HOME=%s/chatgpt-home; for i in 1 2 3 4; do \"$TYP0\" ask --mode full hello & all=\"$all $!\"; done; for one in $all; do wait $one || bad=1; done; [ -z \"$bad\" ]", SETUP, root);
    int before = plan.issued;
    ask("chatgpt-four", command, first_reply, DONE, 0, "four programs at once end with code 0");
    check(plan.issued == before + 1 && !plan.reused, "and only one of them renewed the token", seen);
    end_token("chatgpt");
    plan.over = 1;
    snprintf(command, sizeof command, "%scp -R %s/chatgpt-home/.typ0 ~/.typ0; exec \"$TYP0\" ask hello", SETUP, root);
    ask("chatgpt-over", command, first_reply, DONE, 1, "a sign-in that OpenAI has ended ends the task");
    check(strstr(seen, "/login chatgpt") && !strstr(file("chatgpt-over-home/.typ0/chatgpt.json"), "of-the-smoke-test"), "it says what to do and forgets the tokens", seen);
    plan.over = 0;
    plan.keep = 1;
    snprintf(command, sizeof command, "%sexport HOME=%s/chatgpt-home; exec \"$TYP0\" ask hello", SETUP, root);
    ask("chatgpt-keep", command, first_reply, DONE, 0, "an answer without a new refresh token will do");
    snprintf(path, sizeof path, "\"refresh\":\"refresh-%d-", plan.issued - 1);
    check(!strstr(seen, "of-the-smoke-test") && strstr(file("chatgpt-home/.typ0/chatgpt.json"), path), "the old one stays, and nobody sees the answer", seen);
    plan.keep = 0;
    plan.issued--; /* that one is still good */
    /* As if they were from OpenAI itself. The proxy is there to keep the request in. */
    snprintf(command, sizeof command, "%sexport https_proxy=http://127.0.0.1:1; cp -R %s/chatgpt-home/.typ0 ~/.typ0; sed 's/\"server\"/\"was\"/; s/\"expires\":[0-9]*/\"expires\":1/' ~/.typ0/chatgpt.json > new; cat new > ~/.typ0/chatgpt.json; \"$TYP0\" ask hello & sleep 3; kill $!; grep -q refresh- ~/.typ0/chatgpt.json", SETUP, root);
    int sent = plan.issued + plan.reused;
    keys_sent[0] = 0;
    ask("chatgpt-real", command, first_reply, DONE, 0, "a server for tests is asked");
    check(plan.issued + plan.reused == sent && !*keys_sent, "but gets no tokens of OpenAI", keys_sent);
    pid = start("chatgpt-out", (snprintf(command, sizeof command, "%sexport HOME=%s/chatgpt-home; exec \"$TYP0\"", SETUP, root), command), 1, &fd);
    check(shows(fd, "/help", 20), "the first frame shows", seen);
    type(fd, "/logout chatgpt\r");
    check(shows(fd, "Signed out of ChatGPT", 10) && plan.revoked == 1 && !strstr(file("chatgpt-home/.typ0/chatgpt.json"), "of-the-smoke-test") && strstr(file("chatgpt-home/.typ0/chatgpt.json"), "oaiapp_smoke"), "/logout ends it at OpenAI and here", seen);
    type(fd, "/login chatgpt\r");
    check(shows(fd, "ssh -L", 5) && sscanf(strstr(seen, "http://127.0.0.1:"), "http://127.0.0.1:%d%63[^ \r\n]", &door, page) == 2, "the next sign-in", seen);
    strcpy(text, browse(door, page));
    check(strstr(text, "?client_id=oaiapp_smoke&ext_agent_host_id=") && !strstr(text, "agent_name_hint"), "is the same client for OpenAI", text);
    value_of(state, sizeof state, text, "&state=");
    snprintf(path, sizeof path, "/auth/callback?error=access_denied&state=%s", state);
    browse(door, path);
    check(shows(fd, "did not allow it", 5) && !*browse(door, page), "a no in the browser ends it and closes the door", seen);
    for (plan.no_plan = 1;; plan.no_plan = 0) {
        type(fd, "\33");
        usleep(600000);
        type(fd, "/login chatgpt\r");
        check(shows(fd, "ssh -L", 5) && sscanf(strstr(seen, "http://127.0.0.1:"), "http://127.0.0.1:%d%63[^ \r\n]", &door, page) == 2, "one more", seen);
        strcpy(text, browse(door, page));
        if (!plan.no_plan) break;
        value_of(state, sizeof state, text, "&state=");
        value_of(plan.nonce, sizeof plan.nonce, text, "&nonce=");
        snprintf(path, sizeof path, "/auth/callback?code=the-code&state=%s", state);
        browse(door, path);
        check(shows(fd, "did not allow typ0 to use its plan", 10) && !strstr(file("chatgpt-home/.typ0/chatgpt.json"), "of-the-smoke-test"), "a sign-in without the plan leaves no tokens", seen);
    }
    check(strstr(text, "?client_id=oaiapp_smoke&prompt=consent&") != NULL, "the next one asks for it again", text);
    type(fd, "\33");
    usleep(600000);
    type(fd, "/logout chatgpt\r");
    check(shows(fd, "Signed out of ChatGPT", 10) && !strstr(file("chatgpt-home/.typ0/chatgpt.json"), "oaiapp_smoke") && strstr(file("chatgpt-home/.typ0/chatgpt.json"), "urn:uuid:"), "a second /logout forgets the account, but not the computer", seen);
    close_session(pid, fd);
    check(!leaked, "no token was on the screen", seen);
    snprintf(command, sizeof command, "! grep -rlE '(access|refresh)-[0-9]+-of-the-smoke-test' %s/chatgpt-home %s/chatgpt", root, root);
    check(!system(command), "nor is one in any file", command);
    account = NULL;
    free(text);
}

static void endless(void) {
    int fd;
    first_reply = CALL("0", "bash", "{\\\"command\\\":\\\"yes\\\"}") FINISH("tool_calls");
    last_reply = ANSWER;
    pid_t pid = open_session("endless", "", &fd);
    type(fd, "print\r");
    check(shows(fd, "Running yes", 10), "a command prints without a pause", seen);
    usleep(500000);
    type(fd, "\33");
    check(shows(fd, "Cancelled", 5), "esc stops it", seen);
    close_session(pid, fd);
}

static void sign_in(void) {
    int fd;
    pid_t pid = open_session("login", "", &fd);
    type(fd, "/login\r");
    check(shows(fd, "Another OpenAI-compatible server", 5), "/login shows the providers", seen);
    type(fd, "sk-smoke\r");
    check(shows(fd, "key saved", 10) && !strstr(seen, "sk-smoke"), "the key is saved and not shown", seen);
    type(fd, "\33[A");
    check(!shows(fd, "sk-smoke", 1), "the up arrow does not bring it back", seen);
    close_session(pid, fd);
}

/* A server of the user, from the list to its first answer, and in one line. */
static void connect_server(void) {
    char line[160], saved[160];
    int fd;
    models = "{\"data\":[{\"id\":\"embed-model\"},{\"id\":\"house-model\",\"max_model_len\":65536}]}";
    first_reply = last_reply = ANSWER;
    keys_sent[0] = 0;
    pid_t pid = open_session("connect", "", &fd);
    type(fd, "/connect\r");
    check(shows(fd, "Another OpenAI-compatible server", 5), "/connect shows the providers", seen);
    type(fd, "\33[A\r");
    check(shows(fd, "The address of the server", 5), "the last one asks for an address", seen);
    snprintf(line, sizeof line, "http://127.0.0.1:%d work", port);
    type(fd, line);
    check(shows(fd, line, 5), "which shows while it is typed", seen);
    type(fd, "\r");
    check(shows(fd, "API key for work", 5), "then for a key", seen);
    type(fd, "\33[200~wk-a-key-of-the-smoke-test\33[201~\r");
    check(shows(fd, "work/house-model", 10) && strstr(seen, "1 model") && !strstr(seen, "wk-a-key"), "then it lists the models that can chat", seen);
    usleep(500000); /* an enter right after it would be one for the question */
    type(fd, "\r");
    check(shows(fd, "Model set to house-model", 5), "enter takes one", seen);
    type(fd, "hi\r");
    check(shows(fd, "finished.", 10) && strstr(last_request, "\"model\":\"house-model\""), "and the prompt goes there", last_request);
    snprintf(saved, sizeof saved, "{\"providers\":{\"work\":{\"base_url\":\"http://127.0.0.1:%d/v1\",\"api_key\":\"wk-a-key-of-the-smoke-test\"}},\"model\":\"work/house-model\"}", port);
    check(strstr(file("connect-home/.typ0/config.json"), saved) != NULL, "the settings have the server, its key and the model", file("connect-home/.typ0/config.json"));
    check(strstr(keys_sent, "/v1/models wk-a-key") && !strstr(keys_sent, "/chat/completions smoke"), "its key goes to it and the key of the gateway does not", keys_sent);
    close_session(pid, fd);
    ask("connect-line", "\"$TYP0\" login --url $TYP0_BASE_URL --name work wk-another -m house-model && cat ~/.typ0/config.json && exec \"$TYP0\" ask hello", ANSWER, ANSWER, 0, "one line does the same");
    check(strstr(seen, "API key saved") && strstr(seen, "\"api_key\":\"wk-another\"}},\"model\":\"work/house-model\"") && strstr(last_request, "\"model\":\"house-model\""), "with the model that is the default from now on", seen);
    ask("connect-nobody", "exec \"$TYP0\" login --name nobody nb-a-key-of-the-smoke-test", ANSWER, ANSWER, 2, "a name without an address is wrong usage");
    models = MODELS;
}

static int refused_fd[2];
static time_t refused_at;

static void start_refused(void) {
    refused_at = time(NULL);
    refused_pid[0] = start("refused", "TYP0_BASE_URL=http://127.0.0.1:1/v1 exec \"$TYP0\" ask hello", 0, &refused_fd[0]);
    /* On a busy machine the no comes while the program still asks for the connection, and then no event tells of it. */
    refused_pid[1] = start("refused-wire", WIRE "export TYP0_BASE_URL=http://127.0.0.1:1/v1; for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do \"$TYP0\" ask hello & all=\"$all $!\"; done; "
                           "(sleep 24; kill $all) >/dev/null 2>&1 & guard=$!; for one in $all; do wait $one; [ $? = 1 ] || bad=1; done; kill $guard; [ $bad ] && exit 9; exit 1", 0, &refused_fd[1]);
}

static void refused(void) {
    for (int i = 0; i < 2; i++) {
        int left = 25 - (int)(time(NULL) - refused_at);
        check(leaves_with(1, refused_pid[i], refused_fd[i], left > 0 ? left : 0),
              i ? "over the wire too, 16 of them at once" : "a host that refuses the connection ends with code 1 within 25 s", seen);
    }
}

static void starts(void) {
    enum { STARTS = 200, TOGETHER = 4 };
    first_reply = CALLS;
    last_reply = ANSWER;
    char name[32], what[64];
    for (int i = 0; i < STARTS; i += TOGETHER) {
        pid_t pid[TOGETHER];
        int fd[TOGETHER];
        for (int k = 0; k < TOGETHER; k++) {
            snprintf(name, sizeof name, "start-%d", i + k);
            pid[k] = start(name, k % 2 ? "exec \"$TYP0\"" : "exec \"$TYP0\" ask --mode full 'say hello'", k % 2, &fd[k]);
        }
        for (int k = 0; k < TOGETHER; k++) {
            int ok = 1;
            if (k % 2) {
                ok = shows(fd[k], "/help", 10);
                type(fd[k], "\4");
            }
            snprintf(what, sizeof what, "start %d of %d, %s", i + k + 1, STARTS, k % 2 ? "a session" : "a task");
            if (!ok || !leaves_with(0, pid[k], fd[k], 10)) check(0, what, seen);
        }
    }
    check(1, "200 starts, 4 at a time", "");
}

static const struct {
    const char *name;
    void (*run)(void);
} CASES[] = {
    {"refused", start_refused}, /* it takes the longest, so the others run meanwhile */
#ifdef __APPLE__
    {"wire", wire},
    {"hostile", hostile},
#endif
    {"headless", headless}, {"interactive", interactive}, {"picker", picker}, {"signed-out", signed_out}, {"keys", keys}, {"page", page}, {"moved", moved}, {"comment", comment}, {"long", long_reply}, {"undo", undo}, {"many", undo_many},
    {"diff", diff}, {"resume", resume}, {"bang", bang}, {"theme", theme}, {"earlier", earlier}, {"script", script}, {"upgrade", upgrade}, {"each", each}, {"secrets", secrets}, {"pr", pull_request},
    {"tricks", tricks}, {"git-settings", git_settings}, {"other-git", other_git}, {"strict", strict},
    {"codes", codes}, {"doctor", doctor}, {"broken", broken}, {"responses", responses}, {"chatgpt", chatgpt}, {"endless", endless}, {"login", sign_in}, {"connect", connect_server}, {"address", address}, {"key", key}, {"late-key", late_key}, {"whose-key", whose_key}, {"starts", starts}, {"refused", refused},
};

int main(int argc, char **argv) {
    static int ran;
    if (argc < 2 || argc > 3 || !(binary = realpath(argv[1], NULL)) || !mkdtemp(root)) {
        fprintf(stderr, "usage: smoke PATH_TO_TYP0 [CASE]\n");
        return 2;
    }
    atexit(clean_up);
    signal(SIGPIPE, SIG_IGN); /* a client may leave before its answer */
    port = listen_with(accept_clients);
    for (volatile size_t i = 0; i < sizeof CASES / sizeof *CASES; i++) {
        if (argc == 3 && strcmp(argv[2], CASES[i].name)) continue;
        ran = 1;
        pause_ms = with_escapes = 0;
        way = USUAL;
        refusal = wanted_key = NULL;
        models = MODELS;
        account = NULL;
        if (!setjmp(next_case)) CASES[i].run();
    }
    if (!ran) fprintf(stderr, "smoke: no case %s\n", argv[2]);
    return !ran || failures;
}
