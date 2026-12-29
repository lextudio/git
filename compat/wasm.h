#ifndef COMPAT_WASM_H
#define COMPAT_WASM_H
/*
 * git in WebAssembly, where nothing runs beside a process: a child runs to its end in an instance of its own (git.js of command-tools) while its parent
 * waits, and a pipe is a file.
 */
struct async;

int wasm_pipe(int fd[2]);
/* With `later` the child starts at wasm_run_pending() or wasm_waitpid(), when its input is there. */
int wasm_spawn(const char **argv, const char **env, const char *dir, int in, int out, int err, int later);
void wasm_run_pending(int pid);
int wasm_waitpid(int pid, int *status, int options);

/* Instead of git-remote-https. Dies when there is no answer. */
void wasm_connect(int fd[2], const char *url, const char *service, int is_v2);
/* Instead of an async that takes the bands apart: that happens when somebody reads. async->data is the connection. */
int wasm_start_demux(struct async *async, const char *me);
int wasm_finish_demux(struct async *async);

/* There is no SIGALRM. */
int wasm_has_second_passed(void);

#ifndef WASM_IMPLEMENTATION
#define pipe wasm_pipe
#define waitpid wasm_waitpid
#endif
#endif
