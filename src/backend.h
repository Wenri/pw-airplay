/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - cliairplay multi-speaker session backend and DACP listener */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <pipewire/pipewire.h>

#include "config.h"
#include "engine.h"
#include "mdns.h"
#include "state.h"

struct backend;

struct backend_target {
	const struct mdns_speaker *speaker;
	enum speaker_channel channel;
	int volume;		/* 0-100 */
	const char *auth;	/* 192-hex credentials, or NULL */
	const char *password;	/* device password, or NULL */
};

struct backend_metadata {
	const char *title;
	const char *artist;
	const char *album;
	const char *artwork_path;	/* local file path, or NULL */
	int duration_s;
	int progress_s;
	bool progress_only;
};

struct backend_events {
	/* Speaker touch surface / Siri Remote / DACP transport command */
	void (*remote_command)(void *data, const char *cmd);
	/* Speaker reported a hardware volume change over DACP */
	void (*device_volume)(void *data, const char *speaker_id, int pct);
};

struct backend *backend_new(struct pw_loop *loop, const struct config *cfg,
			    struct engine *engine, const char *dacp_id,
			    const struct backend_events *events, void *data);
void backend_free(struct backend *b);

/* Spawns one cliairplay --ptp-shared child per target, starts the engine feed,
 * and schedules a synchronized START_UNIX_MS group start once connected. */
int backend_start(struct backend *b, const struct backend_target *targets, int n_targets);
void backend_stop(struct backend *b);

/* Periodic tick called from supervisor: triggers start once PTP clocks settle
 * and reaps children. */
void backend_tick(struct backend *b, uint64_t now_ns);

bool backend_is_active(const struct backend *b);
bool backend_is_confirmed(const struct backend *b);
bool backend_has_failed(const struct backend *b);

int backend_set_volume(struct backend *b, const char *speaker_id, int pct);
int backend_pause(struct backend *b);
int backend_resume(struct backend *b);
void backend_send_metadata(struct backend *b, const struct backend_metadata *md);

/* Interactive CLI helper: runs cliairplay --pair-setup and saves CREDENTIALS */
int backend_pair_interactive(const struct config *cfg, struct state_store *st,
			     const struct mdns_speaker *sp);
