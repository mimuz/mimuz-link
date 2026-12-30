# mlink-port / mlink-bridge: mimuz-link client and bridge for Linux, on ta-link
#
#  ©2026 by D.F.Mac.@TripArts Music
#  Programmed by Claude Code
#
#  ver. history
#
#  - 2026/12/22 : Start Writing
#  - 2026/12/23 : Moved into the mimuz-link repository; ta-link from the submodule third_party/ta-link
#  - 2026/12/23 : make install / uninstall (programs and systemd units, see docs/linux.md)
#  - 2026/12/27 : ta-link 0.1.2 (no tl_ascon.c)
#  - 2026/12/30 : ta-link 0.1.5 (no change in this file)
#
# Uses the ta-link core and Linux HAL (TALINK, default: the submodule; run "git submodule update --init" first) and the
# mimuz-link packet format (libs/mimuz-link/src/mimuz_link_wire.h). Build on Linux:
#   make          build/mlink-port, build/mlink-bridge, build/test-seqmidi
#   make test     ALSA sequencer round trip (no radio)
#   make clean
#   sudo make install     programs into $(PREFIX)/bin, systemd units mlink-bridge@.service and mlink-port@.service
#   sudo make uninstall   (the state in /var/lib/mimuz-link is kept)
TALINK ?= ../third_party/ta-link
PREFIX ?= /usr/local
UNITDIR ?= /etc/systemd/system
WIRE = ../libs/mimuz-link/src
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -I$(WIRE) -I$(TALINK)/core/include -I$(TALINK)/port/linux/include
TLSRC = seqmidi.c $(TALINK)/core/src/ta_link.c $(TALINK)/port/linux/src/ta_link_linux.c \
        $(TALINK)/port/linux/src/ta_link_linux_dongle.c
DEPS = $(TLSRC) seqmidi.h $(WIRE)/mimuz_link_wire.h $(TALINK)/core/include/ta_link.h

all: build/mlink-port build/mlink-bridge build/test-seqmidi

build/mlink-port: mlink_port.c $(DEPS)
	@mkdir -p build
	$(CC) $(CFLAGS) mlink_port.c $(TLSRC) -o $@ -lpthread

build/mlink-bridge: mlink_bridge.c $(DEPS)
	@mkdir -p build
	$(CC) $(CFLAGS) mlink_bridge.c $(TLSRC) -o $@ -lpthread

build/test-seqmidi: test_seqmidi.c seqmidi.c seqmidi.h
	@mkdir -p build
	$(CC) $(CFLAGS) test_seqmidi.c seqmidi.c -o $@

test: build/test-seqmidi
	./build/test-seqmidi

clean:
	rm -rf build

install: build/mlink-port build/mlink-bridge
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(UNITDIR) $(DESTDIR)$(PREFIX)/share/doc/mimuz-link
	install -m 755 build/mlink-bridge build/mlink-port $(DESTDIR)$(PREFIX)/bin/
	sed 's|/usr/local/bin|$(PREFIX)/bin|' systemd/mlink-bridge@.service > $(DESTDIR)$(UNITDIR)/mlink-bridge@.service
	sed 's|/usr/local/bin|$(PREFIX)/bin|' systemd/mlink-port@.service > $(DESTDIR)$(UNITDIR)/mlink-port@.service
	install -m 644 ../LICENSE $(DESTDIR)$(PREFIX)/share/doc/mimuz-link/LICENSE
	install -m 644 $(TALINK)/LICENSE $(DESTDIR)$(PREFIX)/share/doc/mimuz-link/LICENSE-ta-link
	install -m 644 $(TALINK)/NOTICE $(DESTDIR)$(PREFIX)/share/doc/mimuz-link/NOTICE-ta-link
	if [ -z "$(DESTDIR)" ]; then systemctl daemon-reload; fi

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/mlink-bridge $(DESTDIR)$(PREFIX)/bin/mlink-port
	rm -f $(DESTDIR)$(UNITDIR)/mlink-bridge@.service $(DESTDIR)$(UNITDIR)/mlink-port@.service
	rm -rf $(DESTDIR)$(PREFIX)/share/doc/mimuz-link
	if [ -z "$(DESTDIR)" ]; then systemctl daemon-reload; fi

.PHONY: all test clean install uninstall
