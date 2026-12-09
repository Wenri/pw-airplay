/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - AirPlay 2 speaker discovery and grouping from mDNS */
#pragma once

#include <stdbool.h>
#include <stdint.h>

struct mdns;

struct mdns_speaker {
	char *id;		/* normalized lowercase hex deviceid (e.g. "dec34dd990ee") */
	char *name;		/* mDNS service name (e.g. "PodLeft") */
	char *address;		/* IPv4 address (e.g. "192.168.2.185") */
	char *local_address;	/* local interface IPv4 reaching address (e.g. "192.168.2.144") */
	uint16_t port;		/* AirPlay RTSP port (typically 7000) */
	char *model;		/* "model" TXT (e.g. "AudioAccessory6,1") */
	char *txt;		/* space-separated key=value TXT records for cliairplay --txt */
	char *group;		/* "gpn" group/pair name, or NULL */
	char *pair_id;		/* "tsid" HomePod stereo pair UUID, or NULL */
	bool leader;		/* leads its pair ("igl" absent or "1") */
	bool computer;		/* Mac / iMac AirPlay receiver */
	bool requires_pin;	/* status flags require PIN pair-setup */
	bool requires_password;	/* status flags / pw require password */
};

struct mdns *mdns_new(void);
void mdns_free(struct mdns *m);

/* Deep-copied snapshot of currently discovered AirPlay 2 speakers. Free with
 * mdns_free_speakers(). */
int mdns_get_speakers(struct mdns *m, struct mdns_speaker **speakers);
void mdns_free_speakers(struct mdns_speaker *speakers, int n);
