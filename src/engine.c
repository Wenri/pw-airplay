/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - paced multi-speaker PCM feed into cliairplay stdin pipes
 *
 * Feeds one or more cliairplay child processes at a strict CLOCK_MONOTONIC
 * rate from the realtime PipeWire data loop, optionally splitting stereo pairs
 * into discrete (L, L) and (R, R) streams with zero heap allocation on the RT
 * thread.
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
#define PACER_INTERVAL_NS (5 * SPA_NSEC_PER_MSEC)
#define WRITE_CHUNK 4096				/* <= PIPE_BUF: atomic frame writes */
#define PIPE_SIZE (64 * 1024)

struct engine {
	struct pw_loop *loop;
	struct spa_source *pacer;
	uint32_t sample_rate;
	uint32_t bit_depth;
	uint32_t frame_bytes;
	uint32_t target_level_frames;
	uint32_t max_level_frames;

	/* Owned by the data thread once started */
	struct engine_stream_spec streams[ENGINE_MAX_STREAMS];
	int n_streams;
	void *owner;
	struct spa_ringbuffer ring;
	uint8_t *buf;
	uint64_t t0;
	uint64_t frames_out;
	bool primed;
	bool paused;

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

uint32_t engine_target_level_ms(const struct engine *e)
{
	uint32_t ring_ms = e ? (e->target_level_frames * 1000 / e->sample_rate) : 40;
	return ring_ms + PACER_INTERVAL_NS / SPA_NSEC_PER_MSEC / 2;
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

static bool write_silence(struct engine *e, uint32_t frames)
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
	atomic_fetch_add(&e->st_silence, frames);
	return all_ok;
}

static bool write_ring(struct engine *e, uint32_t index, uint32_t frames)
{
	uint32_t bytes = frames * e->frame_bytes;
	uint32_t offs = index & (RING_BYTES - 1);
	uint32_t first_bytes = SPA_MIN(bytes, RING_BYTES - offs);
	uint32_t first_frames = first_bytes / e->frame_bytes;
	bool ok = true;

	if (first_frames > 0 && !fanout_pcm(e, e->buf + offs, first_frames))
		ok = false;
	if (frames > first_frames && !fanout_pcm(e, e->buf, frames - first_frames))
		ok = false;
	spa_ringbuffer_read_update(&e->ring, index + bytes);
	return ok;
}

static void on_pacer(void *data, uint64_t expirations)
{
	struct engine *e = data;
	uint64_t now, target;
	uint32_t need, index, avail, take;
	int32_t filled;
	bool ok = true;

	if (e->n_streams <= 0 || e->paused)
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
		ok = write_ring(e, index, take);
		if (ok && take < need) {
			e->primed = false;
			atomic_fetch_add(&e->st_underruns, 1);
			ok = write_silence(e, need - take);
		}
		avail -= take;
	} else {
		ok = write_silence(e, need);
	}

	e->frames_out += need;
	atomic_fetch_add(&e->st_frames_out, need);
	atomic_store(&e->st_level, avail);

	if (!ok) {
		pw_log_warn("cliairplay stream pipe closed");
		atomic_store(&e->broken, true);
	}
}

struct engine *engine_new(struct pw_loop *data_loop, uint32_t sample_rate, uint32_t bit_depth)
{
	struct engine *e = xcalloc(1, sizeof(*e));

	e->loop = data_loop;
	e->sample_rate = sample_rate;
	e->bit_depth = bit_depth;
	e->frame_bytes = (bit_depth > 16 ? 4u : 2u) * ENGINE_CHANNELS;
	e->target_level_frames = sample_rate * 40 / 1000;
	e->max_level_frames = sample_rate * 120 / 1000;
	e->buf = xcalloc(1, RING_BYTES);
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
	e->paused = false;
	spa_ringbuffer_init(&e->ring);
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
	e->paused = false;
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

static int do_set_paused(struct spa_loop *loop, bool async, uint32_t seq,
			 const void *data, size_t size, void *user_data)
{
	struct engine *e = user_data;
	bool paused = *(const bool *)data;

	e->paused = paused;
	e->t0 = now_ns();
	e->frames_out = 0;
	e->primed = false;
	spa_ringbuffer_init(&e->ring);
	return 0;
}

void engine_set_paused(struct engine *e, bool paused)
{
	if (!e->running)
		return;
	pw_loop_invoke(e->loop, do_set_paused, 0, &paused, sizeof(paused), true, e);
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

	if (owner != e->owner || e->n_streams <= 0 || e->paused)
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
