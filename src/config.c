/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - AirPlay 2 sender integrated with PipeWire */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "util.h"
#include "config.h"

#ifndef CLIAIRPLAY_BIN
#define CLIAIRPLAY_BIN "cliairplay"
#endif

static char *trim(char *s)
{
	char *e;

	while (isspace((unsigned char)*s))
		s++;
	e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = '\0';
	return s;
}

static char **split_list(const char *value, int *n)
{
	char *copy = xstrdup(value), *tok, *save = NULL;
	char **list = NULL;

	*n = 0;
	for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		tok = trim(tok);
		if (*tok == '\0')
			continue;
		list = xrealloc(list, sizeof(char *) * (*n + 1));
		list[(*n)++] = xstrdup(tok);
	}
	free(copy);
	return list;
}

static void free_list(char **list, int n)
{
	for (int i = 0; i < n; i++)
		free(list[i]);
	free(list);
}

static bool in_list(char *const *list, int n, const char *s)
{
	if (!s || !*s)
		return false;
	for (int i = 0; i < n; i++)
		if (strcasecmp(list[i], s) == 0)
			return true;
	return false;
}

static bool parse_bool(const char *v)
{
	return strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0 ||
	       strcasecmp(v, "on") == 0 || strcmp(v, "1") == 0;
}

static char *default_sender_name(void)
{
	char line[512], name[256] = "";
	FILE *f = fopen("/etc/machine-info", "r");

	while (f && fgets(line, sizeof(line), f)) {
		if (strncmp(line, "PRETTY_HOSTNAME=", 16) == 0) {
			char *v = trim(line + 16);
			size_t len = strlen(v);

			if (len >= 2 && (v[0] == '"' || v[0] == '\'') && v[len - 1] == v[0]) {
				v[len - 1] = '\0';
				v++;
			}
			snprintf(name, sizeof(name), "%s", v);
		}
	}
	if (f)
		fclose(f);
	if (!*name && gethostname(name, sizeof(name) - 1) < 0)
		snprintf(name, sizeof(name), "Linux");
	return xstrdup(name);
}

static void set_defaults(struct config *cfg)
{
	const char *home = getenv("HOME");
	const char *xdg_data = getenv("XDG_DATA_HOME");
	const char *xdg_runtime = getenv("XDG_RUNTIME_DIR");
	const char *env_bin = getenv("PW_AIRPLAY_CLIAIRPLAY");
	char buf[4096];

	memset(cfg, 0, sizeof(*cfg));
	cfg->idle_timeout_s = 30;
	cfg->pause_timeout_s = 300;
	cfg->now_playing = true;
	cfg->start_buffer_ms = 2000;
	cfg->pipe_start_buffer_ms = 100;
	cfg->latency_offset_ms = 0;
	cfg->dacp_port = 3689;
	cfg->sample_rate = 48000;
	cfg->bit_depth = 24;
	cfg->stereo_pair_split = true;
	cfg->all_speakers_sink = true;
	cfg->sender_name = default_sender_name();
	cfg->engine_log_level = xstrdup("log");
	cfg->cliairplay_bin = xstrdup(env_bin && *env_bin ? env_bin : CLIAIRPLAY_BIN);
	cfg->all_speakers_name = xstrdup("All speakers");

	if (xdg_data && *xdg_data)
		snprintf(buf, sizeof(buf), "%s/pw-airplay", xdg_data);
	else
		snprintf(buf, sizeof(buf), "%s/.local/share/pw-airplay", home ? home : "/tmp");
	cfg->data_dir = xstrdup(buf);

	if (xdg_runtime && *xdg_runtime)
		snprintf(buf, sizeof(buf), "%s/pw-airplay", xdg_runtime);
	else
		snprintf(buf, sizeof(buf), "/tmp/pw-airplay-%u", (unsigned)getuid());
	cfg->runtime_dir = xstrdup(buf);

	snprintf(buf, sizeof(buf), "%s/state.conf", cfg->data_dir);
	cfg->state_path = xstrdup(buf);
}

int config_load(struct config *cfg, const char *path)
{
	const char *env_bin = getenv("PW_AIRPLAY_CLIAIRPLAY");
	struct group_cfg *group = NULL, **group_tail;
	char line[4096];
	int lineno = 0;
	FILE *f;

	set_defaults(cfg);
	cfg->config_path = xstrdup(path);
	group_tail = &cfg->groups;

	f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? 0 : -errno;

	while (fgets(line, sizeof(line), f)) {
		char *s = trim(line), *eq, *key, *value;

		lineno++;
		if (*s == '\0' || *s == '#' || *s == ';')
			continue;

		if (*s == '[') {
			char *end = strchr(s, ']');
			if (!end) {
				fprintf(stderr, "%s:%d: invalid section\n", path, lineno);
				continue;
			}
			*end = '\0';
			s = trim(s + 1);
			group = NULL;
			if (strncasecmp(s, "group ", 6) == 0) {
				char *name = trim(s + 6);
				size_t len = strlen(name);

				if (len >= 2 && name[0] == '"' && name[len - 1] == '"') {
					name[len - 1] = '\0';
					name++;
				}
				group = xcalloc(1, sizeof(*group));
				group->name = xstrdup(name);
				*group_tail = group;
				group_tail = &group->next;
			}
			continue;
		}

		eq = strchr(s, '=');
		if (!eq) {
			fprintf(stderr, "%s:%d: expected key = value\n", path, lineno);
			continue;
		}
		*eq = '\0';
		key = trim(s);
		value = trim(eq + 1);

		if (group) {
			if (strcmp(key, "members") == 0) {
				free_list(group->members, group->n_members);
				group->members = split_list(value, &group->n_members);
			}
			continue;
		}

		if (strcmp(key, "idle_timeout") == 0)
			cfg->idle_timeout_s = atoi(value);
		else if (strcmp(key, "pause_timeout") == 0)
			cfg->pause_timeout_s = atoi(value);
		else if (strcmp(key, "now_playing") == 0)
			cfg->now_playing = parse_bool(value);
		else if (strcmp(key, "start_buffer_ms") == 0)
			cfg->start_buffer_ms = atoi(value);
		else if (strcmp(key, "pipe_start_buffer_ms") == 0)
			cfg->pipe_start_buffer_ms = atoi(value);
		else if (strcmp(key, "latency_offset_ms") == 0)
			cfg->latency_offset_ms = atoi(value);
		else if (strcmp(key, "dacp_port") == 0 || strcmp(key, "api_port") == 0)
			cfg->dacp_port = atoi(value);
		else if (strcmp(key, "sample_rate") == 0) {
			int sr = atoi(value);
			if (sr == 44100 || sr == 48000)
				cfg->sample_rate = sr;
			else
				fprintf(stderr, "%s:%d: sample_rate must be 44100 or 48000\n", path, lineno);
		} else if (strcmp(key, "bit_depth") == 0) {
			int bd = atoi(value);
			if (bd == 16 || bd == 24)
				cfg->bit_depth = bd;
			else
				fprintf(stderr, "%s:%d: bit_depth must be 16 or 24\n", path, lineno);
		} else if (strcmp(key, "stereo_pair_split") == 0)
			cfg->stereo_pair_split = parse_bool(value);
		else if (strcmp(key, "left_speakers") == 0) {
			free_list(cfg->left_speakers, cfg->n_left_speakers);
			cfg->left_speakers = split_list(value, &cfg->n_left_speakers);
		} else if (strcmp(key, "right_speakers") == 0) {
			free_list(cfg->right_speakers, cfg->n_right_speakers);
			cfg->right_speakers = split_list(value, &cfg->n_right_speakers);
		} else if (strcmp(key, "engine_log_level") == 0) {
			if (strcmp(value, "log") == 0 || strcmp(value, "info") == 0 || strcmp(value, "debug") == 0) {
				free(cfg->engine_log_level);
				cfg->engine_log_level = xstrdup(value);
			} else
				fprintf(stderr, "%s:%d: engine_log_level must be log, info or debug\n", path, lineno);
		} else if (strcmp(key, "cliairplay") == 0 && *value && !(env_bin && *env_bin)) {
			free(cfg->cliairplay_bin);
			cfg->cliairplay_bin = xstrdup(value);
		} else if (strcmp(key, "sender_name") == 0 && *value) {
			free(cfg->sender_name);
			cfg->sender_name = xstrdup(value);
		} else if (strcmp(key, "all_speakers_sink") == 0)
			cfg->all_speakers_sink = parse_bool(value);
		else if (strcmp(key, "all_speakers_name") == 0) {
			free(cfg->all_speakers_name);
			cfg->all_speakers_name = xstrdup(value);
		} else if (strcmp(key, "hide") == 0) {
			free_list(cfg->hidden, cfg->n_hidden);
			cfg->hidden = split_list(value, &cfg->n_hidden);
		} else
			fprintf(stderr, "%s:%d: unknown key '%s'\n", path, lineno, key);
	}
	fclose(f);

	if (cfg->start_buffer_ms < 600)
		cfg->start_buffer_ms = 600;
	if (cfg->start_buffer_ms > 3000)
		cfg->start_buffer_ms = 3000;
	if (cfg->pipe_start_buffer_ms < 20)
		cfg->pipe_start_buffer_ms = 20;
	if (cfg->pipe_start_buffer_ms > 1000)
		cfg->pipe_start_buffer_ms = 1000;
	if (cfg->idle_timeout_s < 1)
		cfg->idle_timeout_s = 1;
	if (cfg->pause_timeout_s < cfg->idle_timeout_s)
		cfg->pause_timeout_s = cfg->idle_timeout_s;
	return 0;
}

void config_free(struct config *cfg)
{
	struct group_cfg *g, *next;

	for (g = cfg->groups; g; g = next) {
		next = g->next;
		free(g->name);
		free_list(g->members, g->n_members);
		free(g);
	}
	free_list(cfg->hidden, cfg->n_hidden);
	free_list(cfg->left_speakers, cfg->n_left_speakers);
	free_list(cfg->right_speakers, cfg->n_right_speakers);
	free(cfg->all_speakers_name);
	free(cfg->sender_name);
	free(cfg->engine_log_level);
	free(cfg->cliairplay_bin);
	free(cfg->config_path);
	free(cfg->data_dir);
	free(cfg->runtime_dir);
	free(cfg->state_path);
}

bool config_is_hidden(const struct config *cfg, const char *name)
{
	return in_list(cfg->hidden, cfg->n_hidden, name);
}

int config_debug_level(const struct config *cfg)
{
	if (cfg->engine_log_level && strcmp(cfg->engine_log_level, "debug") == 0)
		return 5;
	if (cfg->engine_log_level && strcmp(cfg->engine_log_level, "info") == 0)
		return 3;
	return 2;
}

enum speaker_channel config_explicit_channel(const struct config *cfg,
					     const char *name, const char *id)
{
	if (in_list(cfg->left_speakers, cfg->n_left_speakers, name) ||
	    in_list(cfg->left_speakers, cfg->n_left_speakers, id))
		return SPEAKER_CHANNEL_LEFT;
	if (in_list(cfg->right_speakers, cfg->n_right_speakers, name) ||
	    in_list(cfg->right_speakers, cfg->n_right_speakers, id))
		return SPEAKER_CHANNEL_RIGHT;
	return SPEAKER_CHANNEL_STEREO;
}

static enum speaker_channel infer_name_channel(const char *name)
{
	size_t len;
	bool has_left, has_right;

	if (!name || !*name)
		return SPEAKER_CHANNEL_STEREO;
	has_left = strcasestr(name, "left") != NULL;
	has_right = strcasestr(name, "right") != NULL;
	if (has_left && !has_right)
		return SPEAKER_CHANNEL_LEFT;
	if (has_right && !has_left)
		return SPEAKER_CHANNEL_RIGHT;

	/* Suffix convention: "PodL" / "Pod L" / "Pod-L" vs "PodR" / "Pod R" / "Pod-R" */
	len = strlen(name);
	if (len >= 2) {
		char last = name[len - 1];
		char prev = name[len - 2];
		bool boundary = prev == ' ' || prev == '-' || prev == '_' || islower((unsigned char)prev);

		if (boundary && (last == 'L' || (prev != '_' && !islower((unsigned char)prev) && last == 'l')))
			return SPEAKER_CHANNEL_LEFT;
		if (boundary && (last == 'R' || (prev != '_' && !islower((unsigned char)prev) && last == 'r')))
			return SPEAKER_CHANNEL_RIGHT;
	}
	return SPEAKER_CHANNEL_STEREO;
}

bool config_detect_pair_channels(const struct config *cfg,
				 const char *name0, const char *id0,
				 const char *name1, const char *id1,
				 enum speaker_channel *ch0,
				 enum speaker_channel *ch1)
{
	enum speaker_channel c0, c1;

	*ch0 = SPEAKER_CHANNEL_STEREO;
	*ch1 = SPEAKER_CHANNEL_STEREO;
	if (!cfg->stereo_pair_split)
		return false;

	c0 = config_explicit_channel(cfg, name0, id0);
	c1 = config_explicit_channel(cfg, name1, id1);
	if (c0 == SPEAKER_CHANNEL_STEREO)
		c0 = infer_name_channel(name0);
	if (c1 == SPEAKER_CHANNEL_STEREO)
		c1 = infer_name_channel(name1);

	if ((c0 == SPEAKER_CHANNEL_LEFT && c1 == SPEAKER_CHANNEL_RIGHT) ||
	    (c0 == SPEAKER_CHANNEL_RIGHT && c1 == SPEAKER_CHANNEL_LEFT)) {
		*ch0 = c0;
		*ch1 = c1;
		return true;
	}
	return false;
}
