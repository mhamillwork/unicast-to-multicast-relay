# SPDX-License-Identifier: MIT

CC	?= gcc
WINCC	?= x86_64-w64-mingw32-gcc
PREFIX	?= /usr/local
BINDIR	:= bin
OBJDIR	:= build
WINOBJDIR := build-win

CFLAGS	:= -std=gnu11 -O2 -g \
	   -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	   -Wmissing-prototypes -Wformat=2 -Wundef -Wcast-qual \
	   -D_GNU_SOURCE -Iinclude
LDFLAGS	:=

WINCFLAGS := -std=gnu11 -O2 \
	     -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	     -Wmissing-prototypes -Wformat=2 -Wundef -Wcast-qual \
	     -D_WIN32_WINNT=0x0600 -Iinclude
WINLDFLAGS := -lws2_32 -ladvapi32 -liphlpapi

CORE_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net.c \
	src/gp_config.c

DAEMON_SRCS := \
	$(CORE_SRCS) \
	src/gp_discover.c \
	src/gp_igmp.c \
	src/gp_reflector.c \
	src/gp_gateway.c \
	src/gp_tun_linux.c \
	src/main.c

CTL_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net.c \
	src/gpctl.c

WIN_DAEMON_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net_win32.c \
	src/gp_config.c \
	src/gp_igmp.c \
	src/gp_gateway_win32.c \
	src/gp_tun_win32.c \
	src/main.c

WIN_CTL_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net_win32.c \
	src/gpctl.c

DAEMON_OBJS := $(patsubst src/%.c,$(OBJDIR)/%.o,$(DAEMON_SRCS))
CTL_OBJS    := $(patsubst src/%.c,$(OBJDIR)/%.o,$(CTL_SRCS))
CORE_OBJS   := $(patsubst src/%.c,$(OBJDIR)/%.o,$(CORE_SRCS))

WIN_DAEMON_OBJS := $(patsubst src/%.c,$(WINOBJDIR)/%.o,$(WIN_DAEMON_SRCS))
WIN_CTL_OBJS    := $(patsubst src/%.c,$(WINOBJDIR)/%.o,$(WIN_CTL_SRCS))

TARGET_DAEMON := $(BINDIR)/group-plane
TARGET_CTL    := $(BINDIR)/gpctl
TARGET_DUMMY  := $(BINDIR)/mcast-dummy-driver
TARGET_WIN_DAEMON := $(BINDIR)/group-plane.exe
TARGET_WIN_CTL    := $(BINDIR)/gpctl.exe
TARGET_WIN_DUMMY  := $(BINDIR)/mcast-dummy-driver.exe

TEST_BINS := $(OBJDIR)/test_proto $(OBJDIR)/test_config $(OBJDIR)/test_log $(OBJDIR)/test_igmp

.PHONY: all windows clean test test-unit test-e2e test-tun test-qemu sanitize install uninstall

all: $(TARGET_DAEMON) $(TARGET_CTL) $(TARGET_DUMMY)

windows: $(TARGET_WIN_DAEMON) $(TARGET_WIN_CTL) $(TARGET_WIN_DUMMY)

$(BINDIR) $(OBJDIR) $(WINOBJDIR):
	mkdir -p $@

$(OBJDIR)/%.o: src/%.c | $(OBJDIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(WINOBJDIR)/%.o: src/%.c | $(WINOBJDIR)
	$(WINCC) $(WINCFLAGS) -c -o $@ $<

$(TARGET_DAEMON): $(DAEMON_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_CTL): $(CTL_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_DUMMY): tests/mcast_dummy_driver.c $(OBJDIR)/gp_log.o $(OBJDIR)/gp_net.o | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_WIN_DAEMON): $(WIN_DAEMON_OBJS) | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(TARGET_WIN_CTL): $(WIN_CTL_OBJS) | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(TARGET_WIN_DUMMY): tests/mcast_dummy_driver.c $(WINOBJDIR)/gp_log.o $(WINOBJDIR)/gp_net_win32.o | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(OBJDIR)/test_proto: tests/test_proto.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_config: tests/test_config.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_log: tests/test_log.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_igmp: tests/test_igmp.c $(OBJDIR)/gp_igmp.o | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/tun-probe: tests/tun_probe.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

test-unit: $(TEST_BINS)
	./$(OBJDIR)/test_proto
	./$(OBJDIR)/test_config
	./$(OBJDIR)/test_log
	./$(OBJDIR)/test_igmp

test-e2e: all
	bash tests/test_e2e.sh

test-tun:
	bash tests/test_tun_e2e.sh

test-qemu:
	bash tests/qemu/test-qemu-vm.sh

test: test-unit test-e2e

sanitize:
	$(MAKE) OBJDIR=build-san BINDIR=bin-san \
		CFLAGS="$(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined" test-unit
	$(MAKE) OBJDIR=build-san BINDIR=bin-san \
		CFLAGS="$(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined" all
	BIN_DIR=bin-san bash tests/test_e2e.sh
	rm -rf build-san bin-san

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(TARGET_DAEMON) $(DESTDIR)$(PREFIX)/bin/group-plane
	install -m 0755 $(TARGET_CTL) $(DESTDIR)$(PREFIX)/bin/gpctl

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/group-plane $(DESTDIR)$(PREFIX)/bin/gpctl

clean:
	rm -rf $(OBJDIR) $(WINOBJDIR) $(BINDIR)
