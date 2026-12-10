/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - AirPlay 2 sender integrated with PipeWire
 *
 * Creates a PipeWire sink for every AirPlay 2 speaker (a HomePod stereo pair
 * counts as one), for every configured group, and for all speakers together.
 * Picking one of them as output in the desktop's sound settings is all it
 * takes: the speakers are connected when audio starts and released after
 * idle_timeout seconds of silence. The AirPlay 2 protocol itself (HomeKit
 * transient/PIN pairing, ChaCha20-Poly1305 encryption, 48 kHz / 24-bit ALAC,
 * shared PTPv2 timing, multi-room sync, and MediaRemote) is handled by
 * cliairplay subprocesses paced from PipeWire's realtime data loop.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <pipewire/pipewire.h>
#include <spa/utils/result.h>

#include "util.h"
#include "backend.h"
#include "config.h"
#include "engine.h"
#include "mdns.h"
#include "nowplaying.h"
#include "sink.h"
#include "state.h"

#define POLL_INTERVAL_MS 1500
#define SUPERVISE_INTERVAL_MS 100
/* A sink whose speakers disappeared is kept this long, mDNS is flaky */
#define MISSING_GRACE_NS (60 * SPA_NSEC_PER_SEC)
/* Wait briefly for both halves of a stereo pair to resolve before creating sink */
#define PAIR_WAIT_NS (1500 * SPA_NSEC_PER_MSEC)
/* Audio newer than this counts as "playing now" */
#define RECENT_AUDIO_NS (500 * SPA_NSEC_PER_MSEC)
/* How long cliairplay may take to confirm playback before we retry */
#define START_TIMEOUT_NS (10 * SPA_NSEC_PER_SEC)
/* Speakers dropping out after this much active playback count as a takeover */
#define TAKEOVER_MIN_NS (15 * SPA_NSEC_PER_SEC)
#define RETRY_DELAY_NS (5 * SPA_NSEC_PER_SEC)

struct seen_output {
	char *id;
	uint64_t since;
	struct seen_output *next;
};

struct dsink {
	struct sink *sink;
	bool single;		/* one speaker or stereo pair: volume mirrored */
	uint64_t missing_since;
	struct dsink *next;
};

struct daemon {
	struct config cfg;
	struct state_store *state;
	struct pw_main_loop *main_loop;
	struct pw_loop *loop;
	struct pw_context *context;
	struct pw_core *core;
	struct spa_hook core_listener;
	struct pw_loop *data_loop;

	struct engine *engine;
	struct backend *backend;
	struct mdns *mdns;
	struct nowplaying *np;

	struct spa_source *poll_timer;
	struct spa_source *supervise_timer;

	struct dsink *sinks;
	struct mdns_speaker *speakers;
	int n_speakers;
	struct seen_output *seen;

	/* The sink currently playing on the speakers */
	struct sink *owner;
	uint64_t owner_started;
	uint64_t active_since;
	bool was_paused;
	bool owner_confirmed;
	uint64_t confirmed_since;
	uint64_t retry_after;
	bool evicted;
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

static uint32_t total_latency_ms(const struct daemon *d)
{
	/* Matches OwnTone's live-pipe latency accounting: cliairplay renders
	 * start_buffer_ms after commit, engine_commit_live_trim() retains
	 * pipe_start_buffer_ms in its staging buffer at commit, and the RT
	 * ring holds engine_target_level_ms(). */
	int ms = d->cfg.start_buffer_ms + d->cfg.pipe_start_buffer_ms +
		 (int)engine_target_level_ms(d->engine) + d->cfg.latency_offset_ms;
	return ms > 0 ? (uint32_t)ms : 0;
}

static uint64_t output_first_seen(struct daemon *d, const char *id)
{
	struct seen_output *s;

	for (s = d->seen; s; s = s->next)
		if (strcmp(s->id, id) == 0)
			return s->since;
	s = xcalloc(1, sizeof(*s));
	s->id = xstrdup(id);
	s->since = now_ns();
	s->next = d->seen;
	d->seen = s;
	return s->since;
}

static const struct mdns_speaker *find_speaker(const struct daemon *d, const char *id)
{
	for (int i = 0; i < d->n_speakers; i++)
		if (strcasecmp(d->speakers[i].id, id) == 0)
			return &d->speakers[i];
	return NULL;
}

static struct dsink *find_sink(struct daemon *d, const char *key)
{
	for (struct dsink *ds = d->sinks; ds; ds = ds->next)
		if (strcmp(sink_key(ds->sink), key) == 0)
			return ds;
	return NULL;
}

static const char *channel_tag(enum speaker_channel ch)
{
	switch (ch) {
	case SPEAKER_CHANNEL_LEFT:
		return " [L]";
	case SPEAKER_CHANNEL_RIGHT:
		return " [R]";
	default:
		return "";
	}
}

/* ------------------------------ Speakers --------------------------------- */

static void on_sink_volume(void *data, struct sink *sink, int pct)
{
	struct daemon *d = data;
	char **ids;
	int n;

	ids = sink_outputs(sink, &n);
	for (int i = 0; i < n; i++) {
		const struct mdns_speaker *sp = find_speaker(d, ids[i]);

		state_set_volume(d->state, ids[i], sp ? sp->name : NULL, pct);
		backend_set_volume(d->backend, ids[i], pct);
	}
	pw_log_info("'%s': volume %d%%", sink_description(sink), pct);
}

static const struct sink_events sink_events = {
	.volume_changed = on_sink_volume,
};

static void on_remote_command(void *data, const char *cmd)
{
	struct daemon *d = data;

	if (d->np)
		nowplaying_remote_command(d->np, cmd);
}

static void on_device_volume(void *data, const char *speaker_id, int pct)
{
	struct daemon *d = data;
	const struct mdns_speaker *sp = find_speaker(d, speaker_id);

	state_set_volume(d->state, speaker_id, sp ? sp->name : NULL, pct);
	for (struct dsink *ds = d->sinks; ds; ds = ds->next) {
		int n = 0;
		char **ids;
		bool match = false;

		if (!ds->single)
			continue;
		ids = sink_outputs(ds->sink, &n);
		for (int i = 0; i < n; i++)
			if (strcasecmp(ids[i], speaker_id) == 0)
				match = true;
		if (!match)
			continue;
		for (int i = 0; i < n; i++) {
			const struct mdns_speaker *m = find_speaker(d, ids[i]);
			state_set_volume(d->state, ids[i], m ? m->name : NULL, pct);
		}
		sink_set_device_volume(ds->sink, pct);
	}
}

static const struct backend_events backend_events = {
	.remote_command = on_remote_command,
	.device_volume = on_device_volume,
};

static void release_speakers(struct daemon *d, const char *why)
{
	if (!d->owner && !backend_is_active(d->backend) && !engine_running(d->engine))
		return;

	pw_log_info("releasing speakers (%s)", why);
	engine_set_owner(d->engine, NULL);
	backend_stop(d->backend);
	d->owner = NULL;
	if (d->np)
		nowplaying_set_owner(d->np, NULL);
	d->was_paused = false;
	d->owner_confirmed = false;
	d->confirmed_since = 0;
}

static void assign_channels(const struct daemon *d, struct backend_target *targets, int n_targets)
{
	for (int i = 0; i < n_targets; i++)
		targets[i].channel = SPEAKER_CHANNEL_STEREO;

	if (!d->cfg.stereo_pair_split)
		return;

	for (int i = 0; i < n_targets; i++) {
		const struct mdns_speaker *si = targets[i].speaker;

		if (targets[i].channel != SPEAKER_CHANNEL_STEREO)
			continue;
		if (si->pair_id) {
			int partner = -1;

			for (int j = i + 1; j < n_targets; j++) {
				const struct mdns_speaker *sj = targets[j].speaker;

				if (sj->pair_id && strcmp(si->pair_id, sj->pair_id) == 0) {
					partner = j;
					break;
				}
			}
			if (partner >= 0) {
				enum speaker_channel ci, cj;

				if (config_detect_pair_channels(&d->cfg,
								si->name, si->id,
								targets[partner].speaker->name,
								targets[partner].speaker->id,
								&ci, &cj)) {
					targets[i].channel = ci;
					targets[partner].channel = cj;
				}
				continue;
			}
		}
		targets[i].channel = config_explicit_channel(&d->cfg, si->name, si->id);
	}
}

static int claim_speakers(struct daemon *d, struct sink *sink)
{
	struct backend_target targets[ENGINE_MAX_STREAMS];
	int n_ids, n_targets = 0, vol, res;
	char **ids;

	ids = sink_outputs(sink, &n_ids);
	vol = sink_volume_pct(sink);

	for (int i = 0; i < n_ids && n_targets < ENGINE_MAX_STREAMS; i++) {
		const struct mdns_speaker *sp = find_speaker(d, ids[i]);
		const struct state_device *sd;

		if (!sp)
			continue;
		sd = state_get(d->state, sp->id);
		memset(&targets[n_targets], 0, sizeof(targets[n_targets]));
		targets[n_targets].speaker = sp;
		targets[n_targets].volume = vol;
		targets[n_targets].auth = sd ? sd->auth : NULL;
		targets[n_targets].password = sd ? sd->password : NULL;
		n_targets++;
	}
	if (n_targets == 0)
		return -ENODEV;

	assign_channels(d, targets, n_targets);

	/* Stop any prior session before binding engine owner so engine_stop()
	 * does not clear the newly assigned sink owner on direct sink switch. */
	backend_stop(d->backend);
	engine_set_owner(d->engine, sink);
	if (d->np)
		nowplaying_set_owner(d->np, sink);

	if ((res = backend_start(d->backend, targets, n_targets)) < 0) {
		pw_log_warn("could not start cliairplay for '%s': %s",
			    sink_description(sink), spa_strerror(res));
		engine_set_owner(d->engine, NULL);
		if (d->np)
			nowplaying_set_owner(d->np, NULL);
		return res;
	}

	{
		char via[384] = "";

		for (int i = 0; i < n_targets; i++) {
			size_t cur = strlen(via);
			snprintf(via + cur, sizeof(via) - cur, "%s%s%s",
				 i ? ", " : "",
				 targets[i].speaker->name,
				 channel_tag(targets[i].channel));
		}
		pw_log_info("playing '%s' on AirPlay via %s (%d Hz / %d-bit, latency %u ms)",
			    sink_description(sink), via,
			    d->cfg.sample_rate, d->cfg.bit_depth, total_latency_ms(d));
	}

	d->owner = sink;
	d->owner_started = now_ns();
	d->active_since = d->owner_started;
	d->was_paused = false;
	d->owner_confirmed = false;
	d->confirmed_since = 0;
	return 0;
}

/* ------------------------------- Targets --------------------------------- */

struct target {
	char key[160];
	char description[256];
	char **ids;
	int n_ids;
	bool single;
};

static void target_add_id(struct target *t, const char *id)
{
	t->ids = xrealloc(t->ids, sizeof(char *) * (t->n_ids + 1));
	t->ids[t->n_ids++] = (char *)id;
}

#define UNIT_MAX_MEMBERS 8
struct unit {
	char key[160];
	char description[256];
	const char *ids[UNIT_MAX_MEMBERS];
	int n_ids;
	bool is_pair;
	bool computer;
};

static int build_units(struct daemon *d, struct unit **units, int *speaker_unit)
{
	struct unit *raw = xcalloc(d->n_speakers ? d->n_speakers : 1, sizeof(*raw));
	struct unit *u = xcalloc(d->n_speakers ? d->n_speakers : 1, sizeof(*u));
	int *raw_to_final = xcalloc(d->n_speakers ? d->n_speakers : 1, sizeof(int));
	int n_raw = 0, n = 0;
	uint64_t now = now_ns();

	for (int i = 0; i < d->n_speakers; i++) {
		const struct mdns_speaker *sp = &d->speakers[i];
		/* Only use gpn (group) as sink name for tsid stereo pairs; Apple TV
		 * Home Theater advertises gpn without tsid and must keep its own name. */
		const char *description = (sp->pair_id && sp->group) ? sp->group : sp->name;
		char key[160];
		int j;

		speaker_unit[i] = -1;
		if (config_is_hidden(&d->cfg, sp->name) || config_is_hidden(&d->cfg, description))
			continue;

		if (sp->pair_id)
			snprintf(key, sizeof(key), "pair-%s", sp->pair_id);
		else
			snprintf(key, sizeof(key), "%s", sp->id);

		for (j = 0; j < n_raw; j++)
			if (strcmp(raw[j].key, key) == 0)
				break;
		if (j == n_raw) {
			snprintf(raw[j].key, sizeof(raw[j].key), "%s", key);
			snprintf(raw[j].description, sizeof(raw[j].description), "%s", description);
			raw[j].is_pair = sp->pair_id != NULL;
			raw[j].computer = sp->computer;
			n_raw++;
		} else if (sp->leader && !(sp->pair_id && sp->group)) {
			snprintf(raw[j].description, sizeof(raw[j].description), "%s", description);
		}
		if (raw[j].n_ids < UNIT_MAX_MEMBERS) {
			if (sp->leader) {
				memmove(&raw[j].ids[1], &raw[j].ids[0], sizeof(char *) * raw[j].n_ids);
				raw[j].ids[0] = sp->id;
			} else {
				raw[j].ids[raw[j].n_ids] = sp->id;
			}
			raw[j].n_ids++;
		}
		speaker_unit[i] = j;
	}

	for (int j = 0; j < n_raw; j++) {
		uint64_t since = output_first_seen(d, raw[j].key);

		if (raw[j].is_pair && raw[j].n_ids < 2 && elapsed_ns(now, since) < PAIR_WAIT_NS) {
			raw_to_final[j] = -1;
			continue;
		}
		raw_to_final[j] = n;
		u[n++] = raw[j];
	}
	for (int i = 0; i < d->n_speakers; i++)
		if (speaker_unit[i] >= 0)
			speaker_unit[i] = raw_to_final[speaker_unit[i]];

	free(raw);
	free(raw_to_final);
	*units = u;
	return n;
}

static int build_targets(struct daemon *d, struct target **targets)
{
	int *speaker_unit = xcalloc(d->n_speakers ? d->n_speakers : 1, sizeof(int));
	struct target *t;
	struct unit *u;
	int n_units, n_groups = 0, n = 0, n_all = 0;

	n_units = build_units(d, &u, speaker_unit);
	for (struct group_cfg *g = d->cfg.groups; g; g = g->next)
		n_groups++;
	t = xcalloc(n_units + n_groups + 1, sizeof(*t));

	for (int i = 0; i < n_units; i++) {
		snprintf(t[n].key, sizeof(t[n].key), "%s", u[i].key);
		snprintf(t[n].description, sizeof(t[n].description), "%s", u[i].description);
		t[n].single = true;
		for (int k = 0; k < u[i].n_ids; k++)
			target_add_id(&t[n], u[i].ids[k]);
		n++;
		if (!u[i].computer)
			n_all++;
	}

	for (struct group_cfg *g = d->cfg.groups; g; g = g->next) {
		struct target grp = { 0 };
		bool *used = xcalloc(n_units ? n_units : 1, sizeof(bool));

		for (int m = 0; m < g->n_members; m++) {
			int found = -1;

			for (int i = 0; i < n_units && found < 0; i++)
				if (strcasecmp(g->members[m], u[i].description) == 0)
					found = i;
			for (int i = 0; i < d->n_speakers && found < 0; i++)
				if (speaker_unit[i] >= 0 && strcasecmp(g->members[m], d->speakers[i].name) == 0)
					found = speaker_unit[i];
			if (found >= 0 && !used[found]) {
				used[found] = true;
				for (int k = 0; k < u[found].n_ids; k++)
					target_add_id(&grp, u[found].ids[k]);
			}
		}
		free(used);
		if (grp.n_ids == 0)
			continue;
		snprintf(grp.key, sizeof(grp.key), "group-%s", g->name);
		snprintf(grp.description, sizeof(grp.description), "%s", g->name);
		t[n++] = grp;
	}

	if (d->cfg.all_speakers_sink && n_all >= 2) {
		struct target *all = &t[n++];

		snprintf(all->key, sizeof(all->key), "all");
		snprintf(all->description, sizeof(all->description), "%s", d->cfg.all_speakers_name);
		for (int i = 0; i < n_units; i++)
			if (!u[i].computer)
				for (int k = 0; k < u[i].n_ids; k++)
					target_add_id(all, u[i].ids[k]);
	}

	free(u);
	free(speaker_unit);
	*targets = t;
	return n;
}

static bool same_outputs(struct sink *sink, char **ids, int n)
{
	int cur_n;
	char **cur = sink_outputs(sink, &cur_n);

	if (cur_n != n)
		return false;
	for (int i = 0; i < n; i++)
		if (strcmp(cur[i], ids[i]) != 0)
			return false;
	return true;
}

static void destroy_dsink(struct daemon *d, struct dsink *ds)
{
	struct dsink **p;

	if (d->owner == ds->sink)
		release_speakers(d, "speakers gone");
	for (p = &d->sinks; *p; p = &(*p)->next)
		if (*p == ds) {
			*p = ds->next;
			break;
		}
	pw_log_info("removing sink '%s'", sink_description(ds->sink));
	sink_destroy(ds->sink);
	free(ds);
}

static void reconcile_sinks(struct daemon *d)
{
	struct target *targets;
	struct dsink *ds, *next;
	uint64_t now = now_ns();
	int n;

	n = build_targets(d, &targets);

	for (int i = 0; i < n; i++) {
		struct target *t = &targets[i];

		ds = find_sink(d, t->key);
		if (!ds) {
			struct sink *s = sink_new(d->core, d->data_loop, d->engine, t->key,
						  t->description,
						  (uint32_t)d->cfg.sample_rate,
						  (uint32_t)d->cfg.bit_depth,
						  total_latency_ms(d),
						  &sink_events, d);
			if (!s)
				continue;
			ds = xcalloc(1, sizeof(*ds));
			ds->sink = s;
			ds->single = t->single;
			ds->next = d->sinks;
			d->sinks = ds;
			pw_log_info("new sink '%s' (%d device%s)", t->description, t->n_ids,
				    t->n_ids > 1 ? "s" : "");
			if (!t->single)
				sink_set_device_volume(ds->sink, STATE_DEFAULT_VOLUME);
		}
		ds->missing_since = 0;
		sink_set_description(ds->sink, t->description);
		if (!same_outputs(ds->sink, t->ids, t->n_ids)) {
			sink_set_outputs(ds->sink, t->ids, t->n_ids);
			if (d->owner == ds->sink) {
				pw_log_info("'%s': speakers changed, restarting session", t->description);
				claim_speakers(d, ds->sink);
			}
		}

		if (ds->single && t->n_ids > 0)
			sink_set_device_volume(ds->sink, state_get_volume(d->state, t->ids[0]));
	}

	for (ds = d->sinks; ds; ds = next) {
		bool present = false;

		next = ds->next;
		for (int i = 0; i < n && !present; i++)
			present = strcmp(targets[i].key, sink_key(ds->sink)) == 0;
		if (present)
			continue;
		if (ds->missing_since == 0)
			ds->missing_since = now;
		else if (elapsed_ns(now, ds->missing_since) > MISSING_GRACE_NS)
			destroy_dsink(d, ds);
	}

	for (int i = 0; i < n; i++)
		free(targets[i].ids);
	free(targets);
}

static void on_poll(void *data, uint64_t expirations)
{
	struct daemon *d = data;
	struct mdns_speaker *speakers = NULL;
	int n;

	n = mdns_get_speakers(d->mdns, &speakers);
	mdns_free_speakers(d->speakers, d->n_speakers);
	d->speakers = speakers;
	d->n_speakers = n;
	reconcile_sinks(d);
}

/* ------------------------------ Supervisor ------------------------------- */

static void on_supervise(void *data, uint64_t expirations)
{
	struct daemon *d = data;
	uint64_t now = now_ns(), idle_ns = (uint64_t)d->cfg.idle_timeout_s * SPA_NSEC_PER_SEC;
	struct sink *playing = NULL;
	uint64_t newest = 0;
	struct engine_stats stats;

	backend_tick(d->backend, now);

	for (struct dsink *ds = d->sinks; ds; ds = ds->next) {
		uint64_t last = sink_last_audio_ns(ds->sink);

		if (sink_is_streaming(ds->sink) && last > newest) {
			newest = last;
			playing = ds->sink;
		}
	}
	if (playing && elapsed_ns(now, newest) > RECENT_AUDIO_NS)
		playing = NULL;

	if (d->owner) {
		uint64_t last = sink_last_audio_ns(d->owner);

		if (backend_is_confirmed(d->backend) && !d->owner_confirmed) {
			d->owner_confirmed = true;
			d->confirmed_since = now;
		}

		engine_get_stats(d->engine, &stats);
		if (backend_has_failed(d->backend) || stats.broken) {
			if (d->owner_confirmed && d->confirmed_since &&
			    elapsed_ns(now, d->confirmed_since) > TAKEOVER_MIN_NS) {
				pw_log_info("speakers taken over by another AirPlay sender");
				release_speakers(d, "taken over");
				d->evicted = true;
			} else {
				pw_log_warn("'%s' stream ended early, retrying shortly",
					    sink_description(d->owner));
				release_speakers(d, "stream failed");
				d->retry_after = now + RETRY_DELAY_NS;
			}
			return;
		}

		bool paused = d->np && nowplaying_tick(d->np, now);
		uint64_t effective_last;

		if (d->was_paused && !paused)
			d->active_since = now;
		d->was_paused = paused;
		if (paused)
			idle_ns = (uint64_t)d->cfg.pause_timeout_s * SPA_NSEC_PER_SEC;

		effective_last = SPA_MAX(last, d->active_since);
		if (elapsed_ns(now, effective_last) > idle_ns) {
			release_speakers(d, "idle");
			return;
		}
		if (playing && playing != d->owner && elapsed_ns(now, last) > RECENT_AUDIO_NS) {
			claim_speakers(d, playing);
			return;
		}
		if (!d->owner_confirmed && elapsed_ns(now, d->owner_started) > START_TIMEOUT_NS) {
			struct sink *s = d->owner;

			pw_log_warn("'%s' did not confirm start in time, retrying", sink_description(s));
			release_speakers(d, "start timeout");
			if (claim_speakers(d, s) < 0)
				d->retry_after = now + RETRY_DELAY_NS;
		}
		return;
	}

	if (d->evicted) {
		if (!playing)
			d->evicted = false;
		return;
	}

	if (playing && now >= d->retry_after) {
		if (claim_speakers(d, playing) < 0)
			d->retry_after = now + RETRY_DELAY_NS;
	}
}

/* ------------------------------ CLI Helpers ------------------------------ */

static int mkdir_p_0700(const char *dir)
{
	char tmp[PATH_MAX];
	size_t len;

	snprintf(tmp, sizeof(tmp), "%s", dir);
	len = strlen(tmp);
	if (len == 0)
		return -EINVAL;
	if (tmp[len - 1] == '/')
		tmp[len - 1] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0700) < 0 && errno != EEXIST)
				return -errno;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0700) < 0 && errno != EEXIST)
		return -errno;
	if (chmod(tmp, 0700) < 0)
		return -errno;
	return 0;
}

static int prepare_dirs(const struct config *cfg)
{
	int res;

	if ((res = mkdir_p_0700(cfg->data_dir)) < 0)
		return res;
	if ((res = mkdir_p_0700(cfg->runtime_dir)) < 0)
		return res;
	return 0;
}

static int cmd_list(const struct config *cfg)
{
	struct state_store *st = state_load(cfg->state_path);
	struct mdns *m = mdns_new();
	struct mdns_speaker *speakers = NULL;
	int n;

	if (!getenv("PW_AIRPLAY_TEST_SPEAKERS"))
		usleep(2200000);
	n = mdns_get_speakers(m, &speakers);
	if (n == 0) {
		printf("No AirPlay 2 speakers discovered.\n");
	} else {
		printf("%-16s %-20s %-21s %-18s %-16s %s\n",
		       "ID", "NAME", "ADDRESS", "MODEL", "GROUP/PAIR", "AUTH");
		for (int i = 0; i < n; i++) {
			const struct mdns_speaker *sp = &speakers[i];
			const struct state_device *sd = state_get(st, sp->id);
			char addr[40], grp[48];
			const char *auth = (sd && sd->auth) ? "paired" :
					   (sp->requires_pin ? "pin-required" : "transient");

			snprintf(addr, sizeof(addr), "%s:%u", sp->address, (unsigned)sp->port);
			snprintf(grp, sizeof(grp), "%s%s",
				 sp->group ? sp->group : "-",
				 sp->pair_id ? " (pair)" : "");
			printf("%-16s %-20s %-21s %-18s %-16s %s\n",
			       sp->id, sp->name, addr,
			       sp->model ? sp->model : "-", grp, auth);
		}
	}
	mdns_free_speakers(speakers, n);
	mdns_free(m);
	state_free(st);
	return 0;
}

static int cmd_pair(const struct config *cfg, const char *target)
{
	struct state_store *st = state_load(cfg->state_path);
	struct mdns *m = mdns_new();
	struct mdns_speaker *speakers = NULL;
	struct mdns_speaker direct = { 0 };
	const struct mdns_speaker *found = NULL;
	int n = 0, res;
	int tries = getenv("PW_AIRPLAY_TEST_SPEAKERS") ? 1 : 30;

	for (int t = 0; t < tries && !found; t++) {
		if (t > 0)
			usleep(100000);
		mdns_free_speakers(speakers, n);
		n = mdns_get_speakers(m, &speakers);
		for (int i = 0; i < n; i++) {
			if (strcasecmp(speakers[i].name, target) == 0 ||
			    strcasecmp(speakers[i].id, target) == 0 ||
			    strcmp(speakers[i].address, target) == 0) {
				found = &speakers[i];
				break;
			}
		}
	}

	if (!found) {
		struct in_addr in4;

		if (inet_pton(AF_INET, target, &in4) == 1) {
			direct.id = (char *)target;
			direct.name = (char *)target;
			direct.address = (char *)target;
			direct.port = 7000;
			found = &direct;
		} else {
			fprintf(stderr, "Speaker '%s' not found via mDNS (try IPv4 address directly).\n",
				target);
			mdns_free_speakers(speakers, n);
			mdns_free(m);
			state_free(st);
			return 1;
		}
	}

	res = backend_pair_interactive(cfg, st, found);
	mdns_free_speakers(speakers, n);
	mdns_free(m);
	state_free(st);
	return res < 0 ? 1 : 0;
}

/* -------------------------------- Main ----------------------------------- */

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct daemon *d = data;

	pw_log_error("PipeWire error id:%u seq:%d res:%d (%s): %s", id, seq, res,
		     spa_strerror(res), message);
	if (id == PW_ID_CORE && res == -EPIPE)
		pw_main_loop_quit(d->main_loop);
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = on_core_error,
};

static void on_signal(void *data, int signal_number)
{
	struct daemon *d = data;

	pw_main_loop_quit(d->main_loop);
}

static void start_timer(struct daemon *d, struct spa_source *timer, int ms)
{
	struct timespec value = { ms / 1000, (ms % 1000) * SPA_NSEC_PER_MSEC };

	pw_loop_update_timer(d->loop, timer, &value, &value, false);
}

static char *default_config_path(void)
{
	const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	char buf[PATH_MAX];

	if (xdg && *xdg)
		snprintf(buf, sizeof(buf), "%s/pw-airplay/pw-airplay.conf", xdg);
	else
		snprintf(buf, sizeof(buf), "%s/.config/pw-airplay/pw-airplay.conf", home ? home : "");
	return xstrdup(buf);
}

static void usage(const char *name)
{
	printf("Usage: %s [options]\n"
	       "  -c, --config PATH     configuration file (default ~/.config/pw-airplay/pw-airplay.conf)\n"
	       "      --list            discover AirPlay 2 speakers and print pairing status\n"
	       "      --pair TARGET     run interactive HomeKit PIN pairing with speaker name/id/IP\n"
	       "      --print-latency   print the latency reported to PipeWire and exit\n"
	       "  -h, --help\n", name);
}

int main(int argc, char *argv[])
{
	static const struct option long_options[] = {
		{ "config", required_argument, NULL, 'c' },
		{ "list", no_argument, NULL, 'L' },
		{ "pair", required_argument, NULL, 'P' },
		{ "print-latency", no_argument, NULL, 'l' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct daemon d = { 0 };
	char *config_path = NULL;
	const char *pair_target = NULL;
	bool print_latency = false, list_only = false;
	int c, res;

	while ((c = getopt_long(argc, argv, "c:h", long_options, NULL)) != -1) {
		switch (c) {
		case 'c':
			free(config_path);
			config_path = xstrdup(optarg);
			break;
		case 'L':
			list_only = true;
			break;
		case 'P':
			pair_target = optarg;
			break;
		case 'l':
			print_latency = true;
			break;
		case 'h':
			usage(argv[0]);
			free(config_path);
			return 0;
		default:
			usage(argv[0]);
			free(config_path);
			return 1;
		}
	}
	if (!config_path)
		config_path = default_config_path();

	if ((res = config_load(&d.cfg, config_path)) < 0) {
		fprintf(stderr, "can't read %s: %s\n", config_path, strerror(-res));
		free(config_path);
		config_free(&d.cfg);
		return 1;
	}
	free(config_path);

	if (print_latency) {
		printf("%u\n", total_latency_ms(&d));
		config_free(&d.cfg);
		return 0;
	}

	if ((res = prepare_dirs(&d.cfg)) < 0) {
		fprintf(stderr, "can't prepare %s / %s: %s\n",
			d.cfg.data_dir, d.cfg.runtime_dir, strerror(-res));
		config_free(&d.cfg);
		return 1;
	}

	signal(SIGPIPE, SIG_IGN);
	pw_init(&argc, &argv);

	if (list_only) {
		res = cmd_list(&d.cfg);
		config_free(&d.cfg);
		pw_deinit();
		return res;
	}
	if (pair_target) {
		res = cmd_pair(&d.cfg, pair_target);
		config_free(&d.cfg);
		pw_deinit();
		return res;
	}

	curl_global_init(CURL_GLOBAL_DEFAULT);
	d.state = state_load(d.cfg.state_path);

	d.main_loop = pw_main_loop_new(NULL);
	d.loop = pw_main_loop_get_loop(d.main_loop);
	pw_loop_add_signal(d.loop, SIGINT, on_signal, &d);
	pw_loop_add_signal(d.loop, SIGTERM, on_signal, &d);

	d.context = pw_context_new(d.loop,
				   pw_properties_new("context.num-data-loops", "1",
						     PW_KEY_APP_NAME, "pw-airplay",
						     NULL),
				   0);
	if (!d.context) {
		fprintf(stderr, "can't create PipeWire context: %m\n");
		return 1;
	}
	d.data_loop = pw_context_acquire_loop(d.context, NULL);

	d.core = pw_context_connect(d.context, NULL, 0);
	if (!d.core) {
		fprintf(stderr, "can't connect to PipeWire: %m\n");
		return 1;
	}
	pw_core_add_listener(d.core, &d.core_listener, &core_events, &d);

	d.engine = engine_new(d.data_loop, (uint32_t)d.cfg.sample_rate,
			      (uint32_t)d.cfg.bit_depth,
			      (uint32_t)d.cfg.pipe_start_buffer_ms);
	d.backend = backend_new(d.loop, &d.cfg, d.engine, d.state->dacp_id, &backend_events, &d);
	d.mdns = mdns_new();
	if (d.cfg.now_playing)
		d.np = nowplaying_new(d.core, d.loop, d.backend, d.cfg.runtime_dir);

	d.poll_timer = pw_loop_add_timer(d.loop, on_poll, &d);
	d.supervise_timer = pw_loop_add_timer(d.loop, on_supervise, &d);
	start_timer(&d, d.poll_timer, POLL_INTERVAL_MS);
	start_timer(&d, d.supervise_timer, SUPERVISE_INTERVAL_MS);
	on_poll(&d, 1);

	pw_log_info("pw-airplay running (%d Hz / %d-bit, reported latency %u ms)",
		    d.cfg.sample_rate, d.cfg.bit_depth, total_latency_ms(&d));
	pw_main_loop_run(d.main_loop);

	release_speakers(&d, "shutting down");
	while (d.sinks)
		destroy_dsink(&d, d.sinks);
	pw_loop_destroy_source(d.loop, d.poll_timer);
	pw_loop_destroy_source(d.loop, d.supervise_timer);
	nowplaying_free(d.np);
	backend_free(d.backend);
	engine_free(d.engine);
	mdns_free_speakers(d.speakers, d.n_speakers);
	while (d.seen) {
		struct seen_output *s = d.seen;

		d.seen = s->next;
		free(s->id);
		free(s);
	}
	mdns_free(d.mdns);
	state_free(d.state);
	pw_core_disconnect(d.core);
	pw_context_release_loop(d.context, d.data_loop);
	pw_context_destroy(d.context);
	pw_main_loop_destroy(d.main_loop);
	config_free(&d.cfg);
	curl_global_cleanup();
	pw_deinit();
	return 0;
}
