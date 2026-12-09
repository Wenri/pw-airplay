PREFIX ?= $(HOME)/.local
CLIAIRPLAY_BIN ?= cliairplay
PKG_CONFIG ?= pkg-config
PKGS = libpipewire-0.3 libcurl avahi-client libsystemd
CFLAGS ?= -O2 -g
ALL_CFLAGS = $(CFLAGS) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
	     -DCLIAIRPLAY_BIN='"$(CLIAIRPLAY_BIN)"' \
	     $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS = $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm -lpthread

SRCS = src/pw-airplayd.c src/sink.c src/engine.c src/backend.c src/state.c \
       src/config.c src/mdns.c src/mpris.c src/nowplaying.c
OBJS = $(SRCS:.c=.o)

all: pw-airplayd

pw-airplayd: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

src/%.o: src/%.c src/*.h
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

install: pw-airplayd
	install -Dm755 pw-airplayd $(DESTDIR)$(PREFIX)/bin/pw-airplayd

clean:
	rm -f pw-airplayd $(OBJS)

.PHONY: all install clean
