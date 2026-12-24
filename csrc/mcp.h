// Stdio MCP servers: direct argv spawn with pipes, nonblocking I/O.
#ifndef MCP_H
#define MCP_H
#include <stddef.h>
#include <stdint.h>

// argv and env are blocks of NUL-terminated entries.
// env entries are KEY=VAL to set a variable or KEY alone to unset it.
int32_t sys_mcp_spawn(const uint8_t *argv, size_t argv_len,
                      const uint8_t *env, size_t env_len,
                      const uint8_t *cwd, size_t cwd_len);
int64_t sys_mcp_write(int32_t h, const uint8_t *data, size_t len);  // >0 written, 0 would block, -1 closed
int64_t sys_mcp_read(int32_t h, uint8_t *buf, size_t cap);          // >0 bytes, 0 nothing now, -1 end
void sys_mcp_close(int32_t h);
int32_t sys_mcp_fds(int32_t *fds, int32_t cap);  // open read ends, used by sys_wait
#endif
