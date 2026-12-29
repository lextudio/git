#define USE_THE_REPOSITORY_VARIABLE
#define WASM_IMPLEMENTATION
#include "../git-compat-util.h"
#include "../builtin.h"
#include "../pkt-line.h"
#include "../run-command.h"
#include "../sideband.h"
#include "../strvec.h"
#include "wasm.h"
#include <emscripten.h>

/* ---- Children */

EM_JS(int, wasm_js_run, (const char **argv, const char **env, const char *dir, int fdin, int fdout, int fderr), {
	const list = p => { const all = []; for (; HEAPU32[p >> 2]; p += 4) all.push(UTF8ToString(HEAPU32[p >> 2])); return all; };
	return Module['spawn'](list(argv), list(env), dir ? UTF8ToString(dir) : FS.cwd(), [fdin, fdout, fderr]);
});

#define FIRST_PID 100
static struct child {
	int is_used, is_pending, status, fd[3];
	char **argv, **env, *dir;
} children[64];

static struct child *child_of(int pid)
{
	int i = pid - FIRST_PID;
	return i >= 0 && i < (int)ARRAY_SIZE(children) && children[i].is_used ? &children[i] : NULL;
}

int wasm_pipe(int fd[2])
{
	char path[] = "/tmp/pipe-XXXXXX";

	fd[1] = mkstemp(path);
	if (fd[1] < 0)
		return -1;
	fd[0] = open(path, O_RDONLY);
	unlink(path);
	return fd[0] < 0 ? -1 : 0;
}

static char **copy_list(const char **list)
{
	struct strvec all = STRVEC_INIT;

	strvec_pushv(&all, list);
	return (char **)strvec_detach(&all);
}

static void free_list(char **list)
{
	for (char **p = list; *p; p++)
		free(*p);
	free(list);
}

void wasm_run_pending(int pid)
{
	struct child *child = child_of(pid);

	if (!child || !child->is_pending)
		return;
	child->is_pending = 0;
	child->status = wasm_js_run((const char **)child->argv, (const char **)child->env, child->dir, child->fd[0], child->fd[1], child->fd[2]);
	for (int i = 0; i < 3; i++)
		if (child->fd[i] >= 0)
			close(child->fd[i]);
	free_list(child->argv);
	free_list(child->env);
	FREE_AND_NULL(child->dir);
}

int wasm_spawn(const char **argv, const char **env, const char *dir, int in, int out, int err, int later)
{
	const char *name = strrchr(argv[0], '/');
	struct child *child = children;

	/* There is no other program, and no shell. */
	if (strcmp(name ? name + 1 : argv[0], "git")) {
		errno = ENOENT;
		return -1;
	}
	while (child->is_used)
		if (++child == children + ARRAY_SIZE(children)) {
			errno = EAGAIN;
			return -1;
		}
	child->is_used = child->is_pending = 1;
	child->argv = copy_list(argv);
	child->env = copy_list(env);
	child->dir = xstrdup_or_null(dir);
	child->fd[0] = in < 0 ? -1 : dup(in);
	child->fd[1] = out < 0 ? -1 : dup(out);
	child->fd[2] = err < 0 ? -1 : dup(err);
	if (!later)
		wasm_run_pending(FIRST_PID + (child - children));
	return FIRST_PID + (child - children);
}

int wasm_waitpid(int pid, int *status, int options UNUSED)
{
	struct child *child = child_of(pid);

	if (!child) {
		errno = ECHILD;
		return -1;
	}
	wasm_run_pending(pid);
	*status = (child->status & 255) << 8;
	child->is_used = 0;
	return pid;
}

/* ---- The transport */

EM_JS_DEPS(wasm_connect, "$stringToNewUTF8,$UTF8ToString,malloc");
/* Gives a text that says why there is no connection, or NULL. */
EM_JS(char *, wasm_js_connect, (int *fd, const char *url, const char *service, int is_v2), {
	const connection = Module['connect'](UTF8ToString(url), UTF8ToString(service), !!is_v2);
	if (typeof connection === 'string')
		return stringToNewUTF8(connection);
	const path = Module['makeDevice']({ read: connection.read, write: connection.write });
	HEAP32[fd >> 2] = FS.open(path, 0).fd;
	HEAP32[(fd >> 2) + 1] = FS.open(path, 1).fd;
	return 0;
});

void wasm_connect(int fd[2], const char *url, const char *service, int is_v2)
{
	char *reason = wasm_js_connect(fd, url, service, is_v2);

	if (reason)
		die("%s", reason);
}

static struct {
	const char *me;
	int in, is_done, result, at, len;
	struct strbuf scratch;
	char buf[LARGE_PACKET_MAX + 1];
} demux = { .scratch = STRBUF_INIT };

/* As recv_sideband(), a part at a time. Gives the number of bytes at *data, 0 at the end. */
EMSCRIPTEN_KEEPALIVE int wasm_read_demux(const char **data, int most)
{
	while (demux.at == demux.len) {
		enum sideband_type type;
		int len, status;

		if (demux.is_done)
			return 0;
		status = packet_read_with_status(demux.in, NULL, NULL, demux.buf, LARGE_PACKET_MAX, &len, PACKET_READ_GENTLE_ON_EOF);
		if (!demultiplex_sideband(demux.me, status, demux.buf, len, 0, &demux.scratch, &type))
			continue;
		if (type == SIDEBAND_PRIMARY) {
			demux.at = 1;
			demux.len = len;
		} else {
			demux.is_done = 1;
			demux.result = type;
		}
	}
	*data = demux.buf + demux.at;
	if (most > demux.len - demux.at)
		most = demux.len - demux.at;
	demux.at += most;
	return most;
}

/* The reader may be a child. It reads here all the same: only this instance knows what has come. */
EM_JS(int, wasm_js_open_demux, (void), {
	const place = _malloc(4);
	return FS.open(Module['makeDevice']({
		read(buffer, offset, length) {
			const count = _wasm_read_demux(place, length), from = HEAPU32[place >> 2];
			buffer.set(HEAPU8.subarray(from, from + count), offset);
			return count;
		},
	}), 0).fd;
});

int wasm_start_demux(struct async *async, const char *me)
{
	demux.me = me;
	demux.in = *(int *)async->data;
	demux.is_done = demux.at = demux.len = 0;
	async->out = wasm_js_open_demux();
	return 0;
}

int wasm_finish_demux(struct async *async UNUSED)
{
	const char *data;

	while (wasm_read_demux(&data, LARGE_PACKET_MAX))
		; /* What the server says at the end. */
	return demux.result;
}

int wasm_has_second_passed(void)
{
	static double last;
	double now = emscripten_get_now();

	if (!last)
		last = now;
	if (now - last < 1000)
		return 0;
	last = now;
	return 1;
}

/* ---- git-submodule.sh, whose commands are in submodule--helper */

int cmd_submodule(int argc, const char **argv, const char *prefix, struct repository *repo)
{
	static const char *const commands[] = {
		"add", "foreach", "init", "deinit", "update", "set-branch", "set-url", "status", "summary", "sync", "absorbgitdirs", NULL
	};
	const char *command = NULL;
	int is_quiet = 0, is_cached = 0;
	struct strvec args = STRVEC_INIT;

	for (argc--, argv++; argc && !command; argc--, argv++) {
		if (!strcmp(*argv, "-q") || !strcmp(*argv, "--quiet"))
			is_quiet = 1;
		else if (!strcmp(*argv, "--cached"))
			is_cached = 1;
		else {
			for (const char *const *p = commands; *p; p++)
				if (!strcmp(*argv, *p))
					command = *p;
			if (!command)
				break;
		}
	}
	if (!command && !argc)
		command = "status";
	if (!command || (is_cached && strcmp(command, "status") && strcmp(command, "summary")))
		usage("git submodule [--quiet] [--cached] [add | status | init | deinit | update | set-branch | set-url | summary | foreach | sync | absorbgitdirs] [<args>]");

	strvec_pushl(&args, "submodule--helper", command, NULL);
	if (is_quiet)
		strvec_push(&args, "--quiet");
	if (is_cached)
		strvec_push(&args, "--cached");
	/* What follows a command to run in each submodule belongs to that command. */
	if (!strcmp(command, "foreach")) {
		for (; *argv && **argv == '-' && strcmp(*argv, "--"); argv++)
			strvec_push(&args, *argv);
		if (!*argv || strcmp(*argv, "--"))
			strvec_push(&args, "--");
	}
	strvec_pushv(&args, argv);
	/* The addresses do not come directly from the user. */
	setenv("GIT_PROTOCOL_FROM_USER", "0", 1);
	return cmd_submodule__helper(args.nr, args.v, prefix, repo);
}
