/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - AirPlay 2 speaker discovery and grouping from mDNS
 *
 * Browses _airplay._tcp directly via Avahi (resolving IPv4 endpoints for
 * cliairplay's RTP/PTP sockets) and determines the outbound local interface IP
 * per speaker via a non-sending UDP route lookup so multi-VLAN hosts always
 * advertise and bind the right interface.
 *
 * For automated tests without real network speakers, setting
 * PW_AIRPLAY_TEST_SPEAKERS to a TSV file overrides Avahi discovery.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <avahi-client/client.h>
#include <avahi-client/lookup.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/thread-watch.h>

#include <pipewire/log.h>

#include "util.h"
#include "mdns.h"

/* AirPlay 2 feature bits (features=0xLOW,0xHIGH) */
#define AP2_FEAT_UNIFIED_MEDIA_CONTROL (1ULL << 38)
#define AP2_FEAT_HK_PAIRING            (1ULL << 46)
#define AP2_FEAT_COREUTILS_PAIRING     (1ULL << 48)
#define AP2_FEAT_MASK (AP2_FEAT_UNIFIED_MEDIA_CONTROL | AP2_FEAT_HK_PAIRING | AP2_FEAT_COREUTILS_PAIRING)

/* AirPlay status flag bits (flags=0x...) */
#define AP2_FLAG_PIN_REQUIRED      (1ULL << 3)
#define AP2_FLAG_PASSWORD_REQUIRED (1ULL << 7)
#define AP2_FLAG_LEGACY_PAIRING    (1ULL << 9)

struct service_ref {
	AvahiIfIndex iface;
	AvahiProtocol proto;
	struct service_ref *next;
};

struct entry {
	char *service_name;
	struct mdns_speaker sp;
	bool resolved;
	struct service_ref *refs;
	struct entry *next;
};

struct mdns {
	AvahiThreadedPoll *poll;
	AvahiClient *client;
	AvahiServiceBrowser *browser;
	pthread_mutex_t lock;
	struct entry *entries;
	char *test_file;
};

static void speaker_clear(struct mdns_speaker *s)
{
	free(s->id);
	free(s->name);
	free(s->address);
	free(s->local_address);
	free(s->model);
	free(s->txt);
	free(s->group);
	free(s->pair_id);
	memset(s, 0, sizeof(*s));
}

static void speaker_copy(struct mdns_speaker *dst, const struct mdns_speaker *src)
{
	memset(dst, 0, sizeof(*dst));
	dst->id = xstrdup(src->id);
	dst->name = xstrdup(src->name);
	dst->address = xstrdup(src->address);
	dst->local_address = src->local_address ? xstrdup(src->local_address) : NULL;
	dst->port = src->port;
	dst->model = src->model ? xstrdup(src->model) : NULL;
	dst->txt = src->txt ? xstrdup(src->txt) : NULL;
	dst->group = src->group ? xstrdup(src->group) : NULL;
	dst->pair_id = src->pair_id ? xstrdup(src->pair_id) : NULL;
	dst->leader = src->leader;
	dst->computer = src->computer;
	dst->requires_pin = src->requires_pin;
	dst->requires_password = src->requires_password;
}

void mdns_free_speakers(struct mdns_speaker *speakers, int n)
{
	for (int i = 0; i < n; i++)
		speaker_clear(&speakers[i]);
	free(speakers);
}

static char *txt_get(AvahiStringList *txt, const char *key)
{
	AvahiStringList *item = avahi_string_list_find(txt, key);
	char *k = NULL, *v = NULL, *res = NULL;

	if (item && avahi_string_list_get_pair(item, &k, &v, NULL) == 0 && v)
		res = xstrdup(v);
	avahi_free(k);
	avahi_free(v);
	return res;
}

static char *txt_join(AvahiStringList *txt)
{
	size_t cap = 512, len = 0;
	char *out = xmalloc(cap);

	out[0] = '\0';
	for (AvahiStringList *it = txt; it; it = avahi_string_list_get_next(it)) {
		const char *s = (const char *)avahi_string_list_get_text(it);
		size_t slen = avahi_string_list_get_size(it);

		if (!s || slen == 0 || memchr(s, '\0', slen))
			continue;
		if (len + slen + 2 > cap) {
			cap = (len + slen + 2) * 2;
			out = xrealloc(out, cap);
		}
		if (len > 0)
			out[len++] = ' ';
		memcpy(out + len, s, slen);
		len += slen;
		out[len] = '\0';
	}
	return out;
}

static uint64_t parse_features(const char *s)
{
	unsigned long long low = 0, high = 0;

	if (!s)
		return 0;
	if (sscanf(s, "0x%llx,0x%llx", &low, &high) == 2 ||
	    sscanf(s, "%llx,%llx", &low, &high) == 2)
		return ((uint64_t)high << 32) | (uint64_t)low;
	if (sscanf(s, "0x%llx", &low) == 1)
		return (uint64_t)low;
	return 0;
}

static uint64_t parse_hex_u64(const char *s)
{
	if (!s)
		return 0;
	return strtoull(s, NULL, 0);
}

static char *normalize_id(const char *deviceid, const char *fallback_name)
{
	const char *src = (deviceid && *deviceid) ? deviceid : fallback_name;
	char *out = xmalloc(strlen(src) + 1);
	size_t j = 0;

	for (const char *p = src; *p; p++) {
		if (*p == ':')
			continue;
		if (isalnum((unsigned char)*p) || *p == '-' || *p == '_')
			out[j++] = (char)tolower((unsigned char)*p);
	}
	if (j == 0) {
		free(out);
		return xstrdup("speaker");
	}
	out[j] = '\0';
	return out;
}

/* Kernel route lookup (no packet sent) to find the local IPv4 address reaching
 * remote_ip, so multi-VLAN hosts pass the exact --if / --publish-ip. */
static char *probe_local_ipv4(const char *remote_ip, uint16_t port)
{
	struct sockaddr_in dst = { 0 }, local = { 0 };
	socklen_t len = sizeof(local);
	char buf[INET_ADDRSTRLEN];
	int fd;

	dst.sin_family = AF_INET;
	dst.sin_port = htons(port ? port : 7000);
	if (inet_pton(AF_INET, remote_ip, &dst.sin_addr) != 1)
		return NULL;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return NULL;
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0 ||
	    getsockname(fd, (struct sockaddr *)&local, &len) < 0) {
		close(fd);
		return NULL;
	}
	close(fd);
	if (!inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)))
		return NULL;
	return xstrdup(buf);
}

static struct entry *find_or_create_entry(struct mdns *m, const char *service_name)
{
	struct entry *e;

	for (e = m->entries; e; e = e->next)
		if (strcmp(e->service_name, service_name) == 0)
			return e;
	e = xcalloc(1, sizeof(*e));
	e->service_name = xstrdup(service_name);
	e->next = m->entries;
	m->entries = e;
	return e;
}

static void add_ref(struct entry *e, AvahiIfIndex iface, AvahiProtocol proto)
{
	struct service_ref *r;

	for (r = e->refs; r; r = r->next)
		if (r->iface == iface && r->proto == proto)
			return;
	r = xcalloc(1, sizeof(*r));
	r->iface = iface;
	r->proto = proto;
	r->next = e->refs;
	e->refs = r;
}

static void remove_ref(struct mdns *m, const char *service_name,
		       AvahiIfIndex iface, AvahiProtocol proto)
{
	struct entry **ep;

	for (ep = &m->entries; *ep; ep = &(*ep)->next) {
		struct entry *e = *ep;
		struct service_ref **rp;

		if (strcmp(e->service_name, service_name) != 0)
			continue;
		for (rp = &e->refs; *rp; rp = &(*rp)->next) {
			if ((*rp)->iface == iface && (*rp)->proto == proto) {
				struct service_ref *dead = *rp;
				*rp = dead->next;
				free(dead);
				break;
			}
		}
		if (!e->refs) {
			*ep = e->next;
			free(e->service_name);
			speaker_clear(&e->sp);
			free(e);
		}
		return;
	}
}

static void on_resolve(AvahiServiceResolver *r, AvahiIfIndex iface, AvahiProtocol proto,
		       AvahiResolverEvent event, const char *name, const char *type,
		       const char *domain, const char *host, const AvahiAddress *addr,
		       uint16_t port, AvahiStringList *txt, AvahiLookupResultFlags flags,
		       void *data)
{
	struct mdns *m = data;

	if (event == AVAHI_RESOLVER_FOUND && addr && addr->proto == AVAHI_PROTO_INET) {
		char ip[AVAHI_ADDRESS_STR_MAX];
		char *feat_str = txt_get(txt, "features");
		char *ft_str = feat_str ? NULL : txt_get(txt, "ft");
		char *flags_str = txt_get(txt, "flags");
		char *sf_str = flags_str ? NULL : txt_get(txt, "sf");
		char *pw_str = txt_get(txt, "pw");
		char *devid = txt_get(txt, "deviceid");
		char *igl = txt_get(txt, "igl");
		char *model = txt_get(txt, "model");
		uint64_t feat = parse_features(feat_str ? feat_str : ft_str);
		uint64_t st_flags = parse_hex_u64(flags_str ? flags_str : sf_str);

		if ((feat & AP2_FEAT_MASK) && avahi_address_snprint(ip, sizeof(ip), addr)) {
			struct mdns_speaker sp = { 0 };
			struct entry *e;
			bool logged = false;

			sp.id = normalize_id(devid, name);
			sp.name = xstrdup(name);
			sp.address = xstrdup(ip);
			sp.local_address = probe_local_ipv4(ip, port);
			sp.port = port;
			sp.model = model;
			model = NULL;
			sp.txt = txt_join(txt);
			sp.group = txt_get(txt, "gpn");
			sp.pair_id = txt_get(txt, "tsid");
			sp.leader = !igl || strcmp(igl, "1") == 0;
			sp.computer = sp.model &&
				      (strncmp(sp.model, "Mac", 3) == 0 ||
				       strncmp(sp.model, "iMac", 4) == 0);
			sp.requires_pin = (st_flags & (AP2_FLAG_PIN_REQUIRED | AP2_FLAG_LEGACY_PAIRING)) != 0;
			sp.requires_password = (st_flags & AP2_FLAG_PASSWORD_REQUIRED) != 0 ||
						(pw_str && strcasecmp(pw_str, "true") == 0);

			pthread_mutex_lock(&m->lock);
			e = find_or_create_entry(m, name);
			add_ref(e, iface, proto);
			logged = !e->resolved || strcmp(e->sp.address, sp.address) != 0;
			speaker_clear(&e->sp);
			e->sp = sp;
			e->resolved = true;
			pthread_mutex_unlock(&m->lock);

			if (logged)
				pw_log_info("mdns: '%s' (%s:%u via %s) group '%s' pair %s%s%s",
					    name, ip, port,
					    sp.local_address ? sp.local_address : "auto",
					    sp.group ? sp.group : "-",
					    sp.pair_id ? sp.pair_id : "-",
					    sp.leader ? " (leader)" : "",
					    sp.computer ? " (computer)" : "");
		}
		free(feat_str);
		free(ft_str);
		free(flags_str);
		free(sf_str);
		free(pw_str);
		free(devid);
		free(igl);
		free(model);
	}
	avahi_service_resolver_free(r);
}

static void on_browse(AvahiServiceBrowser *b, AvahiIfIndex iface, AvahiProtocol proto,
		      AvahiBrowserEvent event, const char *name, const char *type,
		      const char *domain, AvahiLookupResultFlags flags, void *data)
{
	struct mdns *m = data;

	switch (event) {
	case AVAHI_BROWSER_NEW:
		pthread_mutex_lock(&m->lock);
		add_ref(find_or_create_entry(m, name), iface, proto);
		pthread_mutex_unlock(&m->lock);
		/* Request AVAHI_PROTO_INET target resolution so cliairplay gets an IPv4 host */
		if (!avahi_service_resolver_new(m->client, iface, proto, name, type, domain,
						AVAHI_PROTO_INET, 0, on_resolve, m))
			pw_log_warn("mdns: can't resolve '%s': %s", name,
				    avahi_strerror(avahi_client_errno(m->client)));
		break;
	case AVAHI_BROWSER_REMOVE:
		pthread_mutex_lock(&m->lock);
		remove_ref(m, name, iface, proto);
		pthread_mutex_unlock(&m->lock);
		break;
	case AVAHI_BROWSER_FAILURE:
		pw_log_warn("mdns: browser failure: %s", avahi_strerror(avahi_client_errno(m->client)));
		break;
	default:
		break;
	}
}

static void on_client(AvahiClient *c, AvahiClientState state, void *data)
{
	struct mdns *m = data;

	m->client = c;
	switch (state) {
	case AVAHI_CLIENT_S_RUNNING:
		if (!m->browser)
			m->browser = avahi_service_browser_new(c, AVAHI_IF_UNSPEC, AVAHI_PROTO_UNSPEC,
							       "_airplay._tcp", NULL, 0, on_browse, m);
		break;
	case AVAHI_CLIENT_FAILURE:
		pw_log_warn("mdns: avahi failure: %s", avahi_strerror(avahi_client_errno(c)));
		break;
	default:
		break;
	}
}

/* Test hook: tab-separated lines:
 * id \t name \t address \t port \t group \t pair_id \t leader(0/1) \t computer(0/1) */
static int load_test_speakers(const char *path, struct mdns_speaker **speakers)
{
	struct mdns_speaker *list;
	int n = 0, cap = 0;
	char line[1024];
	FILE *f = fopen(path, "r");

	if (!f) {
		*speakers = NULL;
		return 0;
	}
	while (fgets(line, sizeof(line), f))
		if (line[0] != '\0' && line[0] != '\n' && line[0] != '#')
			cap++;
	if (cap == 0) {
		fclose(f);
		*speakers = NULL;
		return 0;
	}
	rewind(f);
	list = xcalloc((size_t)cap, sizeof(*list));

	while (n < cap && fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		char *cols[8] = { 0 };
		char *save = NULL, *tok;
		int c = 0;
		struct mdns_speaker *sp;

		if (nl)
			*nl = '\0';
		if (line[0] == '\0' || line[0] == '#')
			continue;
		for (tok = strtok_r(line, "\t", &save); tok && c < 8; tok = strtok_r(NULL, "\t", &save))
			cols[c++] = tok;
		if (c < 4)
			continue;

		sp = &list[n++];
		sp->id = xstrdup(cols[0]);
		sp->name = xstrdup(cols[1]);
		sp->address = xstrdup(cols[2]);
		sp->local_address = xstrdup("127.0.0.1");
		sp->port = (uint16_t)atoi(cols[3]);
		sp->model = xstrdup(c > 7 && atoi(cols[7]) ? "Mac14,2" : "AudioAccessory6,1");
		sp->txt = xstrdup("features=0x4A7FCA00,0x3C354BD0 flags=0x4");
		if (c > 4 && strcmp(cols[4], "-") != 0 && *cols[4])
			sp->group = xstrdup(cols[4]);
		if (c > 5 && strcmp(cols[5], "-") != 0 && *cols[5])
			sp->pair_id = xstrdup(cols[5]);
		sp->leader = c <= 6 || atoi(cols[6]) != 0;
		sp->computer = c > 7 && atoi(cols[7]) != 0;
	}
	fclose(f);
	*speakers = list;
	return n;
}

struct mdns *mdns_new(void)
{
	const char *test_file = getenv("PW_AIRPLAY_TEST_SPEAKERS");
	struct mdns *m = xcalloc(1, sizeof(*m));
	int err;

	pthread_mutex_init(&m->lock, NULL);
	if (test_file && *test_file) {
		m->test_file = xstrdup(test_file);
		return m;
	}

	m->poll = avahi_threaded_poll_new();
	if (!m->poll)
		goto fail;

	avahi_threaded_poll_lock(m->poll);
	m->client = avahi_client_new(avahi_threaded_poll_get(m->poll), AVAHI_CLIENT_NO_FAIL,
				     on_client, m, &err);
	avahi_threaded_poll_unlock(m->poll);
	if (!m->client) {
		pw_log_warn("mdns: %s", avahi_strerror(err));
		goto fail;
	}
	avahi_threaded_poll_start(m->poll);
	return m;

fail:
	mdns_free(m);
	return NULL;
}

void mdns_free(struct mdns *m)
{
	struct entry *e, *next;

	if (!m)
		return;
	if (m->poll)
		avahi_threaded_poll_stop(m->poll);
	if (m->client)
		avahi_client_free(m->client);
	if (m->poll)
		avahi_threaded_poll_free(m->poll);
	for (e = m->entries; e; e = next) {
		struct service_ref *r, *rnext;

		next = e->next;
		for (r = e->refs; r; r = rnext) {
			rnext = r->next;
			free(r);
		}
		free(e->service_name);
		speaker_clear(&e->sp);
		free(e);
	}
	free(m->test_file);
	pthread_mutex_destroy(&m->lock);
	free(m);
}

int mdns_get_speakers(struct mdns *m, struct mdns_speaker **speakers)
{
	struct mdns_speaker *list = NULL;
	int n = 0, cap = 0;

	*speakers = NULL;
	if (!m)
		return 0;
	if (m->test_file)
		return load_test_speakers(m->test_file, speakers);

	pthread_mutex_lock(&m->lock);
	for (struct entry *e = m->entries; e; e = e->next)
		if (e->resolved)
			cap++;
	if (cap > 0)
		list = xcalloc((size_t)cap, sizeof(*list));
	for (struct entry *e = m->entries; e && n < cap; e = e->next) {
		bool dup = false;

		if (!e->resolved)
			continue;
		for (int i = 0; i < n; i++)
			if (strcmp(list[i].id, e->sp.id) == 0) {
				dup = true;
				break;
			}
		if (dup)
			continue;
		speaker_copy(&list[n++], &e->sp);
	}
	pthread_mutex_unlock(&m->lock);
	*speakers = list;
	return n;
}
