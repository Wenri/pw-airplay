/* SPDX-License-Identifier: GPL-2.0-or-later */
/* pw-airplay - allocation helpers: out of memory is fatal, systemd restarts us */
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((noreturn))
static inline void oom_abort(void)
{
	fputs("pw-airplayd: out of memory\n", stderr);
	abort();
}

__attribute__((unused, noinline, malloc, returns_nonnull))
static void *xmalloc(size_t size)
{
	void *p = malloc(size ? size : 1);

	if (!p)
		oom_abort();
	return p;
}

__attribute__((unused, noinline, malloc, returns_nonnull))
static void *xcalloc(size_t n, size_t size)
{
	void *p = calloc(n ? n : 1, size ? size : 1);

	if (!p)
		oom_abort();
	return p;
}

__attribute__((unused, noinline, returns_nonnull))
static void *xrealloc(void *old, size_t size)
{
	void *p = realloc(old, size ? size : 1);

	if (!p)
		oom_abort();
	return p;
}

__attribute__((unused, noinline, malloc, returns_nonnull))
static char *xstrdup(const char *s)
{
	char *p = strdup(s);

	if (!p)
		oom_abort();
	return p;
}

/* Time since then. Timestamps taken on another thread can be slightly newer
 * than our "now", which must not wrap around to a huge interval. */
static inline uint64_t elapsed_ns(uint64_t now, uint64_t then)
{
	return now > then ? now - then : 0;
}
