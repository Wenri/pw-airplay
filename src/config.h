/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - AirPlay 2 sender integrated with PipeWire */
#pragma once

#include <stdbool.h>

enum speaker_channel {
	SPEAKER_CHANNEL_STEREO = 0,
	SPEAKER_CHANNEL_LEFT = 1,
	SPEAKER_CHANNEL_RIGHT = 2,
};

struct group_cfg {
	char *name;
	char **members;
	int n_members;
	struct group_cfg *next;
};

struct config {
	/* Seconds without audio before the speakers are released */
	int idle_timeout_s;
	/* Same, while the application says it is paused */
	int pause_timeout_s;
	/* Show what's playing on the speakers, take commands from them */
	bool now_playing;
	/* AirPlay receiver buffer lead (START_UNIX_MS lead, 600..3000 ms) */
	int start_buffer_ms;
	/* Audio retained by engine live-trim at commit/resume (20..1000 ms) */
	int pipe_start_buffer_ms;
	/* Added to the reported latency, to calibrate A/V sync by ear */
	int latency_offset_ms;
	/* Local TCP port for DACP speaker volume callbacks (0 disables) */
	int dacp_port;
	/* Stream PCM/ALAC sample rate (48000 or 44100) and bit depth (24 or 16) */
	int sample_rate;
	int bit_depth;
	/* Split stereo pairs (tsid) into discrete (L, L) and (R, R) streams */
	bool stereo_pair_split;
	char **left_speakers;
	int n_left_speakers;
	char **right_speakers;
	int n_right_speakers;
	/* How this computer shows up on the speakers and the iPhone */
	char *sender_name;
	/* Backend log level: "log" (default), "info" or "debug" */
	char *engine_log_level;
	char *cliairplay_bin;
	bool all_speakers_sink;
	char *all_speakers_name;
	char **hidden;
	int n_hidden;
	struct group_cfg *groups;

	char *config_path;
	char *data_dir;
	char *runtime_dir;
	char *state_path;
};

int config_load(struct config *cfg, const char *path);
void config_free(struct config *cfg);
bool config_is_hidden(const struct config *cfg, const char *name);
int config_debug_level(const struct config *cfg);

/* Explicit left/right override from left_speakers / right_speakers, or
 * SPEAKER_CHANNEL_STEREO if not explicitly listed. */
enum speaker_channel config_explicit_channel(const struct config *cfg,
					     const char *name, const char *id);
/* Auto-detect left/right from two stereo-pair member names (e.g. PodLeft /
 * PodRight). Returns true and fills ch0/ch1 only when one is unambiguously
 * Left and the other is unambiguously Right. */
bool config_detect_pair_channels(const struct config *cfg,
				 const char *name0, const char *id0,
				 const char *name1, const char *id1,
				 enum speaker_channel *ch0,
				 enum speaker_channel *ch1);
