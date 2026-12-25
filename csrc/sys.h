// The whole C surface. Blood owns all logic; C only talks to the kernel and libcurl.
#ifndef SYS_H
#define SYS_H
#include <stddef.h>
#include <stdint.h>
int32_t sys_oauth_begin(uint8_t *out, size_t cap);
int32_t sys_oauth_callback(const uint8_t *state, size_t len, uint8_t *out, size_t cap);

// ---- term.c: terminal and the one blocking wait of the program
int32_t sys_term_run(const uint8_t *cmd, size_t len);  // cmd ends in a zero byte
int32_t sys_term_raw(void);      // raw mode, installs the signal handlers; 0 ok, -1 not a tty
void sys_term_cooked(void);      // the terminal as it was, until the next sys_term_raw
void sys_term_exit(const uint8_t *text, size_t len, int32_t code);  // cooked mode again, the last text, and the end
void sys_proc_shutdown(void);     // kills the commands that run; sys_term_exit calls it, and the next one
void sys_mcp_shutdown(void);
void sys_watch_quit(void);       // from now on Ctrl+C and the like end a sys_wait with SYS_EV_QUIT and not the program
uint32_t sys_term_size(void);    // cols << 16 | rows, 80x24 when unknown
int32_t sys_is_tty(int32_t fd);  // 1 or 0
void sys_watch_children(void);   // call before the first child: from then on sys_wait asks for them, and SIGCHLD ends it
// Blocks until something is ready or timeout_ms passes (-1 = forever). Returns a bit set of SYS_EV_*.
uint32_t sys_wait(int32_t timeout_ms);
int64_t sys_stdin_read(uint8_t *buf, size_t cap);            // >0 bytes, 0 nothing now, -1 end of input
int32_t sys_stdin_ready(int32_t timeout_ms);                 // 1 when a read would not block: data, or the end
int32_t sys_stdout_write(const uint8_t *data, size_t len);   // writes everything, retries EINTR/EAGAIN; 0 ok
void sys_pipe_open(void);        // another program talks over stdin and stdout; sys_wait watches both
int64_t sys_pipe_write(const uint8_t *data, size_t len);     // bytes written, 0 when the reader is behind, -1 when it is gone
uint64_t sys_now_ms(void);       // monotonic
uint64_t sys_unix_ms(void);      // wall clock
#define SYS_EV_STDIN 1u
#define SYS_EV_NET 2u
#define SYS_EV_PROC 4u
#define SYS_EV_RESIZE 8u
#define SYS_EV_QUIT 16u
#define SYS_EV_STDOUT 32u  // after sys_pipe_write could not write everything

// ---- net.c: HTTPS over the system libcurl, loaded with dlopen in background threads
void sys_net_warm(const uint8_t *url, size_t len);  // returns at once; loads libcurl, and connects to the host unless the URL is empty
// Headers are "Name: value\n" lines. An empty body means GET. Returns a handle >= 0, or -1.
int32_t sys_net_open(const uint8_t *url, size_t url_len, const uint8_t *headers, size_t headers_len,
                      const uint8_t *body, size_t body_len);
int64_t sys_net_read(int32_t h, uint8_t *buf, size_t cap);   // >0 bytes, 0 nothing yet, -1 finished
int32_t sys_net_status(int32_t h);                           // HTTP status, 0 before headers, -1 transport error
int32_t sys_net_retry_after(int32_t h);                      // seconds the server asked to wait, 0 when it did not
int64_t sys_net_error(int32_t h, uint8_t *buf, size_t cap);  // transport error text
void sys_net_close(int32_t h);                               // cancels if still running and frees the slot
int32_t sys_net_wake_fd(void);   // used by sys_wait; -1 until started
struct pollfd;
int32_t sys_net_poll(struct pollfd *p, int32_t ms);  // poll for sys_wait's first three in one cheaper call, -2 when it cannot
void sys_net_wake_drain(void);
int sys_spare_low(int fd);  // the same file under a high number when many are open
int sys_names(void *file, const char *names, void *table);  // the functions of a library into a table of pointers; 0 when one is missing
int sys_net_events(void);   // the kqueue or epoll that sys_wait polls, made when it is needed; -1 without one
void sys_net_watch(int fd, void *wire, int once_writable);  // from now on sys_wire_event hears of it
int sys_net_watch_child(int pid, void *of);  // sys_wire_judged gets its status when it ends; not 0 when it has already
struct sockaddr;
int sys_net_local(const struct sockaddr *a, uint32_t len);  // whether it is an address of this machine or its network
int sys_net_proxy(void);    // whether the environment names a proxy

void sys_random(uint8_t *out, size_t len);  // bytes that nobody can guess, 256 at most; without them the program ends
// ---- net.c too: a door on 127.0.0.1 through which the browser comes back from a sign-in
int32_t sys_door(int32_t open);  // 1 opens it at a free port and returns that, 0 closes it; -1 when it cannot
int64_t sys_door_read(uint8_t *buf, size_t cap);  // the start of the next request, 0 when nobody asks
void sys_door_answer(const uint8_t *data, size_t len);  // answers what was read last, and hangs up

// ---- wire.c: connections of our own on macOS, without libcurl and without a thread; src/wire.blood speaks HTTP over them
int32_t sys_wire_on(void);  // whether TYP0_WIRE and the proxy settings leave requests to it
#define SYS_WIRE_TLS 1    // with TLS, and the certificate must be good for the host
#define SYS_WIRE_FAR 2    // not to an address of this machine or its network
#define SYS_WIRE_AHEAD 4  // nobody needs it yet; the next one that opens the same gets it
int32_t sys_wire_open(const uint8_t *host, size_t len, int32_t port, int32_t how);  // handle, -1 none is free, -2 this one is for libcurl
int32_t sys_wire_state(int32_t h);  // 0 not there yet, 1 open, 2 open and used before, -1 failed, -2 failed here, but libcurl may do better
int64_t sys_wire_send(int32_t h, const uint8_t *data, size_t len);  // bytes taken, 0 none now, -1 broken
int64_t sys_wire_recv(int32_t h, uint8_t *buf, size_t cap);  // >0 bytes, 0 nothing now, -1 the server has closed, -2 broken
int64_t sys_wire_why(int32_t h, uint8_t *buf, size_t cap);   // why it failed; for -1 why the last one for libcurl was that
void sys_wire_close(int32_t h, int32_t keep);  // 1: another request may follow on it, 0 not, -1 nor on any other that waits for one to this host
int32_t sys_unzip_ready(void);  // whether there is a library for gzip
// The next part of a gzip body: bytes taken << 32 | bytes made << 1 | whether that was the end, or -1.
int64_t sys_wire_unzip(int32_t h, const uint8_t *in, size_t n, uint8_t *out, size_t cap);
void sys_wire_event(void *wire, int fd, int ended);
void sys_wire_judged(void *verdict, int status);
int32_t sys_wire_tick(void);  // ends what took too long; ms until there is more to do, -1 never

// ---- proc.c: shell commands in their own process group, stdout and stderr merged
int32_t sys_proc_spawn(const uint8_t *cmd, size_t cmd_len, const uint8_t *cwd, size_t cwd_len);  // handle or -1
// The same behind a fence, which src/sandbox.blood writes; "" is none. It does not start when the system cannot enforce the fence.
int32_t sys_proc_spawn_in(const uint8_t *cmd, size_t cmd_len, const uint8_t *cwd, size_t cwd_len, const uint8_t *fence, size_t fence_len);
// For a command that outlives this program: its output goes to the file `log`. Returns its pid, which is also its group, or -1.
int32_t sys_proc_detach(const uint8_t *cmd, size_t cmd_len, const uint8_t *cwd, size_t cwd_len, const uint8_t *fence, size_t fence_len,
                        const uint8_t *log, size_t log_len);
uint64_t sys_proc_born(int32_t pid);  // when a process of this user started, 0 when it is gone: numbers are used again
void sys_proc_log(const uint8_t *path, size_t len);  // from now on this file gets "pid born" for every command that starts
int32_t sys_proc_stop(int32_t pid, uint64_t born);  // SIGTERM to its group, SIGKILL when asked again; 0 ok
int64_t sys_proc_read(int32_t h, uint8_t *buf, size_t cap);  // >0 bytes, 0 nothing now, -1 end of output
int32_t sys_proc_exit(int32_t h);   // -1 still running, else exit code (128 + signal when killed)
void sys_proc_kill(int32_t h);      // SIGTERM to the group, SIGKILL after 300 ms, never blocks the caller
void sys_proc_close(int32_t h);     // frees the slot
int32_t sys_proc_fds(int32_t *fds, int32_t cap);  // open read ends, used by sys_wait
void sys_proc_tick(void);            // reaps, escalates kills, finalizes grace
int32_t sys_proc_timeout_ms(void);   // ms until next proc timer, -1 when none
void sys_mcp_watch(int32_t delta);   // number of MCP calls waiting on server fds

// ---- fence.c: Seatbelt or Landlock around a command
void sys_fence_warm(const uint8_t *fence, size_t len);      // prepares it in the background, once
int32_t sys_fence_ready(const uint8_t *fence, size_t len);  // 0 the system cannot enforce it, 1 all but p, q and h, 2 all of it

// ---- fleet.c: for many agents at once
void sys_fleet_room(int32_t agents);  // enough file descriptors for that many
int32_t sys_clone(const uint8_t *from, size_t from_len, const uint8_t *to, size_t to_len);  // copy-on-write copy of a folder, -1 when this system has none
int32_t sys_hold(const uint8_t *path, size_t len);  // locks a file until this program ends or lets go; -1 when somebody else has it
void sys_let_go(int32_t lock);
// Deletes the folder `name` in `runs`, in a process of its own that may outlive this one.
void sys_remove_run(const uint8_t *runs, size_t runs_len, const uint8_t *name, size_t name_len);
void sys_question(int32_t open);  // 1 before a question on the terminal, 0 after it; what was typed before is no answer to it

// ---- search.c: parallel literal prefilter for the grep tool
// rels is NUL-separated paths relative to root; hits is filled with 1 per rel. 0 ok, -1 fallback.
// flags: 1 ignores the case of ASCII letters in the files, the needle has small ones; 2 reads files over 10 MB too.
int32_t sys_grep_scan(const uint8_t *root, size_t root_len, const uint8_t *rels, size_t rels_len,
                      const uint8_t *needle, size_t needle_len, int32_t flags,
                      uint8_t *hits, size_t hits_len);

// ---- files.c: files by their real path, without following any link
int32_t sys_file_look(const uint8_t *path, size_t len, uint64_t *out, size_t cap);
int64_t sys_file_read(const uint8_t *path, size_t len, uint8_t *buf, size_t cap);
int32_t sys_file_save(const uint8_t *path, size_t len, const uint8_t *data, size_t size, uint32_t mode, uint64_t stamp);
int32_t sys_file_remove(const uint8_t *path, size_t len, uint64_t stamp, size_t keep);
int32_t sys_file_date(const uint8_t *path, size_t len, uint64_t ns);
int32_t sys_file_cut(int32_t fd, uint64_t size);
int64_t sys_run(const uint8_t *argv, size_t argv_len, const uint8_t *env, size_t env_len, const uint8_t *input, size_t input_len,
                uint8_t *out, size_t cap, uint32_t ms);  // argv and env: parts that end in a zero byte
#endif
