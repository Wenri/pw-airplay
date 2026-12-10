/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - paced multi-speaker PCM feed into cliairplay stdin pipes
 *
 * Mirrors the patched OwnTone live-pipe design:
 * 1. A continuous CLOCK_MONOTONIC pacer on the realtime PipeWire data loop
 *    never pauses while a session is alive, draining the sink ringbuffer at
 *    exact sample_rate frames/s and recording into a 2 MiB circular staging
 *    buffer (matching OwnTone's continuous input_buffer).
 * 2. While cliairplay children are still in ap2cl_connect() / PTP lock, paused,
 *    or executing ACTION=FLUSH, the child pipe gate stays closed so zero bytes
 *    can overflow stdin or race with FLUSH drains.
 * 3. At the exact commit instant (cold start, resume, or group re-align),
 *    engine_commit_live_trim() catches up the pacer, trims the staging buffer
 *    to exact pipe_start_buffer_ms (OwnTone's input_live_trim()), writes that
 *    lead identically across all stereo / (L,L) / (R,R) child pipes, opens the
 *    gate, and returns the commit CLOCK_REALTIME timestamp so connection and
 *    pause durations cancel out of end-to-end A/V latency.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <spa/utils/ringbuffer.h>

#include "util.h"
#include "engine.h"

#define RING_BYTES (1u << 19)				/* 512 KiB (~1.36 s at 48k/24) */
#define STAGE_BYTES (1u << 21)				/* 2 MiB (~5.46 s at 48k/24) */
#define PACER_INTERVAL_NS (5 * SPA_NSEC_PER_MSEC)
#define WRITE_CHUNK 4096				/* <= PIPE_BUF: atomic frame writes */
#define PIPE_SIZE (1024 * 1024)				/* 1 MiB (~2.73 s at 48k/24) */

struct engine {
	struct pw_loop *loop;
	struct spa_source *pacer;
	uint32_t sample_rate;
	uint32_t bit_depth;
	uint32_t frame_bytes;
	uint32_t target_level_frames;
	uint32_t max_level_frames;
	uint32_t pipe_start_buffer_bytes;

	/* Owned by the data thread once started */
	struct engine_stream_spec streams[ENGINE_MAX_STREAMS];
	int n_streams;
	void *owner;
	struct spa_ringbuffer ring;
	uint8_t *buf;
	uint8_t *stage_buf;
	uint32_t stage_head;
	uint32_t stage_fill;
	bool gate_open;
	uint64_t t0;
	uint64_t frames_out;
	bool primed;

	_Atomic uint64_t st_frames_out;
	_Atomic uint64_t st_silence;
	_Atomic uint64_t st_dropped;
	_Atomic uint32_t st_underruns;
	_Atomic uint32_t st_level;
	_Atomic bool broken;
	bool running;
};

struct start_msg {
	struct engine_stream_spec streams[ENGINE_MAX_STREAMS];
	int n_streams;
};

struct stop_msg {
	int fds[ENGINE_MAX_STREAMS];
	int n_fds;
};

static const uint8_t silence[WRITE_CHUNK];

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

static int64_t wall_unix_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint32_t engine_target_level_ms(const struct engine *e)
{
	uint32_t ring_ms = e ? (e->target_level_frames * 1000 / e->sample_rate) : 40;
	return ring_ms + PACER_INTERVAL_NS / SPA_NSEC_PER_MSEC / 2;
}

static void stage_seed_silence(struct engine *e)
{
	e->stage_head = 0;
	e->stage_fill = e->pipe_start_buffer_bytes;
	memset(e->stage_buf, 0, e->pipe_start_buffer_bytes);
}

static void stage_append_bytes(struct engine *e, const uint8_t *src, uint32_t bytes)
{
	uint32_t wr, first;

	if (bytes == 0)
		return;
	if (bytes >= STAGE_BYTES) {
		uint32_t skip = bytes - STAGE_BYTES;

		e->stage_head = 0;
		e->stage_fill = STAGE_BYTES;
		if (src)
			memcpy(e->stage_buf, src + skip, STAGE_BYTES);
		else
			memset(e->stage_buf, 0, STAGE_BYTES);
		return;
	}

	wr = (e->stage_head + e->stage_fill) & (STAGE_BYTES - 1);
	first = SPA_MIN(bytes, STAGE_BYTES - wr);
	if (src) {
		memcpy(e->stage_buf + wr, src, first);
		if (bytes > first)
			memcpy(e->stage_buf, src + first, bytes - first);
	} else {
		memset(e->stage_buf + wr, 0, first);
		if (bytes > first)
			memset(e->stage_buf, 0, bytes - first);
	}

	if (e->stage_fill + bytes <= STAGE_BYTES) {
		e->stage_fill += bytes;
	} else {
		uint32_t drop = (e->stage_fill + bytes) - STAGE_BYTES;

		e->stage_head = (e->stage_head + drop) & (STAGE_BYTES - 1);
		e->stage_fill = STAGE_BYTES;
	}
}

static bool fd_write(struct engine *e, int fd, const uint8_t *data, uint32_t bytes)
{
	while (bytes > 0) {
		uint32_t len = SPA_MIN(bytes, (uint32_t)WRITE_CHUNK);
		ssize_t res = write(fd, data, len);

		if (res < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				atomic_fetch_add(&e->st_dropped, bytes / e->frame_bytes);
				return true;
			}
			return false;
		}
		data += res;
		bytes -= res;
	}
	return true;
}

static void route_channels(uint8_t *dst, const uint8_t *src, uint32_t frames,
			   uint32_t frame_bytes, enum speaker_channel ch)
{
	if (frame_bytes == 8) {
		const int32_t *in = (const int32_t *)src;
		int32_t *out = (int32_t *)dst;
		int lane = (ch == SPEAKER_CHANNEL_RIGHT) ? 1 : 0;

		for (uint32_t i = 0; i < frames; i++) {
			int32_t s = in[i * 2 + lane];
			out[i * 2 + 0] = s;
			out[i * 2 + 1] = s;
		}
	} else {
		const int16_t *in = (const int16_t *)src;
		int16_t *out = (int16_t *)dst;
		int lane = (ch == SPEAKER_CHANNEL_RIGHT) ? 1 : 0;

		for (uint32_t i = 0; i < frames; i++) {
			int16_t s = in[i * 2 + lane];
			out[i * 2 + 0] = s;
			out[i * 2 + 1] = s;
		}
	}
}

static bool fanout_pcm(struct engine *e, const uint8_t *data, uint32_t frames)
{
	uint8_t scratch[WRITE_CHUNK];
	uint32_t chunk_frames = WRITE_CHUNK / e->frame_bytes;
	bool all_ok = true;

	for (int s = 0; s < e->n_streams; s++) {
		int fd = e->streams[s].fd;
		enum speaker_channel ch = e->streams[s].channel;

		if (fd < 0) {
			all_ok = false;
			continue;
		}
		if (ch == SPEAKER_CHANNEL_STEREO) {
			if (!fd_write(e, fd, data, frames * e->frame_bytes)) {
				e->streams[s].fd = -1;
				close(fd);
				all_ok = false;
			}
			continue;
		}

		uint32_t rem = frames;
		const uint8_t *p = data;
		while (rem > 0) {
			uint32_t n = SPA_MIN(rem, chunk_frames);
			route_channels(scratch, p, n, e->frame_bytes, ch);
			if (!fd_write(e, fd, scratch, n * e->frame_bytes)) {
				e->streams[s].fd = -1;
				close(fd);
				all_ok = false;
				break;
			}
			p += n * e->frame_bytes;
			rem -= n;
		}
	}
	return all_ok;
}

static bool write_silence_pipes(struct engine *e, uint32_t frames)
{
	uint32_t bytes = frames * e->frame_bytes;
	bool all_ok = true;

	for (int s = 0; s < e->n_streams; s++) {
		int fd = e->streams[s].fd;
		uint32_t rem = bytes;

		if (fd < 0) {
			all_ok = false;
			continue;
		}
		while (rem > 0) {
			uint32_t len = SPA_MIN(rem, (uint32_t)sizeof(silence));
			if (!fd_write(e, fd, silence, len)) {
				e->streams[s].fd = -1;
				close(fd);
				all_ok = false;
				break;
			}
			rem -= len;
		}
	}
	return all_ok;
}

static bool pace_silence(struct engine *e, uint32_t frames)
{
	bool ok = true;

	stage_append_bytes(e, NULL, frames * e->frame_bytes);
	if (e->gate_open && !write_silence_pipes(e, frames))
		ok = false;
	atomic_fetch_add(&e->st_silence, frames);
	return ok;
}

static bool pace_ring(struct engine *e, uint32_t index, uint32_t frames)
{
	uint32_t bytes = frames * e->frame_bytes;
	uint32_t offs = index & (RING_BYTES - 1);
	uint32_t first_bytes = SPA_MIN(bytes, RING_BYTES - offs);
	uint32_t first_frames = first_bytes / e->frame_bytes;
	bool ok = true;

	if (first_bytes > 0)
		stage_append_bytes(e, e->buf + offs, first_bytes);
	if (bytes > first_bytes)
		stage_append_bytes(e, e->buf, bytes - first_bytes);

	if (e->gate_open) {
		if (first_frames > 0 && !fanout_pcm(e, e->buf + offs, first_frames))
			ok = false;
		if (frames > first_frames && !fanout_pcm(e, e->buf, frames - first_frames))
			ok = false;
	}
	spa_ringbuffer_read_update(&e->ring, index + bytes);
	return ok;
}

static bool flush_stage_to_pipes(struct engine *e)
{
	uint32_t bytes = e->stage_fill;
	uint32_t head = e->stage_head;
	uint32_t first_bytes = SPA_MIN(bytes, STAGE_BYTES - head);
	uint32_t first_frames = first_bytes / e->frame_bytes;
	uint32_t total_frames = bytes / e->frame_bytes;
	bool ok = true;

	if (first_frames > 0 && !fanout_pcm(e, e->stage_buf + head, first_frames))
		ok = false;
	if (total_frames > first_frames &&
	    !fanout_pcm(e, e->stage_buf, total_frames - first_frames))
		ok = false;
	return ok;
}

static void on_pacer(void *data, uint64_t expirations)
{
	struct engine *e = data;
	uint64_t now, target;
	uint32_t need, index, avail, take;
	int32_t filled;
	bool ok = true;

	if (e->n_streams <= 0)
		return;

	now = now_ns();
	target = (now - e->t0) * e->sample_rate / SPA_NSEC_PER_SEC;
	if (target <= e->frames_out)
		return;

	if (target - e->frames_out > e->sample_rate) {
		e->t0 = now;
		e->frames_out = 0;
		return;
	}
	need = (uint32_t)(target - e->frames_out);

	filled = spa_ringbuffer_get_read_index(&e->ring, &index);
	avail = filled > 0 ? (uint32_t)filled / e->frame_bytes : 0;

	if (!e->primed && avail >= e->target_level_frames)
		e->primed = true;

	if (e->primed) {
		if (avail > e->max_level_frames + need) {
			uint32_t skip = avail - e->target_level_frames - need;
			index += skip * e->frame_bytes;
			spa_ringbuffer_read_update(&e->ring, index);
			avail -= skip;
			atomic_fetch_add(&e->st_dropped, skip);
		}
		take = SPA_MIN(avail, need);
		ok = pace_ring(e, index, take);
		if (take < need) {
			e->primed = false;
			atomic_fetch_add(&e->st_underruns, 1);
			if (!pace_silence(e, need - take))
				ok = false;
		}
		avail -= take;
	} else {
		ok = pace_silence(e, need);
	}

	e->frames_out += need;
	atomic_fetch_add(&e->st_frames_out, need);
	atomic_store(&e->st_level, avail);

	if (!ok && !atomic_exchange(&e->broken, true))
		pw_log_warn("cliairplay stream pipe closed");
}

struct engine *engine_new(struct pw_loop *data_loop, uint32_t sample_rate,
			  uint32_t bit_depth, uint32_t pipe_start_buffer_ms)
{
	struct engine *e = xcalloc(1, sizeof(*e));
	uint32_t start_frames;

	e->loop = data_loop;
	e->sample_rate = sample_rate;
	e->bit_depth = bit_depth;
	e->frame_bytes = (bit_depth > 16 ? 4u : 2u) * ENGINE_CHANNELS;
	e->target_level_frames = sample_rate * 40 / 1000;
	e->max_level_frames = sample_rate * 120 / 1000;
	start_frames = sample_rate * SPA_CLAMP(pipe_start_buffer_ms, 20u, 1000u) / 1000;
	if (start_frames < 1)
		start_frames = 1;
	if (start_frames * e->frame_bytes > STAGE_BYTES / 2)
		start_frames = (STAGE_BYTES / 2) / e->frame_bytes;
	e->pipe_start_buffer_bytes = start_frames * e->frame_bytes;

	e->buf = xcalloc(1, RING_BYTES);
	e->stage_buf = xcalloc(1, STAGE_BYTES);
	spa_ringbuffer_init(&e->ring);
	e->pacer = pw_loop_add_timer(e->loop, on_pacer, e);
	return e;
}

void engine_free(struct engine *e)
{
	if (!e)
		return;
	engine_stop(e);
	pw_loop_destroy_source(e->loop, e->pacer);
	free(e->stage_buf);
	free(e->buf);
	free(e);
}

static int do_start(struct spa_loop *loop, bool async, uint32_t seq,
		    const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;
	const struct start_msg *msg = data;
	struct timespec value, interval;

	for (int i = 0; i < e->n_streams; i++)
		if (e->streams[i].fd >= 0)
			close(e->streams[i].fd);

	e->n_streams = msg->n_streams;
	for (int i = 0; i < msg->n_streams; i++)
		e->streams[i] = msg->streams[i];

	e->t0 = now_ns();
	e->frames_out = 0;
	e->primed = false;
	e->gate_open = false;
	spa_ringbuffer_init(&e->ring);
	stage_seed_silence(e);
	atomic_store(&e->broken, false);

	value.tv_sec = 0;
	value.tv_nsec = PACER_INTERVAL_NS;
	interval = value;
	pw_loop_update_timer(e->loop, e->pacer, &value, &interval, false);
	return 0;
}

int engine_start(struct engine *e, const struct engine_stream_spec *streams, int n_streams)
{
	struct start_msg msg = { 0 };

	if (n_streams <= 0 || n_streams > ENGINE_MAX_STREAMS)
		return -EINVAL;
	if (e->running)
		engine_stop(e);

	msg.n_streams = n_streams;
	for (int i = 0; i < n_streams; i++) {
		fcntl(streams[i].fd, F_SETPIPE_SZ, PIPE_SIZE);
		msg.streams[i] = streams[i];
	}

	pw_loop_invoke(e->loop, do_start, 0, &msg, sizeof(msg), true, e);
	e->running = true;
	return 0;
}

static int do_stop(struct spa_loop *loop, bool async, uint32_t seq,
		   const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;
	struct stop_msg *out = *(struct stop_msg *const *)data;

	pw_loop_update_timer(e->loop, e->pacer, NULL, NULL, false);
	out->n_fds = e->n_streams;
	for (int i = 0; i < e->n_streams; i++) {
		out->fds[i] = e->streams[i].fd;
		e->streams[i].fd = -1;
	}
	e->n_streams = 0;
	e->owner = NULL;
	e->gate_open = false;
	e->stage_head = 0;
	e->stage_fill = 0;
	return 0;
}

void engine_stop(struct engine *e)
{
	struct stop_msg out = { 0 }, *outp = &out;

	if (!e->running)
		return;

	pw_loop_invoke(e->loop, do_stop, 0, &outp, sizeof(outp), true, e);
	for (int i = 0; i < out.n_fds; i++)
		if (out.fds[i] >= 0)
			close(out.fds[i]);
	e->running = false;
}

bool engine_running(struct engine *e)
{
	return e->running;
}

static int do_close_gate(struct spa_loop *loop, bool async, uint32_t seq,
			 const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;

	e->gate_open = false;
	return 0;
}

void engine_close_gate(struct engine *e)
{
	if (!e->running)
		return;
	pw_loop_invoke(e->loop, do_close_gate, 0, NULL, 0, true, e);
}

static int do_commit_live_trim(struct spa_loop *loop, bool async, uint32_t seq,
			       const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;
	int64_t *out_ms = *(int64_t *const *)data;

	/* Catch the pacer up to this exact microsecond before trimming so there
	 * is zero 0..5 ms pacer-interval phase jitter at the commit boundary. */
	e->gate_open = false;
	on_pacer(e, 1);

	/* OwnTone input_live_trim(): discard startup/pause backlog beyond
	 * pipe_start_buffer_bytes so end-to-end latency stays constant. */
	if (e->stage_fill > e->pipe_start_buffer_bytes) {
		uint32_t trim = e->stage_fill - e->pipe_start_buffer_bytes;

		e->stage_head = (e->stage_head + trim) & (STAGE_BYTES - 1);
		e->stage_fill = e->pipe_start_buffer_bytes;
	}

	*out_ms = wall_unix_ms();

	if (e->n_streams > 0) {
		if (!flush_stage_to_pipes(e) && !atomic_exchange(&e->broken, true))
			pw_log_warn("cliairplay stream pipe closed");
		e->gate_open = true;
	}
	return 0;
}

int64_t engine_commit_live_trim(struct engine *e)
{
	int64_t commit_ms = 0, *outp = &commit_ms;

	if (!e->running)
		return wall_unix_ms();
	pw_loop_invoke(e->loop, do_commit_live_trim, 0, &outp, sizeof(outp), true, e);
	return commit_ms;
}

static int do_set_owner(struct spa_loop *loop, bool async, uint32_t seq,
			const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;

	e->owner = *(void *const *)data;
	return 0;
}

void engine_set_owner(struct engine *e, void *owner)
{
	pw_loop_invoke(e->loop, do_set_owner, 0, &owner, sizeof(owner), true, e);
}

void engine_get_stats(struct engine *e, struct engine_stats *stats)
{
	stats->frames_out = atomic_load(&e->st_frames_out);
	stats->frames_silence = atomic_load(&e->st_silence);
	stats->frames_dropped = atomic_load(&e->st_dropped);
	stats->underruns = atomic_load(&e->st_underruns);
	stats->level_frames = atomic_load(&e->st_level);
	stats->running = e->running;
	stats->broken = atomic_load(&e->broken);
}

void engine_push(struct engine *e, void *owner, const void *data, uint32_t bytes)
{
	uint32_t index;
	int32_t filled;

	if (owner != e->owner || e->n_streams <= 0)
		return;

	bytes -= bytes % e->frame_bytes;
	filled = spa_ringbuffer_get_write_index(&e->ring, &index);
	if (filled < 0 || (uint32_t)filled + bytes > RING_BYTES) {
		atomic_fetch_add(&e->st_dropped, bytes / e->frame_bytes);
		return;
	}
	spa_ringbuffer_write_data(&e->ring, e->buf, RING_BYTES,
				  index & (RING_BYTES - 1), data, bytes);
	spa_ringbuffer_write_update(&e->ring, index + bytes);
}
