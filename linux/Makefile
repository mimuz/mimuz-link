# mlink-port / mlink-bridge: mimuz-link client and bridge for Linux, on ta-link
#
#  ©2026 by D.F.Mac.@TripArts Music
#  Programmed by Claude Code
#
#  ver. history
#
#  - 2026/12/22 : Start Writing
#  - 2026/12/23 : Moved into the mimuz-link repository; ta-link from the submodule third_party/ta-link
#
# Uses the ta-link core and Linux HAL (TALINK, default: the submodule; run "git submodule update --init" first) and the
# mimuz-link packet format (libs/mimuz-link/src/mimuz_link_wire.h). Build on Linux:
#   make          build/mlink-port, build/mlink-bridge, build/test-seqmidi
#   make test     ALSA sequencer round trip (no radio)
#   make clean
TALINK ?= ../third_party/ta-link
WIRE = ../libs/mimuz-link/src
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -I$(WIRE) -I$(TALINK)/core/include -I$(TALINK)/port/linux/include
TLSRC = seqmidi.c $(TALINK)/core/src/ta_link.c $(TALINK)/core/src/tl_ascon.c $(TALINK)/port/linux/src/ta_link_linux.c \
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

.PHONY: all test clean
