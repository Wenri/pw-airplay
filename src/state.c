/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - persistent speaker volume and HomeKit pairing store
 *
 * Replaces OwnTone's SQLite database with a mode-0600 key-value file holding
 * our stable DACP client identity (which HomeKit pair-verify checks against
 * pair-setup) and each speaker's saved volume and pairing credentials.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "util.h"
#include "state.h"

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

static void generate_dacp_id(char out[17])
{
	unsigned char rnd[8] = { 0x50, 0x57, 0x41, 0x50, 0x32, 0x00, 0x00, 0x01 };
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t r = read(fd, rnd, sizeof(rnd));
		(void)r;
		close(fd);
	}
	/* Non-zero MSB so numeric parsers keep all 16 hex digits */
	rnd[0] |= 0x80;
	for (int i = 0; i < 8; i++)
		snprintf(out + i * 2, 3, "%02X", rnd[i]);
}

static bool valid_dacp_id(const char *s)
{
	if (!s || strlen(s) != 16)
		return false;
	for (int i = 0; i < 16; i++)
		if (!isxdigit((unsigned char)s[i]))
			return false;
	return true;
}

static struct state_device *ensure_device(struct state_store *st, const char *id, const char *name)
{
	struct state_device *d;

	for (d = st->devices; d; d = d->next)
		if (strcasecmp(d->id, id) == 0) {
			if (name && *name) {
				free(d->name);
				d->name = xstrdup(name);
			}
			return d;
		}

	d = xcalloc(1, sizeof(*d));
	d->id = xstrdup(id);
	for (char *p = d->id; *p; p++)
		*p = (char)tolower((unsigned char)*p);
	d->name = name && *name ? xstrdup(name) : NULL;
	d->volume = STATE_DEFAULT_VOLUME;
	d->next = st->devices;
	st->devices = d;
	return d;
}

struct state_store *state_load(const char *path)
{
	struct state_store *st = xcalloc(1, sizeof(*st));
	struct state_device *cur = NULL;
	char line[2048];
	FILE *f;
	bool need_save = false;

	st->path = xstrdup(path);
	generate_dacp_id(st->dacp_id);

	f = fopen(path, "r");
	if (!f) {
		state_save(st);
		return st;
	}

	while (fgets(line, sizeof(line), f)) {
		char *s = trim(line), *eq, *k, *v;

		if (*s == '\0' || *s == '#' || *s == ';')
			continue;
		if (*s == '[') {
			char *end = strchr(s, ']');
			if (!end)
				continue;
			*end = '\0';
			s = trim(s + 1);
			cur = NULL;
			if (strncmp(s, "device ", 7) == 0) {
				char *id = trim(s + 7);
				size_t len = strlen(id);
				if (len >= 2 && id[0] == '"' && id[len - 1] == '"') {
					id[len - 1] = '\0';
					id++;
				}
				if (*id)
					cur = ensure_device(st, id, NULL);
			}
			continue;
		}
		eq = strchr(s, '=');
		if (!eq)
			continue;
		*eq = '\0';
		k = trim(s);
		v = trim(eq + 1);

		if (!cur) {
			if (strcmp(k, "dacp_id") == 0 && valid_dacp_id(v)) {
				for (int i = 0; i < 16; i++)
					st->dacp_id[i] = (char)toupper((unsigned char)v[i]);
				st->dacp_id[16] = '\0';
			} else if (strcmp(k, "dacp_id") == 0) {
				need_save = true;
			}
			continue;
		}

		if (strcmp(k, "name") == 0 && *v) {
			free(cur->name);
			cur->name = xstrdup(v);
		} else if (strcmp(k, "volume") == 0) {
			int vol = atoi(v);
			if (vol < 0)
				vol = 0;
			if (vol > 100)
				vol = 100;
			cur->volume = vol;
		} else if (strcmp(k, "auth") == 0 && *v) {
			free(cur->auth);
			cur->auth = xstrdup(v);
		} else if (strcmp(k, "password") == 0 && *v) {
			free(cur->password);
			cur->password = xstrdup(v);
		}
	}
	fclose(f);
	if (need_save)
		state_save(st);
	return st;
}

void state_free(struct state_store *st)
{
	struct state_device *d, *next;

	if (!st)
		return;
	for (d = st->devices; d; d = next) {
		next = d->next;
		free(d->id);
		free(d->name);
		free(d->auth);
		free(d->password);
		free(d);
	}
	free(st->path);
	free(st);
}

int state_save(const struct state_store *st)
{
	char tmp[4096];
	int fd;
	FILE *f;

	if (!st || !st->path)
		return -EINVAL;
	snprintf(tmp, sizeof(tmp), "%s.tmp", st->path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	if (fchmod(fd, 0600) < 0 || !(f = fdopen(fd, "w"))) {
		int err = errno;
		close(fd);
		unlink(tmp);
		return -err;
	}

	fprintf(f, "# pw-airplay speaker state and HomeKit pairing keys (mode 0600)\n");
	fprintf(f, "dacp_id = %s\n", st->dacp_id);

	for (const struct state_device *d = st->devices; d; d = d->next) {
		fprintf(f, "\n[device \"%s\"]\n", d->id);
		if (d->name && *d->name)
			fprintf(f, "name = %s\n", d->name);
		fprintf(f, "volume = %d\n", d->volume);
		if (d->auth && *d->auth)
			fprintf(f, "auth = %s\n", d->auth);
		if (d->password && *d->password)
			fprintf(f, "password = %s\n", d->password);
	}

	if (fclose(f) != 0 || rename(tmp, st->path) != 0) {
		int err = errno;
		unlink(tmp);
		return -err;
	}
	return 0;
}

const struct state_device *state_get(const struct state_store *st, const char *id)
{
	if (!st || !id)
		return NULL;
	for (const struct state_device *d = st->devices; d; d = d->next)
		if (strcasecmp(d->id, id) == 0)
			return d;
	return NULL;
}

int state_get_volume(const struct state_store *st, const char *id)
{
	const struct state_device *d = state_get(st, id);

	return d ? d->volume : STATE_DEFAULT_VOLUME;
}

void state_set_volume(struct state_store *st, const char *id, const char *name, int volume)
{
	struct state_device *d;

	if (!st || !id)
		return;
	if (volume < 0)
		volume = 0;
	if (volume > 100)
		volume = 100;
	d = ensure_device(st, id, name);
	if (d->volume == volume)
		return;
	d->volume = volume;
	state_save(st);
}

void state_set_auth(struct state_store *st, const char *id, const char *name, const char *auth)
{
	struct state_device *d;

	if (!st || !id)
		return;
	d = ensure_device(st, id, name);
	free(d->auth);
	d->auth = auth && *auth ? xstrdup(auth) : NULL;
	state_save(st);
}
