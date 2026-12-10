/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - cliairplay multi-speaker session backend and DACP listener
 *
 * Spawns one cliairplay --ptp-shared child per speaker in the active target,
 * monitors [STATUS] / [EVENT] lines on stdout, coordinates a single shared
 * START_UNIX_MS PTP anchor across all children (re-aligning once if a cold
 * clock pushed an anchor forward), and serves a lightweight DACP HTTP listener
 * authorized strictly by per-session Active-Remote tokens so hardware volume
 * buttons on HomePods mirror back to PipeWire.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "util.h"
#include "backend.h"

/* Wait up to 900 ms after all children connect for PTP Delay_Req lock */
#define CLOCK_SETTLE_MAX_NS (900 * SPA_NSEC_PER_MSEC)
#define FLUSH_TIMEOUT_NS (3 * SPA_NSEC_PER_SEC)

enum backend_phase {
	PHASE_IDLE = 0,
	PHASE_CONNECTING,
	PHASE_STREAMING,
	PHASE_PAUSED,
	PHASE_FLUSHING,
};

struct child {
	struct backend *backend;
	char *id;
	char *name;
	pid_t pid;
	uint32_t active_remote;

	int stdout_fd;
	struct spa_source *stdout_io;
	char line_buf[4096];
	size_t line_len;

	int cmd_fd;
	char *cmd_path;

	bool connected;
	bool clock_ready;
	bool flushed;
	bool started;
	bool failed;
	bool exited;
	int64_t at_unix_ms;
};

struct dacp_conn {
	struct backend *backend;
	int fd;
	uint64_t accepted_ns;
	struct spa_source *io;
	struct dacp_conn *next;
};

struct backend {
	struct pw_loop *loop;
	const struct config *cfg;
	struct engine *engine;
	char dacp_id[17];
	const struct backend_events *events;
	void *events_data;

	struct child children[ENGINE_MAX_STREAMS];
	int n_children;
	uint64_t session_seq;
	enum backend_phase phase;
	bool want_paused;
	uint64_t all_connected_ns;
	uint64_t flush_started_ns;
	int64_t last_start_ms;
	bool realigned;
	bool confirmed;
	bool failed;

	/* Last metadata staged so it can be sent with START or on track change */
	char *staged_meta;

	/* DACP listener (TCP cfg->dacp_port) */
	int dacp_fd;
	struct spa_source *dacp_io;
	struct dacp_conn *dacp_conns;
};

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

static uint32_t random_u32(void)
{
	uint32_t v = (uint32_t)getpid() ^ (uint32_t)mono_ns();
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t r = read(fd, &v, sizeof(v));
		(void)r;
		close(fd);
	}
	return (v & 0x7fffffffU) | 0x10000000U;
}

static void cmd_write_all(struct child *c, const char *s)
{
	size_t len;
	ssize_t r;

	if (c->cmd_fd < 0 || !s || !*s)
		return;
	len = strlen(s);
	r = write(c->cmd_fd, s, len);
	(void)r;
}

static void broadcast_cmd(struct backend *b, const char *s)
{
	for (int i = 0; i < b->n_children; i++)
		cmd_write_all(&b->children[i], s);
}

static void sanitize_line_val(char *dst, size_t cap, const char *src)
{
	size_t j = 0;

	if (!src) {
		dst[0] = '\0';
		return;
	}
	for (const char *p = src; *p && j + 1 < cap; p++) {
		if (*p == '\n' || *p == '\r')
			dst[j++] = ' ';
		else
			dst[j++] = *p;
	}
	dst[j] = '\0';
}

static void commit_group_start(struct backend *b, bool send_staged_meta)
{
	int64_t commit_ms = engine_commit_live_trim(b->engine);
	int64_t start_ms = commit_ms + b->cfg->start_buffer_ms;
	char cmd[256];

	b->last_start_ms = start_ms;
	snprintf(cmd, sizeof(cmd),
		 "START_UNIX_MS=%" PRId64 "\nACTION=START\n",
		 start_ms);

	for (int i = 0; i < b->n_children; i++) {
		b->children[i].started = false;
		if (send_staged_meta && b->staged_meta)
			cmd_write_all(&b->children[i], b->staged_meta);
		cmd_write_all(&b->children[i], cmd);
	}
	b->phase = PHASE_STREAMING;
}

static void begin_group_flush(struct backend *b)
{
	engine_close_gate(b->engine);
	for (int i = 0; i < b->n_children; i++) {
		b->children[i].flushed = false;
		b->children[i].started = false;
	}
	broadcast_cmd(b, "ACTION=FLUSH\n");
	b->phase = PHASE_FLUSHING;
	b->flush_started_ns = mono_ns();
}

static void check_flush_completion(struct backend *b)
{
	if (b->n_children == 0 || b->phase != PHASE_FLUSHING || b->failed)
		return;

	for (int i = 0; i < b->n_children; i++) {
		if (b->children[i].failed || b->children[i].exited) {
			b->failed = true;
			return;
		}
		if (!b->children[i].flushed)
			return;
	}

	if (b->want_paused) {
		b->want_paused = false;
		broadcast_cmd(b, "ACTION=PAUSE\n");
		b->phase = PHASE_PAUSED;
		return;
	}
	commit_group_start(b, false);
}

static void check_start_readiness(struct backend *b, uint64_t now)
{
	bool all_conn = true, all_clock = true;

	if (b->n_children == 0 || b->phase != PHASE_CONNECTING || b->failed)
		return;

	for (int i = 0; i < b->n_children; i++) {
		if (b->children[i].failed || b->children[i].exited) {
			b->failed = true;
			return;
		}
		all_conn &= b->children[i].connected;
		all_clock &= b->children[i].clock_ready;
	}
	if (!all_conn)
		return;

	if (b->all_connected_ns == 0)
		b->all_connected_ns = now;

	if (all_clock || elapsed_ns(now, b->all_connected_ns) >= CLOCK_SETTLE_MAX_NS)
		commit_group_start(b, true);
}

static void check_group_alignment(struct backend *b)
{
	int64_t min_at = INT64_MAX, max_at = INT64_MIN;

	if (b->n_children == 0 || b->phase != PHASE_STREAMING || b->failed)
		return;

	for (int i = 0; i < b->n_children; i++) {
		if (!b->children[i].started)
			return;
		if (b->children[i].at_unix_ms < min_at)
			min_at = b->children[i].at_unix_ms;
		if (b->children[i].at_unix_ms > max_at)
			max_at = b->children[i].at_unix_ms;
	}

	if (!b->realigned &&
	    ((b->n_children > 1 && max_at - min_at > 2) ||
	     (max_at > 0 && llabs(max_at - b->last_start_ms) > 25))) {
		pw_log_info("re-aligning AirPlay start across %d speaker%s (skew %" PRId64 " ms, drift %" PRId64 " ms)",
			    b->n_children, b->n_children > 1 ? "s" : "",
			    max_at - min_at, max_at - b->last_start_ms);
		b->realigned = true;
		begin_group_flush(b);
		return;
	}

	b->confirmed = true;
}

static void handle_child_line(struct child *c, const char *line)
{
	struct backend *b = c->backend;

	if (strncmp(line, "[STATUS] connected", 18) == 0) {
		c->connected = true;
		check_start_readiness(b, mono_ns());
		return;
	}
	if (strncmp(line, "[STATUS] clock_ready", 20) == 0) {
		if (strstr(line, "state=ready") || strstr(line, "mode=ntp"))
			c->clock_ready = true;
		check_start_readiness(b, mono_ns());
		return;
	}
	if (strncmp(line, "[STATUS] flushed", 16) == 0) {
		c->flushed = true;
		check_flush_completion(b);
		return;
	}
	if (strncmp(line, "[STATUS] started ", 17) == 0) {
		long long req = 0, at = 0;
		const char *p_req = strstr(line, "requested_unix_ms=");
		const char *p_at = strstr(line, "at_unix_ms=");

		if (b->phase != PHASE_STREAMING)
			return;
		if (p_req)
			req = strtoll(p_req + 18, NULL, 10);
		if (p_at)
			at = strtoll(p_at + 11, NULL, 10);
		(void)req;
		c->started = true;
		c->at_unix_ms = (int64_t)at;
		check_group_alignment(b);
		return;
	}
	if (strncmp(line, "[STATUS] playing", 16) == 0) {
		b->confirmed = true;
		return;
	}
	if (strncmp(line, "[EVENT] remote command=", 23) == 0) {
		char cmd[64];
		const char *src = line + 23;
		size_t j = 0;

		while (src[j] && !isspace((unsigned char)src[j]) && j + 1 < sizeof(cmd)) {
			cmd[j] = src[j];
			j++;
		}
		cmd[j] = '\0';
		if (*cmd && b->events && b->events->remote_command)
			b->events->remote_command(b->events_data, cmd);
		return;
	}
	if (strncmp(line, "[ERROR]", 7) == 0) {
		if (strstr(line, "code=auth_required") || strstr(line, "code=pairing_refused"))
			pw_log_warn("'%s' requires PIN pairing: run 'pw-airplayd --pair \"%s\"'",
				    c->name, c->name);
		else
			pw_log_warn("'%s': %s", c->name, line);
		c->failed = true;
		b->failed = true;
		return;
	}
	if (config_debug_level(b->cfg) >= 5)
		pw_log_info("[%s] %s", c->name, line);
}

static void on_child_stdout(void *data, int fd, uint32_t mask)
{
	struct child *c = data;

	if (mask & SPA_IO_IN) {
		ssize_t n = read(fd, c->line_buf + c->line_len,
				 sizeof(c->line_buf) - c->line_len - 1);
		if (n > 0) {
			char *nl;
			c->line_len += (size_t)n;
			c->line_buf[c->line_len] = '\0';
			while ((nl = strchr(c->line_buf, '\n'))) {
				*nl = '\0';
				if (nl > c->line_buf && nl[-1] == '\r')
					nl[-1] = '\0';
				if (*c->line_buf)
					handle_child_line(c, c->line_buf);
				c->line_len -= (size_t)(nl + 1 - c->line_buf);
				memmove(c->line_buf, nl + 1, c->line_len + 1);
			}
			if (c->line_len >= sizeof(c->line_buf) - 1)
				c->line_len = 0;
		} else if (n == 0) {
			mask |= SPA_IO_HUP;
		}
	}

	if (mask & (SPA_IO_HUP | SPA_IO_ERR)) {
		if (c->stdout_io) {
			pw_loop_destroy_source(c->backend->loop, c->stdout_io);
			c->stdout_io = NULL;
		}
		if (c->stdout_fd >= 0) {
			close(c->stdout_fd);
			c->stdout_fd = -1;
		}
		c->exited = true;
		c->backend->failed = true;
	}
}

static void teardown_child(struct backend *b, struct child *c)
{
	if (c->cmd_fd >= 0) {
		cmd_write_all(c, "ACTION=DISCONNECT\n");
	}
	if (c->stdout_io) {
		pw_loop_destroy_source(b->loop, c->stdout_io);
		c->stdout_io = NULL;
	}
	if (c->stdout_fd >= 0) {
		close(c->stdout_fd);
		c->stdout_fd = -1;
	}
	if (c->cmd_fd >= 0) {
		close(c->cmd_fd);
		c->cmd_fd = -1;
	}
	if (c->cmd_path) {
		unlink(c->cmd_path);
		free(c->cmd_path);
		c->cmd_path = NULL;
	}
	if (c->pid > 0) {
		int status;
		pid_t r = waitpid(c->pid, &status, WNOHANG);
		if (r == 0) {
			/* Give cliairplay up to 250 ms to flush RTSP TEARDOWN */
			for (int k = 0; k < 25; k++) {
				usleep(10000);
				r = waitpid(c->pid, &status, WNOHANG);
				if (r != 0)
					break;
			}
			if (r == 0) {
				kill(c->pid, SIGTERM);
				for (int k = 0; k < 20; k++) {
					usleep(10000);
					r = waitpid(c->pid, &status, WNOHANG);
					if (r != 0)
						break;
				}
				if (r == 0) {
					kill(c->pid, SIGKILL);
					waitpid(c->pid, &status, 0);
				}
			}
		}
		c->pid = -1;
	}
	free(c->id);
	free(c->name);
	memset(c, 0, sizeof(*c));
	c->stdout_fd = -1;
	c->cmd_fd = -1;
	c->pid = -1;
}

/* ----------------------------- DACP Listener ------------------------------ */

static struct child *find_by_active_remote(struct backend *b, uint32_t ar)
{
	if (ar == 0)
		return NULL;
	for (int i = 0; i < b->n_children; i++)
		if (b->children[i].active_remote == ar)
			return &b->children[i];
	return NULL;
}

static void handle_dacp_client(struct backend *b, int fd)
{
	char req[2048];
	ssize_t n = recv(fd, req, sizeof(req) - 1, MSG_DONTWAIT);
	const char *ar_hdr, *line_end, *path;
	uint32_t ar = 0;
	struct child *c;

	if (n <= 0)
		return;
	req[n] = '\0';

	ar_hdr = strcasestr(req, "\nActive-Remote:");
	if (ar_hdr) {
		ar_hdr += strlen("\nActive-Remote:");
		while (*ar_hdr == ' ' || *ar_hdr == '\t')
			ar_hdr++;
		ar = (uint32_t)strtoul(ar_hdr, NULL, 10);
	}
	c = find_by_active_remote(b, ar);
	if (!c) {
		const char *forb = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		ssize_t w = send(fd, forb, strlen(forb), MSG_NOSIGNAL);
		(void)w;
		return;
	}

	line_end = strstr(req, "\r\n");
	if (line_end)
		*(char *)line_end = '\0';
	path = strchr(req, ' ');
	if (path)
		path++;

	if (path && strncmp(path, "/ctrl-int/1/", 12) == 0) {
		const char *verb = path + 12;
		const char *vol_q = strstr(verb, "dmcp.device-volume=");

		if (vol_q) {
			double db = strtod(vol_q + strlen("dmcp.device-volume="), NULL);
			int pct = (db <= -30.0) ? 0 : (int)lround(SPA_CLAMP((db + 30.0) / 30.0, 0.0, 1.0) * 100.0);
			char vcmd[64];

			snprintf(vcmd, sizeof(vcmd), "VOLUME_DB=%.2f\n", db);
			cmd_write_all(c, vcmd);
			if (b->events && b->events->device_volume)
				b->events->device_volume(b->events_data, c->id, pct);
		} else if (b->events && b->events->remote_command) {
			if (strncmp(verb, "playpause", 9) == 0)
				b->events->remote_command(b->events_data, "playpause");
			else if (strncmp(verb, "pause", 5) == 0)
				b->events->remote_command(b->events_data, "pause");
			else if (strncmp(verb, "playresume", 10) == 0 || strncmp(verb, "play", 4) == 0)
				b->events->remote_command(b->events_data, "play");
			else if (strncmp(verb, "nextitem", 8) == 0)
				b->events->remote_command(b->events_data, "next");
			else if (strncmp(verb, "previtem", 8) == 0)
				b->events->remote_command(b->events_data, "prev");
		}
	}

	{
		const char *ok = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		ssize_t w = send(fd, ok, strlen(ok), MSG_NOSIGNAL);
		(void)w;
	}
}

static void close_dacp_conn(struct backend *b, struct dacp_conn *dc)
{
	struct dacp_conn **pp;

	for (pp = &b->dacp_conns; *pp; pp = &(*pp)->next) {
		if (*pp == dc) {
			*pp = dc->next;
			break;
		}
	}
	if (dc->io)
		pw_loop_destroy_source(b->loop, dc->io);
	if (dc->fd >= 0)
		close(dc->fd);
	free(dc);
}

static void on_dacp_conn_io(void *data, int fd, uint32_t mask)
{
	struct dacp_conn *dc = data;
	struct backend *b = dc->backend;

	if (mask & SPA_IO_IN)
		handle_dacp_client(b, fd);
	close_dacp_conn(b, dc);
}

static void on_dacp_io(void *data, int fd, uint32_t mask)
{
	struct backend *b = data;

	if (!(mask & SPA_IO_IN))
		return;
	for (;;) {
		struct dacp_conn *dc;
		int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (cfd < 0)
			break;
		dc = xcalloc(1, sizeof(*dc));
		dc->backend = b;
		dc->fd = cfd;
		dc->accepted_ns = mono_ns();
		dc->io = pw_loop_add_io(b->loop, cfd, SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR,
					false, on_dacp_conn_io, dc);
		dc->next = b->dacp_conns;
		b->dacp_conns = dc;
	}
}

static void init_dacp_listener(struct backend *b)
{
	struct sockaddr_in addr = { 0 };
	int one = 1, fd;

	b->dacp_fd = -1;
	if (b->cfg->dacp_port <= 0)
		return;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)b->cfg->dacp_port);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
		pw_log_warn("can't bind DACP port %d: %m (speaker volume feedback disabled)",
			    b->cfg->dacp_port);
		close(fd);
		return;
	}
	b->dacp_fd = fd;
	b->dacp_io = pw_loop_add_io(b->loop, fd, SPA_IO_IN, false, on_dacp_io, b);
}

/* ---------------------------------- API ----------------------------------- */

struct backend *backend_new(struct pw_loop *loop, const struct config *cfg,
			    struct engine *engine, const char *dacp_id,
			    const struct backend_events *events, void *data)
{
	struct backend *b = xcalloc(1, sizeof(*b));

	b->loop = loop;
	b->cfg = cfg;
	b->engine = engine;
	snprintf(b->dacp_id, sizeof(b->dacp_id), "%s", dacp_id);
	b->events = events;
	b->events_data = data;
	for (int i = 0; i < ENGINE_MAX_STREAMS; i++) {
		b->children[i].stdout_fd = -1;
		b->children[i].cmd_fd = -1;
		b->children[i].pid = -1;
	}
	init_dacp_listener(b);
	return b;
}

void backend_free(struct backend *b)
{
	if (!b)
		return;
	backend_stop(b);
	while (b->dacp_conns)
		close_dacp_conn(b, b->dacp_conns);
	if (b->dacp_io)
		pw_loop_destroy_source(b->loop, b->dacp_io);
	if (b->dacp_fd >= 0)
		close(b->dacp_fd);
	free(b->staged_meta);
	free(b);
}

static int spawn_child(struct backend *b, struct child *c, int idx,
		       const struct backend_target *t, int *stdin_write_fd)
{
	int in_pipe[2] = { -1, -1 }, out_pipe[2] = { -1, -1 };
	char cmd_path[512], port_s[16], vol_s[16], sr_s[16], bd_s[16], dbg_s[16], ar_s[32];
	pid_t pid;

	*stdin_write_fd = -1;
	snprintf(cmd_path, sizeof(cmd_path), "%s/cmd-%d-%" PRIu64 "-%d.fifo",
		 b->cfg->runtime_dir, (int)getpid(), b->session_seq, idx);
	unlink(cmd_path);
	if (mkfifo(cmd_path, 0600) < 0)
		return -errno;

	c->cmd_fd = open(cmd_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (c->cmd_fd < 0) {
		int err = errno;
		unlink(cmd_path);
		return -err;
	}
	c->cmd_path = xstrdup(cmd_path);

	if (pipe2(in_pipe, O_CLOEXEC) < 0) {
		int err = errno;
		close(c->cmd_fd);
		c->cmd_fd = -1;
		unlink(cmd_path);
		free(c->cmd_path);
		c->cmd_path = NULL;
		return -err;
	}
	if (pipe2(out_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
		int err = errno;
		close(in_pipe[0]);
		close(in_pipe[1]);
		close(c->cmd_fd);
		c->cmd_fd = -1;
		unlink(cmd_path);
		free(c->cmd_path);
		c->cmd_path = NULL;
		return -err;
	}
	fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);

	c->backend = b;
	c->id = xstrdup(t->speaker->id);
	c->name = xstrdup(t->speaker->name);
	c->active_remote = random_u32();

	snprintf(port_s, sizeof(port_s), "%u", (unsigned)t->speaker->port);
	snprintf(vol_s, sizeof(vol_s), "%d", t->volume);
	snprintf(sr_s, sizeof(sr_s), "%d", b->cfg->sample_rate);
	snprintf(bd_s, sizeof(bd_s), "%d", b->cfg->bit_depth);
	snprintf(dbg_s, sizeof(dbg_s), "%d", config_debug_level(b->cfg));
	snprintf(ar_s, sizeof(ar_s), "%u", c->active_remote);

	pid = fork();
	if (pid < 0) {
		int err = errno;
		close(in_pipe[0]); close(in_pipe[1]);
		close(out_pipe[0]); close(out_pipe[1]);
		teardown_child(b, c);
		return -err;
	}

	if (pid == 0) {
		const char *argv[48];
		int a = 0;
		sigset_t empty;

		prctl(PR_SET_PDEATHSIG, SIGTERM);
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);
		signal(SIGPIPE, SIG_DFL);

		dup2(in_pipe[0], STDIN_FILENO);
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(out_pipe[1], STDERR_FILENO);

		argv[a++] = b->cfg->cliairplay_bin;
		argv[a++] = "--protocol";
		argv[a++] = "airplay2";
		argv[a++] = "--port";
		argv[a++] = port_s;
		argv[a++] = "--ptp-shared";
		argv[a++] = "--timing";
		argv[a++] = "ptp";
		argv[a++] = "--dacp";
		argv[a++] = b->dacp_id;
		argv[a++] = "--activeremote";
		argv[a++] = ar_s;
		argv[a++] = "--client-name";
		argv[a++] = b->cfg->sender_name;
		argv[a++] = "--name";
		argv[a++] = t->speaker->name;
		argv[a++] = "--volume";
		argv[a++] = vol_s;
		argv[a++] = "--samplerate";
		argv[a++] = sr_s;
		argv[a++] = "--bitdepth";
		argv[a++] = bd_s;
		argv[a++] = "--channels";
		argv[a++] = "2";
		argv[a++] = "--debug";
		argv[a++] = dbg_s;
		if (t->speaker->local_address && *t->speaker->local_address) {
			argv[a++] = "--if";
			argv[a++] = t->speaker->local_address;
			argv[a++] = "--publish-ip";
			argv[a++] = t->speaker->local_address;
		}
		if (t->speaker->model && *t->speaker->model) {
			argv[a++] = "--am";
			argv[a++] = t->speaker->model;
		}
		if (t->speaker->txt && *t->speaker->txt) {
			argv[a++] = "--txt";
			argv[a++] = t->speaker->txt;
		}
		if (t->auth && *t->auth) {
			argv[a++] = "--auth";
			argv[a++] = t->auth;
		} else {
			argv[a++] = "--ap2-native";
		}
		if (t->password && *t->password) {
			argv[a++] = "--password";
			argv[a++] = t->password;
		}
		argv[a++] = "--cmdpipe";
		argv[a++] = cmd_path;
		argv[a++] = t->speaker->address;
		argv[a] = NULL;

		execvp(b->cfg->cliairplay_bin, (char *const *)argv);
		_exit(127);
	}

	close(in_pipe[0]);
	close(out_pipe[1]);
	c->pid = pid;
	c->stdout_fd = out_pipe[0];
	c->stdout_io = pw_loop_add_io(b->loop, c->stdout_fd,
				      SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR,
				      false, on_child_stdout, c);
	*stdin_write_fd = in_pipe[1];
	return 0;
}

int backend_start(struct backend *b, const struct backend_target *targets, int n_targets)
{
	struct engine_stream_spec specs[ENGINE_MAX_STREAMS];
	int res;

	if (n_targets <= 0 || n_targets > ENGINE_MAX_STREAMS)
		return -EINVAL;

	backend_stop(b);
	b->session_seq++;
	b->phase = PHASE_CONNECTING;
	b->want_paused = false;
	b->all_connected_ns = 0;
	b->flush_started_ns = 0;
	b->last_start_ms = 0;
	b->realigned = false;
	b->confirmed = false;
	b->failed = false;

	for (int i = 0; i < n_targets; i++) {
		int in_fd = -1;

		res = spawn_child(b, &b->children[i], i, &targets[i], &in_fd);
		if (res < 0) {
			b->n_children = i;
			for (int k = 0; k < i; k++)
				close(specs[k].fd);
			backend_stop(b);
			return res;
		}
		specs[i].fd = in_fd;
		specs[i].channel = targets[i].channel;
		b->n_children = i + 1;
	}

	res = engine_start(b->engine, specs, n_targets);
	if (res < 0) {
		for (int i = 0; i < n_targets; i++)
			close(specs[i].fd);
		backend_stop(b);
		return res;
	}
	check_start_readiness(b, mono_ns());
	return 0;
}

void backend_stop(struct backend *b)
{
	engine_stop(b->engine);
	for (int i = 0; i < b->n_children; i++)
		teardown_child(b, &b->children[i]);
	b->n_children = 0;
	b->phase = PHASE_IDLE;
	b->want_paused = false;
	b->realigned = false;
	b->confirmed = false;
	b->failed = false;
	b->all_connected_ns = 0;
	b->flush_started_ns = 0;
	b->last_start_ms = 0;
	free(b->staged_meta);
	b->staged_meta = NULL;
}

void backend_tick(struct backend *b, uint64_t now_ns)
{
	struct dacp_conn *dc = b->dacp_conns;

	while (dc) {
		struct dacp_conn *next = dc->next;
		if (elapsed_ns(now_ns, dc->accepted_ns) > 2 * SPA_NSEC_PER_SEC)
			close_dacp_conn(b, dc);
		dc = next;
	}

	if (b->n_children == 0)
		return;

	for (int i = 0; i < b->n_children; i++) {
		struct child *c = &b->children[i];
		int status;

		if (c->pid > 0 && waitpid(c->pid, &status, WNOHANG) == c->pid) {
			c->pid = -1;
			c->exited = true;
			b->failed = true;
		}
	}
	if (!b->failed && b->phase == PHASE_FLUSHING &&
	    elapsed_ns(now_ns, b->flush_started_ns) > FLUSH_TIMEOUT_NS) {
		pw_log_warn("cliairplay flush timed out");
		b->failed = true;
	}
	check_start_readiness(b, now_ns);
}

bool backend_is_active(const struct backend *b)
{
	return b->n_children > 0 && !b->failed;
}

bool backend_is_confirmed(const struct backend *b)
{
	return b->confirmed && !b->failed;
}

bool backend_has_failed(const struct backend *b)
{
	return b->n_children > 0 && b->failed;
}

int backend_set_volume(struct backend *b, const char *speaker_id, int pct)
{
	char cmd[32];

	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	snprintf(cmd, sizeof(cmd), "VOLUME=%d\n", pct);
	for (int i = 0; i < b->n_children; i++)
		if (strcasecmp(b->children[i].id, speaker_id) == 0)
			cmd_write_all(&b->children[i], cmd);
	return 0;
}

int backend_pause(struct backend *b)
{
	if (b->n_children == 0 || b->phase == PHASE_IDLE || b->phase == PHASE_CONNECTING)
		return -EAGAIN;
	if (b->phase == PHASE_PAUSED)
		return 0;
	if (b->phase == PHASE_FLUSHING) {
		b->want_paused = true;
		return 0;
	}
	engine_close_gate(b->engine);
	broadcast_cmd(b, "ACTION=PAUSE\n");
	b->phase = PHASE_PAUSED;
	return 0;
}

int backend_resume(struct backend *b)
{
	if (b->n_children == 0)
		return 0;
	if (b->phase == PHASE_FLUSHING) {
		b->want_paused = false;
		return 0;
	}
	if (b->phase != PHASE_PAUSED)
		return 0;
	b->want_paused = false;
	begin_group_flush(b);
	return 0;
}

void backend_send_metadata(struct backend *b, const struct backend_metadata *md)
{
	char title[512], artist[512], album[512], art[1024], cmd[3072];
	bool started = (b->phase == PHASE_STREAMING || b->phase == PHASE_PAUSED ||
			b->phase == PHASE_FLUSHING);

	if (!md)
		return;
	if (md->progress_only) {
		snprintf(cmd, sizeof(cmd),
			 "DURATION=%d\nPROGRESS=%d\nACTION=SENDMETA\n",
			 md->duration_s > 0 ? md->duration_s : 0,
			 md->progress_s > 0 ? md->progress_s : 0);
		if (started)
			broadcast_cmd(b, cmd);
		return;
	}

	sanitize_line_val(title, sizeof(title), md->title);
	sanitize_line_val(artist, sizeof(artist), md->artist);
	sanitize_line_val(album, sizeof(album), md->album);
	sanitize_line_val(art, sizeof(art), md->artwork_path ? md->artwork_path : "");

	snprintf(cmd, sizeof(cmd),
		 "TITLE=%s\nARTIST=%s\nALBUM=%s\nDURATION=%d\nPROGRESS=%d\nARTWORKFILE=%s\nACTION=SENDMETA\n",
		 title, artist, album,
		 md->duration_s > 0 ? md->duration_s : 0,
		 md->progress_s > 0 ? md->progress_s : 0,
		 art);

	free(b->staged_meta);
	b->staged_meta = xstrdup(cmd);
	if (started)
		broadcast_cmd(b, cmd);
}

int backend_pair_interactive(const struct config *cfg, struct state_store *st,
			     const struct mdns_speaker *sp)
{
	int out_pipe[2];
	char port_s[16];
	pid_t pid;
	FILE *f;
	char line[1024], creds[256] = "";
	int status = 0;

	if (pipe2(out_pipe, O_CLOEXEC) < 0)
		return -errno;

	snprintf(port_s, sizeof(port_s), "%u", (unsigned)sp->port);
	fprintf(stderr, "Initiating HomeKit PIN pairing with '%s' (%s:%u)...\n"
			"Enter the 4-digit PIN displayed on the device and press Enter:\n",
		sp->name, sp->address, (unsigned)sp->port);

	pid = fork();
	if (pid < 0) {
		int err = errno;
		close(out_pipe[0]);
		close(out_pipe[1]);
		return -err;
	}
	if (pid == 0) {
		const char *argv[16];
		int a = 0;

		dup2(out_pipe[1], STDOUT_FILENO);
		argv[a++] = cfg->cliairplay_bin;
		argv[a++] = "--pair-setup";
		argv[a++] = "--client-name";
		argv[a++] = cfg->sender_name;
		argv[a++] = "--port";
		argv[a++] = port_s;
		argv[a++] = "--dacp";
		argv[a++] = st->dacp_id;
		if (sp->local_address && *sp->local_address) {
			argv[a++] = "--if";
			argv[a++] = sp->local_address;
		}
		argv[a++] = sp->address;
		argv[a] = NULL;

		execvp(cfg->cliairplay_bin, (char *const *)argv);
		_exit(127);
	}
	close(out_pipe[1]);

	f = fdopen(out_pipe[0], "r");
	while (f && fgets(line, sizeof(line), f)) {
		const char *p = strstr(line, "CREDENTIALS:");
		fputs(line, stdout);
		fflush(stdout);
		if (p) {
			p += strlen("CREDENTIALS:");
			while (*p == ' ' || *p == '\t')
				p++;
			size_t j = 0;
			while (isxdigit((unsigned char)p[j]) && j + 1 < sizeof(creds)) {
				creds[j] = p[j];
				j++;
			}
			creds[j] = '\0';
		}
	}
	if (f)
		fclose(f);
	else
		close(out_pipe[0]);

	waitpid(pid, &status, 0);
	if (!*creds) {
		fprintf(stderr, "Pairing failed (no credentials returned).\n");
		return -EACCES;
	}

	state_set_auth(st, sp->id, sp->name, creds);
	fprintf(stderr, "Saved pairing credentials for '%s' (%s) in %s.\n",
		sp->name, sp->id, cfg->state_path);
	return 0;
}
