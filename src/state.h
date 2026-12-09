/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - persistent speaker volume and HomeKit pairing store */
#pragma once

#include <stdbool.h>

#define STATE_DEFAULT_VOLUME 35

struct state_device {
	char *id;
	char *name;
	int volume;		/* 0-100 */
	char *auth;		/* 192-char hex HAP credentials, or NULL */
	char *password;		/* optional AirPlay password, or NULL */
	struct state_device *next;
};

struct state_store {
	char *path;
	char dacp_id[17];	/* 16 uppercase hex chars + NUL */
	struct state_device *devices;
};

struct state_store *state_load(const char *path);
void state_free(struct state_store *st);
int state_save(const struct state_store *st);

const struct state_device *state_get(const struct state_store *st, const char *id);
int state_get_volume(const struct state_store *st, const char *id);
void state_set_volume(struct state_store *st, const char *id, const char *name, int volume);
void state_set_auth(struct state_store *st, const char *id, const char *name, const char *auth);
