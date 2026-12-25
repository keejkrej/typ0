/* Starts typ0 in the ways that people do and prints which functions each kind of start needs, for hot.sh.
   usage: record RECORDER SYMBOLS    RECORDER is typ0 packed with -DRECORD, SYMBOLS has a line "name address" for each function
   Prints a line "group name" for each function: 1 options, 2 the first screen, 3 the first keys and leaving, 4 a first prompt, 0 none of them. */
#pragma clang diagnostic ignored "-Wreturn-type"
#define main smoke_main /* only its gateway is of use here */
#include "../ci/smoke.c"
#undef main
#undef USED
#include <sys/mman.h>

enum { OPTION = 1, SCREEN, KEYS, PROMPT, MAX_FUNCTIONS = 16384 };

/* `arguments` and `keys` are split at '|'; an empty key only waits. `home` is new, or used at the root of a repository or below it. */
enum { NEW, USED, BELOW };
struct scenario {
    int group, home;
    const char *arguments, *variable, *keys;
    int rows, columns;
};

static const char TYPING[] = "f|i|x| |t|h|e| |b|u|g|\x7f|\x7f|\x1b[D|\x1b[C|\x1b[A|\x1b[A|\x1b[B|\x1b[3~|\1|\5|\27|\25|\33|/|h|\x7f|\x7f|\4";
static const char EDITING[] = "a long line of words that goes on and on until it wraps at the end of the screen and then on|\n|more|\33\x7f|\33b|\33f|\13|"
                              "\33[200~pasted text\nof two lines\33[201~|\25|\25|resize|\33[I|\33[O|\3|\3|\3";
static const char ASKING[] = "say hello|\r|||||||||||||\4";

/* Most answers have these. */
static const char ANSWER_TO_USER[] = "## Done\n\nThe **bug** is in `main.c`, see [the notes](https://example.com/notes):\n\n- *first* this\n- then that\n\n1. one\n2. two\n\n"
                                     "```ts\n// adds\nconst sum = (a: number) => a + 1;\nreturn \"text\";\n```\n\n| file | lines |\n|---|---|\n| main.c | 12 |\n\nAll tests pass.\n";

static const struct scenario SCENARIOS[] = {
    {OPTION, NEW, "--version", 0, 0, 0, 0}, {OPTION, NEW, "-v", 0, 0, 0, 0}, {OPTION, NEW, "--help", 0, 0, 0, 0}, {OPTION, NEW, "-h", 0, 0, 0, 0},
    {SCREEN, NEW, "", 0, "", 30, 100}, {SCREEN, NEW, "", "TYP0_BASE_URL", "", 30, 100}, {SCREEN, NEW, "", "AI_GATEWAY_API_KEY", "", 30, 100},
    {SCREEN, NEW, "", "TYP0_MODEL=bench-model", "", 40, 120}, {SCREEN, NEW, "", "TYP0_THEME=light", "", 30, 100},
    {SCREEN, NEW, "", "TYP0_THEME=dark", "", 30, 100}, {SCREEN, NEW, "", "COLORFGBG=0;15", "", 10, 38}, {SCREEN, NEW, "", "TERM=dumb", "", 60, 220},
    {SCREEN, NEW, "-m|x/y", 0, "", 30, 100}, {SCREEN, NEW, "--mode|full", 0, "", 30, 100}, {SCREEN, NEW, "-e|high", 0, "", 30, 100},
    {SCREEN, USED, "", 0, "", 30, 100}, {SCREEN, USED, "", "TYP0_BASE_URL", "", 30, 100}, {SCREEN, USED, "", "AI_GATEWAY_API_KEY", "", 30, 100},
    {SCREEN, USED, "", "COLORTERM=truecolor", "", 10, 38}, {SCREEN, USED, "", "COLORFGBG=15;0", "", 60, 220}, {SCREEN, BELOW, "", 0, "", 30, 100},
    {SCREEN, BELOW, "--full-access", "VERCEL_OIDC_TOKEN=t", "", 30, 100},
    {KEYS, NEW, "", 0, "\4", 30, 100}, {KEYS, NEW, "", 0, TYPING, 30, 100}, {KEYS, NEW, "", 0, EDITING, 30, 100},
    {KEYS, USED, "", 0, "\4", 30, 100}, {KEYS, USED, "", 0, TYPING, 30, 100}, {KEYS, USED, "", 0, EDITING, 30, 100},
    {PROMPT, NEW, "", 0, ASKING, 30, 100}, {PROMPT, USED, "", 0, ASKING, 30, 100}, {PROMPT, USED, "-c", 0, "", 30, 100},
    {PROMPT, NEW, "ask|--mode|full|say hello", 0, 0, 0, 0}, {PROMPT, USED, "ask|--mode|full|say hello", 0, 0, 0, 0},
};

struct function { uint32_t at, ran, first; }; /* as in record.h */

static struct function *functions;
static char *names[MAX_FUNCTIONS];
static int groups[MAX_FUNCTIONS], count;

static void write_text(const char *folder, const char *name, const char *text) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", folder, name);
    for (char *p = path + 1; (p = strchr(p, '/')); p++) {
        *p = 0;
        mkdir(path, 0700);
        *p = '/';
    }
    FILE *file = fopen(path, "w");
    if (!file || fputs(text, file) < 0 || fclose(file)) {
        perror(path);
        exit(1);
    }
}

static int split(char *text, char **parts, int most) {
    int n = 0;
    while (text && n < most) parts[n++] = strsep(&text, "|");
    return n;
}

static void change(char **env, const char *variable) {
    size_t name = strcspn(variable, "=");
    char **at = env;
    while (*at && (strncmp(*at, variable, name) || (*at)[name] != '=')) at++;
    if (variable[name]) *at = (char *)variable;
    else for (; *at; at++) at[0] = at[1];
}

/* Real terminals answer these. */
static void answer(int fd, const char *text) {
    static const char *const QUERIES[][2] = {{"\33[6n", "\33[5;1R"}, {"\33[c", "\33[?62;22c"}, {"]11;?", "\33]11;rgb:0c0c/0c0c/0c0c\33\\"},
                                             {"]10;?", "\33]10;rgb:eded/eded/eded\33\\"}, {"\33[?996n", "\33[?997;1n"}, {"\33[?u", "\33[?0u"}};
    for (size_t i = 0; i < sizeof QUERIES / sizeof *QUERIES; i++) if (strstr(text, QUERIES[i][0])) write(fd, QUERIES[i][1], strlen(QUERIES[i][1]));
}

static void run(const struct scenario *s, int wire, const char *home, const char *work, const char *record) {
    char arguments[128], keys[512], variables[5][PATH_MAX], *argv[8] = {(char *)binary}, *key[64];
    char *env[16] = {variables[0], variables[1], variables[2], variables[3], "PATH=/usr/bin:/bin", "SHELL=/bin/zsh", "TERM=xterm-256color",
                     "LANG=en_US.UTF-8", "AI_GATEWAY_API_KEY=x", wire ? "TYP0_WIRE=1" : NULL};
    int fd = -1, status, nkeys = 0;
    struct winsize size = {.ws_row = (unsigned short)s->rows, .ws_col = (unsigned short)s->columns};
    snprintf(variables[0], sizeof *variables, "HOME=%s", home);
    snprintf(variables[1], sizeof *variables, "PWD=%s", work);
    snprintf(variables[2], sizeof *variables, "TYP0_BASE_URL=http://127.0.0.1:%d/v1", port);
    snprintf(variables[3], sizeof *variables, "RECORD=%s", record);
    if (s->variable) change(env, s->variable);
    strcpy(arguments, s->arguments);
    if (*arguments) split(arguments, argv + 1, 6);
    if (s->keys) nkeys = split(strcpy(keys, s->keys), key, 64);
    pid_t pid = s->keys ? forkpty(&fd, NULL, NULL, &size) : fork();
    if (pid == 0) {
        if (!s->keys) dup2(open("/dev/null", O_RDWR), 0), dup2(0, 1), dup2(0, 2);
        signal(SIGPIPE, SIG_DFL);
        if (!chdir(work)) execve(binary, argv, env);
        _exit(127);
    }
    for (int i = 0; s->keys && i <= nkeys; i++) {
        if (i && !strcmp(key[i - 1], "resize")) ioctl(fd, TIOCSWINSZ, &(struct winsize){.ws_row = 50, .ws_col = 180});
        else if (i) write(fd, key[i - 1], strlen(key[i - 1]));
        for (int wait = i ? 12 : 70; wait--;) {
            struct pollfd ready = {.fd = fd, .events = POLLIN};
            char text[4096];
            ssize_t n = poll(&ready, 1, 10) > 0 ? read(fd, text, sizeof text - 1) : 0;
            for (ssize_t k = 0; k < n; k++) if (!text[k]) text[k] = ' ';
            if (n > 0) text[n] = 0, answer(fd, text);
        }
    }
    if (s->keys) kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    if (!s->keys && status) fprintf(stderr, "record: '%s' ended with %d\n", s->arguments, status), exit(1);
    if (fd >= 0) close(fd);
}

int main(int argc, char **argv) {
    char record[PATH_MAX], used[PATH_MAX], work[PATH_MAX], below[PATH_MAX], name[1024];
    unsigned long long at;
    FILE *symbols = argc == 3 ? fopen(argv[2], "r") : NULL;
    if (!symbols || !(binary = realpath(argv[1], NULL)) || !mkdtemp(root)) return fprintf(stderr, "usage: record RECORDER SYMBOLS\n"), 2;
    atexit(clean_up);
    signal(SIGPIPE, SIG_IGN);
    port = listen_with(accept_clients);
    last_reply = events_of(ANSWER_TO_USER);

    snprintf(record, sizeof record, "%s/record", root);
    int fd = open(record, O_RDWR | O_CREAT, 0600);
    ftruncate(fd, MAX_FUNCTIONS * sizeof *functions);
    functions = mmap(NULL, MAX_FUNCTIONS * sizeof *functions, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    while (count < MAX_FUNCTIONS && fscanf(symbols, "%1023s %llx", name, &at) == 2) {
        functions[count].at = (uint32_t)at; /* programs start at 4 GB */
        names[count++] = strdup(name);
    }
    ftruncate(fd, (off_t)((size_t)count * sizeof *functions));

    snprintf(used, sizeof used, "%s/used", root);
    snprintf(work, sizeof work, "%s/project", root);
    snprintf(below, sizeof below, "%s/project/src", root);
    write_text(used, ".typ0/config.json", "{\"model\":\"anthropic/claude-sonnet-5.6\",\"effort\":\"high\",\"mode\":\"full\",\"api_key\":\"k\",\"theme\":\"light\"}\n");
    write_text(used, ".typ0/prompts.jsonl", "{\"text\":\"first prompt\"}\n{\"text\":\"second\\nprompt\"}\n");
    write_text(work, "AGENTS.md", "# Rules\n\nBe brief.\n");
    write_text(work, ".git/HEAD", "ref: refs/heads/main\n");
    write_text(work, ".agents/skills/demo/SKILL.md", "---\nname: demo\ndescription: A demo\n---\nText\n");
    write_text(below, "main.c", "int main(void) { return 0; }\n");
    run(&(struct scenario){PROMPT, USED, "ask|--mode|full|hello there", 0, 0, 0, 0}, 0, used, work, record); /* leaves a session */

    /* Each through libcurl, and then without it. */
    for (size_t i = 0; i < 2 * sizeof SCENARIOS / sizeof *SCENARIOS; i++) {
        const struct scenario *s = &SCENARIOS[i / 2];
        char new_home[PATH_MAX], new_work[PATH_MAX];
        for (int k = 0; k < count; k++) functions[k].ran = 0;
        snprintf(new_home, sizeof new_home, "%s/%zu/home", root, i);
        snprintf(new_work, sizeof new_work, "%s/%zu/work", root, i);
        write_text(new_home, ".profile", "");
        write_text(new_work, "a.txt", "a\n");
        run(s, i % 2, s->home == NEW ? new_home : used, s->home == NEW ? new_work : s->home == USED ? work : below, record);
        for (int k = 0; k < count; k++) if (functions[k].ran && !groups[k]) groups[k] = s->group;
    }
    for (int k = 0; k < count; k++) printf("%d %s\n", groups[k], names[k]);
}
