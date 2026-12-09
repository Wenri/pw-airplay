/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - "Now Playing" on the speakers and remote control from them
 *
 * Like macOS: the speakers (and an iPhone/Home app inspecting them) show what
 * is playing, and their play/pause/next/previous controls act on the desktop
 * media player.
 *
 * - Which application: the MPRIS player whose process feeds the owner sink,
 *   found by following PipeWire links from the sink to stream nodes and
 *   matching their process tree (or application name).
 * - Artwork is fetched asynchronously on a worker thread (file:// or http(s)://)
 *   into a private runtime image file so main-loop operations never block, then
 *   delivered to cliairplay over its command pipe in one SENDMETA batch.
 * - Pause: when the app pauses we pause AirPlay too via cliairplay's warm
 *   ACTION=PAUSE splice; resuming flushes stale packets and re-anchors at
 *   start_buffer_ms so A/V sync stays unchanged.
 */
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <curl/curl.h>
#include <spa/utils/dict.h>

#include "util.h"
#include "mpris.h"
#include "nowplaying.h"

#define ARTWORK_MAX (1024 * 1024)
/* App reports paused and no audio for this long: pause AirPlay */
#define PAUSE_DELAY_NS (700 * SPA_NSEC_PER_MSEC)
#define RECENT_AUDIO_NS (300 * SPA_NSEC_PER_MSEC)

struct stream_node {
	uint32_t id;
	uint32_t pid;
	char *app_name;
	char *binary;
	char *app_id;
	struct pw_proxy *proxy;
	struct spa_hook proxy_listener;
	struct spa_hook node_listener;
	struct nowplaying *np;
	struct stream_node *next;
};

struct link_info {
	uint32_t id;
	uint32_t output_node;
	uint32_t input_node;
	struct link_info *next;
};

struct nowplaying {
	struct pw_loop *loop;
	struct backend *backend;
	char *runtime_dir;

	struct pw_registry *registry;
	struct spa_hook registry_listener;
	struct stream_node *nodes;
	struct link_info *links;

	struct mpris *mpris;
	char *player;		/* bus name of the app we show */

	struct sink *owner;
	bool paused;

	/* What we last told the speakers */
	char *sent_key;
	char *sent_status;
	uint32_t sent_seek_serial;

	/* Artwork fetch worker */
	struct spa_source *art_event;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool quit;
	char *want_art_url;
	char *cached_art_url;
	char *cached_art_path;
	int art_slot;
};

/* ----------------------------- Artwork worker ----------------------------- */

struct fetch {
	uint8_t *data;
	size_t len;
};

static size_t on_fetch(char *data, size_t size, size_t nmemb, void *user)
{
	struct fetch *f = user;
	size_t len = size * nmemb;
	uint8_t *p;

	if (f->len + len > ARTWORK_MAX)
		return 0;
	if (!(p = realloc(f->data, f->len + len)))
		return 0;
	memcpy(p + f->len, data, len);
	f->data = p;
	f->len += len;
	return len;
}

static bool fetch_artwork(const char *url, struct fetch *f)
{
	memset(f, 0, sizeof(*f));

	if (strncmp(url, "file://", 7) == 0) {
		char *path = curl_unescape(url + 7, 0);
		FILE *file = path ? fopen(path, "rb") : NULL;
		uint8_t buf[16384];
		size_t n;
		bool ok = file != NULL;

		while (file && (n = fread(buf, 1, sizeof(buf), file)) > 0)
			if (on_fetch((char *)buf, 1, n, f) != n) {
				ok = false;
				break;
			}
		if (file)
			fclose(file);
		curl_free(path);
		return ok && f->len > 0;
	}

	if (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0) {
		CURL *curl = curl_easy_init();
		long status = 0;
		CURLcode res;

		if (!curl)
			return false;
		curl_easy_setopt(curl, CURLOPT_URL, url);
		curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_fetch);
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
		curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
		curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3500L);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#if CURL_AT_LEAST_VERSION(7, 85, 0)
		curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
		curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#endif
		res = curl_easy_perform(curl);
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
		curl_easy_cleanup(curl);
		return res == CURLE_OK && status == 200 && f->len > 0;
	}
	return false;
}

static bool is_image(const uint8_t *d, size_t len)
{
	return (len > 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff) ||	/* JPEG */
	       (len > 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0);
}

static char *write_artwork_file(const char *runtime_dir, int slot, const uint8_t *data, size_t len)
{
	char tmp[PATH_MAX], dst[PATH_MAX];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s/artwork-%d.tmp", runtime_dir, (int)getpid());
	snprintf(dst, sizeof(dst), "%s/artwork-%d-%d.img", runtime_dir, (int)getpid(), slot);
	f = fopen(tmp, "wb");
	if (!f)
		return NULL;
	if (fwrite(data, 1, len, f) != len) {
		fclose(f);
		unlink(tmp);
		return NULL;
	}
	if (fclose(f) != 0 || rename(tmp, dst) < 0) {
		unlink(tmp);
		return NULL;
	}
	return xstrdup(dst);
}

static void *art_worker(void *arg)
{
	struct nowplaying *np = arg;

	pthread_mutex_lock(&np->lock);
	while (!np->quit) {
		char *url = np->want_art_url;
		struct fetch f = { 0 };
		char *saved_path = NULL;
		int slot;

		if (!url) {
			pthread_cond_wait(&np->cond, &np->lock);
			continue;
		}
		np->want_art_url = NULL;
		if (np->cached_art_url && strcmp(np->cached_art_url, url) == 0) {
			free(url);
			continue;
		}
		slot = np->art_slot;
		np->art_slot ^= 1;
		pthread_mutex_unlock(&np->lock);

		if (fetch_artwork(url, &f) && is_image(f.data, f.len))
			saved_path = write_artwork_file(np->runtime_dir, slot, f.data, f.len);
		else
			pw_log_info("no usable artwork at %s", url);
		free(f.data);

		pthread_mutex_lock(&np->lock);
		free(np->cached_art_url);
		free(np->cached_art_path);
		np->cached_art_url = url;
		np->cached_art_path = saved_path;
		if (!np->quit && np->art_event)
			pw_loop_signal_event(np->loop, np->art_event);
	}
	pthread_mutex_unlock(&np->lock);
	return NULL;
}

/* ------------------------------ PipeWire graph ---------------------------- */

static void node_free(struct stream_node *n)
{
	if (n->proxy) {
		spa_hook_remove(&n->node_listener);
		spa_hook_remove(&n->proxy_listener);
		pw_proxy_destroy(n->proxy);
	}
	free(n->app_name);
	free(n->binary);
	free(n->app_id);
	free(n);
}

static void on_node_info(void *data, const struct pw_node_info *info)
{
	struct stream_node *n = data;
	const char *s;

	if (!info->props)
		return;
	if ((s = spa_dict_lookup(info->props, PW_KEY_APP_PROCESS_ID)))
		n->pid = (uint32_t)strtoul(s, NULL, 10);
	if ((s = spa_dict_lookup(info->props, PW_KEY_APP_NAME))) {
		free(n->app_name);
		n->app_name = xstrdup(s);
	}
	if ((s = spa_dict_lookup(info->props, PW_KEY_APP_PROCESS_BINARY))) {
		free(n->binary);
		n->binary = xstrdup(s);
	}
	if ((s = spa_dict_lookup(info->props, "pipewire.access.portal.app_id")) ||
	    (s = spa_dict_lookup(info->props, PW_KEY_APP_ID))) {
		free(n->app_id);
		n->app_id = xstrdup(s);
	}
}

static const struct pw_node_events node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = on_node_info,
};

static void on_proxy_removed(void *data)
{
	struct stream_node *n = data;

	pw_proxy_destroy(n->proxy);
}

static void on_proxy_destroy(void *data)
{
	struct stream_node *n = data;

	spa_hook_remove(&n->node_listener);
	spa_hook_remove(&n->proxy_listener);
	n->proxy = NULL;
}

static const struct pw_proxy_events proxy_events = {
	PW_VERSION_PROXY_EVENTS,
	.removed = on_proxy_removed,
	.destroy = on_proxy_destroy,
};

static void on_global(void *data, uint32_t id, uint32_t permissions, const char *type,
		      uint32_t version, const struct spa_dict *props)
{
	struct nowplaying *np = data;
	const char *s;

	if (!props)
		return;

	if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
		struct link_info *l = xcalloc(1, sizeof(*l));
		const char *out = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
		const char *in = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);

		l->id = id;
		l->output_node = out ? (uint32_t)atoi(out) : SPA_ID_INVALID;
		l->input_node = in ? (uint32_t)atoi(in) : SPA_ID_INVALID;
		l->next = np->links;
		np->links = l;
		return;
	}

	if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0 &&
	    (s = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS)) && strcmp(s, "Stream/Output/Audio") == 0) {
		struct stream_node *n = xcalloc(1, sizeof(*n));

		n->id = id;
		n->np = np;
		n->proxy = pw_registry_bind(np->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
		if (n->proxy) {
			pw_proxy_add_listener(n->proxy, &n->proxy_listener, &proxy_events, n);
			pw_proxy_add_object_listener(n->proxy, &n->node_listener, &node_events, n);
		}
		n->next = np->nodes;
		np->nodes = n;
	}
}

static void on_global_remove(void *data, uint32_t id)
{
	struct nowplaying *np = data;

	for (struct link_info **l = &np->links; *l; l = &(*l)->next)
		if ((*l)->id == id) {
			struct link_info *tmp = *l;
			*l = tmp->next;
			free(tmp);
			return;
		}
	for (struct stream_node **n = &np->nodes; *n; n = &(*n)->next)
		if ((*n)->id == id) {
			struct stream_node *tmp = *n;
			*n = tmp->next;
			node_free(tmp);
			return;
		}
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_global,
	.global_remove = on_global_remove,
};

/* ----------------------------- Player matching ---------------------------- */

static uint32_t parent_pid(uint32_t pid)
{
	char path[64], buf[512], *p;
	uint32_t ppid = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	if (!(f = fopen(path, "r")))
		return 0;
	if (fgets(buf, sizeof(buf), f) && (p = strrchr(buf, ')')))
		sscanf(p + 2, "%*c %u", &ppid);
	fclose(f);
	return ppid;
}

static bool same_process_tree(uint32_t a, uint32_t b)
{
	uint32_t p;
	int i;

	if (!a || !b)
		return false;
	for (p = a, i = 0; p > 1 && i < 8; p = parent_pid(p), i++)
		if (p == b)
			return true;
	for (p = b, i = 0; p > 1 && i < 8; p = parent_pid(p), i++)
		if (p == a)
			return true;
	return false;
}

static void normalize(char *out, size_t size, const char *in)
{
	size_t j = 0;

	for (; in && *in && j + 1 < size; in++)
		if (isalnum((unsigned char)*in))
			out[j++] = (char)tolower((unsigned char)*in);
	out[j] = '\0';
}

static bool names_match(const char *a, const char *b)
{
	char na[128], nb[128];

	normalize(na, sizeof(na), a);
	normalize(nb, sizeof(nb), b);
	if (strlen(na) < 3 || strlen(nb) < 3)
		return false;
	return strstr(na, nb) || strstr(nb, na);
}

static bool player_matches_name(const struct mpris_player *p, const struct stream_node *n)
{
	const char *pnames[4] = { p->identity, p->desktop_entry, NULL, NULL };
	const char *snames[3] = { n->app_name, n->binary, n->app_id };
	char suffix[128];
	const char *base;

	snprintf(suffix, sizeof(suffix), "%s", p->bus_name + strlen("org.mpris.MediaPlayer2."));
	if (strchr(suffix, '.'))
		*strchr(suffix, '.') = '\0';
	pnames[2] = suffix;
	base = p->desktop_entry ? strrchr(p->desktop_entry, '.') : NULL;
	pnames[3] = base ? base + 1 : NULL;

	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 3; j++)
			if (pnames[i] && snames[j] && names_match(pnames[i], snames[j]))
				return true;
	return false;
}

static int player_score(struct nowplaying *np, const struct mpris_player *p, uint32_t sink_node)
{
	int best = 0;

	for (struct link_info *l = np->links; l; l = l->next) {
		if (l->input_node != sink_node)
			continue;
		for (struct stream_node *n = np->nodes; n; n = n->next) {
			if (n->id != l->output_node)
				continue;
			if (same_process_tree(n->pid, p->pid))
				best = SPA_MAX(best, 3);
			else if (player_matches_name(p, n))
				best = SPA_MAX(best, 2);
		}
	}
	return best * 2 + (p->status && strcmp(p->status, "Playing") == 0);
}

static struct mpris_player *select_player(struct nowplaying *np)
{
	struct mpris_player *best = NULL;
	uint32_t sink_node;
	int best_score = 0;

	if (!np->owner)
		return NULL;
	sink_node = sink_node_id(np->owner);

	for (struct mpris_player *p = mpris_players(np->mpris); p; p = p->next) {
		int score = player_score(np, p, sink_node);

		if (score > best_score) {
			best = p;
			best_score = score;
		}
	}
	if (best && best_score == 1) {
		int playing = 0;

		for (struct mpris_player *p = mpris_players(np->mpris); p; p = p->next)
			playing += p->status && strcmp(p->status, "Playing") == 0;
		if (playing != 1)
			best = NULL;
	}
	return best;
}

/* -------------------------------- Updates --------------------------------- */

static void player_times(struct nowplaying *np, struct mpris_player *p, int *duration_s, int *progress_s)
{
	int64_t pos_us = 0;

	if (mpris_position(np->mpris, p, &pos_us) < 0 || pos_us < 0)
		pos_us = 0;
	*progress_s = (int)(pos_us / SPA_USEC_PER_SEC);
	*duration_s = p->length_us > 0 ? (int)(p->length_us / SPA_USEC_PER_SEC) : 0;
}

static void send_progress(struct nowplaying *np, struct mpris_player *p)
{
	struct backend_metadata md = { .progress_only = true };

	player_times(np, p, &md.duration_s, &md.progress_s);
	backend_send_metadata(np->backend, &md);
}

/* Returns true if the track metadata (including resolved artwork) was sent, or
 * false if we queued an asynchronous artwork fetch and will finish on signal. */
static bool try_send_track(struct nowplaying *np, struct mpris_player *p)
{
	struct backend_metadata md = { 0 };
	char *art_path = NULL;

	if (p->art_url && *p->art_url) {
		pthread_mutex_lock(&np->lock);
		if (!np->cached_art_url || strcmp(np->cached_art_url, p->art_url) != 0) {
			free(np->want_art_url);
			np->want_art_url = xstrdup(p->art_url);
			pthread_cond_signal(&np->cond);
			pthread_mutex_unlock(&np->lock);
			return false;
		}
		if (np->cached_art_path)
			art_path = xstrdup(np->cached_art_path);
		pthread_mutex_unlock(&np->lock);
	}

	md.title = p->title;
	md.artist = p->artist;
	md.album = p->album;
	md.artwork_path = art_path;
	player_times(np, p, &md.duration_s, &md.progress_s);
	backend_send_metadata(np->backend, &md);
	free(art_path);
	return true;
}

static void update(struct nowplaying *np)
{
	struct mpris_player *p;
	char key[2048];

	if (!np->owner)
		return;

	p = select_player(np);
	if (!p)
		p = mpris_find(np->mpris, np->player);
	if (!p) {
		if (np->player)
			pw_log_info("now playing: no media player found for this output");
		free(np->player);
		np->player = NULL;
		return;
	}
	if (!np->player || strcmp(np->player, p->bus_name) != 0) {
		pw_log_info("now playing: following %s (%s)", p->bus_name, p->identity ? p->identity : "?");
		free(np->player);
		np->player = xstrdup(p->bus_name);
		free(np->sent_key);
		np->sent_key = NULL;
	}

	snprintf(key, sizeof(key), "%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%" PRIi64,
		 p->track_id ? p->track_id : "", p->title ? p->title : "", p->artist ? p->artist : "",
		 p->album ? p->album : "", p->art_url ? p->art_url : "", p->length_us);

	if (!np->sent_key || strcmp(np->sent_key, key) != 0) {
		if (!try_send_track(np, p))
			return;
		pw_log_info("now playing: %s - %s", p->artist ? p->artist : "?", p->title ? p->title : "?");
		free(np->sent_key);
		np->sent_key = xstrdup(key);
		np->sent_seek_serial = p->seek_serial;
	} else if (p->seek_serial != np->sent_seek_serial) {
		send_progress(np, p);
		np->sent_seek_serial = p->seek_serial;
	}

	if (p->status && (!np->sent_status || strcmp(np->sent_status, p->status) != 0)) {
		if (strcmp(p->status, "Playing") == 0 && np->sent_status)
			send_progress(np, p);
		free(np->sent_status);
		np->sent_status = xstrdup(p->status);
	}
}

static void on_mpris_changed(void *data)
{
	update(data);
}

static const struct mpris_events mpris_events = {
	.changed = on_mpris_changed,
};

static void on_art_ready(void *data, uint64_t count)
{
	update(data);
}

/* ----------------------------- Remote commands ---------------------------- */

void nowplaying_remote_command(struct nowplaying *np, const char *cmd)
{
	static const struct { const char *cmd, *method; } map[] = {
		{ "playpause", "PlayPause" },
		{ "play", "Play" },
		{ "pause", "Pause" },
		{ "stop", "Pause" },
		{ "next", "Next" },
		{ "prev", "Previous" },
		{ "previous", "Previous" },
	};
	struct mpris_player *p;

	if (!np || !cmd)
		return;
	p = mpris_find(np->mpris, np->player);
	if (!p)
		p = select_player(np);
	for (size_t i = 0; i < SPA_N_ELEMENTS(map); i++) {
		if (strcmp(cmd, map[i].cmd) != 0)
			continue;
		if (!p) {
			pw_log_info("remote '%s': no media player to control", cmd);
			return;
		}
		pw_log_info("remote '%s' from speakers", cmd);
		mpris_command(np->mpris, p, map[i].method);
		return;
	}
	pw_log_warn("unknown remote command '%s'", cmd);
}

/* --------------------------------- API ------------------------------------ */

struct nowplaying *nowplaying_new(struct pw_core *core, struct pw_loop *loop,
				  struct backend *backend, const char *runtime_dir)
{
	struct nowplaying *np = xcalloc(1, sizeof(*np));

	np->loop = loop;
	np->backend = backend;
	np->runtime_dir = xstrdup(runtime_dir);

	np->registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(np->registry, &np->registry_listener, &registry_events, np);

	np->mpris = mpris_new(loop, &mpris_events, np);
	np->art_event = pw_loop_add_event(loop, on_art_ready, np);

	pthread_mutex_init(&np->lock, NULL);
	pthread_cond_init(&np->cond, NULL);
	pthread_create(&np->thread, NULL, art_worker, np);
	return np;
}

void nowplaying_free(struct nowplaying *np)
{
	char path[PATH_MAX];

	if (!np)
		return;

	pthread_mutex_lock(&np->lock);
	np->quit = true;
	pthread_cond_signal(&np->cond);
	pthread_mutex_unlock(&np->lock);
	pthread_join(np->thread, NULL);

	if (np->art_event)
		pw_loop_destroy_source(np->loop, np->art_event);

	pthread_mutex_destroy(&np->lock);
	pthread_cond_destroy(&np->cond);

	for (int s = 0; s < 2; s++) {
		snprintf(path, sizeof(path), "%s/artwork-%d-%d.img", np->runtime_dir, (int)getpid(), s);
		unlink(path);
	}
	snprintf(path, sizeof(path), "%s/artwork-%d.tmp", np->runtime_dir, (int)getpid());
	unlink(path);

	mpris_free(np->mpris);
	while (np->nodes) {
		struct stream_node *n = np->nodes;
		np->nodes = n->next;
		node_free(n);
	}
	while (np->links) {
		struct link_info *l = np->links;
		np->links = l->next;
		free(l);
	}
	spa_hook_remove(&np->registry_listener);
	pw_proxy_destroy((struct pw_proxy *)np->registry);

	free(np->want_art_url);
	free(np->cached_art_url);
	free(np->cached_art_path);
	free(np->player);
	free(np->sent_key);
	free(np->sent_status);
	free(np->runtime_dir);
	free(np);
}

void nowplaying_set_owner(struct nowplaying *np, struct sink *owner)
{
	if (np->owner == owner)
		return;
	np->owner = owner;
	np->paused = false;
	free(np->sent_key);
	np->sent_key = NULL;
	free(np->sent_status);
	np->sent_status = NULL;

	if (!owner) {
		free(np->player);
		np->player = NULL;
		return;
	}
	update(np);
}

bool nowplaying_tick(struct nowplaying *np, uint64_t now)
{
	struct mpris_player *p;
	uint64_t last_audio;
	bool app_paused;

	if (!np->owner)
		return false;

	if (!np->player || !np->sent_key)
		update(np);

	p = mpris_find(np->mpris, np->player);
	app_paused = p && p->status && strcmp(p->status, "Paused") == 0;
	last_audio = sink_last_audio_ns(np->owner);

	if (!np->paused && app_paused && elapsed_ns(now, last_audio) > PAUSE_DELAY_NS) {
		if (backend_pause(np->backend) == 0) {
			pw_log_info("application paused, pausing AirPlay");
			np->paused = true;
		}
	} else if (np->paused && (elapsed_ns(now, last_audio) < RECENT_AUDIO_NS || !app_paused)) {
		if (backend_resume(np->backend) == 0) {
			pw_log_info("resuming AirPlay");
			np->paused = false;
		}
	}
	return np->paused;
}
