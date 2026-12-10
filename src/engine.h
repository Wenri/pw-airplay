/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - paced multi-speaker PCM feed into cliairplay stdin pipes */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pipewire/pipewire.h>

#include "config.h"

#define ENGINE_CHANNELS 2
#define ENGINE_MAX_STREAMS 16

struct engine;

struct engine_stream_spec {
	int fd;				/* ownership transferred to engine on start */
	enum speaker_channel channel;	/* STEREO, LEFT=(L,L), RIGHT=(R,R) */
};

struct engine_stats {
	uint64_t frames_out;
	uint64_t frames_silence;
	uint64_t frames_dropped;
	uint32_t underruns;
	uint32_t level_frames;
	bool running;
	bool broken;
};

struct engine *engine_new(struct pw_loop *data_loop, uint32_t sample_rate,
			  uint32_t bit_depth, uint32_t pipe_start_buffer_ms);
void engine_free(struct engine *e);

/* Main thread. Takes ownership of streams[i].fd and begins constant-rate pacing
 * into the live-trim staging buffer (pipe gate initially closed). */
int engine_start(struct engine *e, const struct engine_stream_spec *streams, int n_streams);
void engine_stop(struct engine *e);
bool engine_running(struct engine *e);

/* Main thread. Closes the child pipe gate while keeping the CLOCK_MONOTONIC
 * pacer running continuously into the staging buffer (OwnTone input_buffer
 * model across speaker startup, pause, and flush). */
void engine_close_gate(struct engine *e);

/* Main thread. Atomically catches up the pacer on the RT data thread, trims
 * the staging buffer down to pipe_start_buffer_ms (OwnTone input_live_trim),
 * flushes that trimmed window into all stream pipes, opens the pipe gate, and
 * returns the CLOCK_REALTIME unix ms sampled at the exact commit instant. */
int64_t engine_commit_live_trim(struct engine *e);

/* Main thread. Only audio pushed by the owner reaches the speakers. */
void engine_set_owner(struct engine *e, void *owner);
void engine_get_stats(struct engine *e, struct engine_stats *stats);

uint32_t engine_target_level_ms(const struct engine *e);

/* Data thread. S16_LE (16-bit) or S32_LE (24-bit) stereo PCM. */
void engine_push(struct engine *e, void *owner, const void *data, uint32_t bytes);
