# SPDX-License-Identifier: MIT

CC	?= gcc
PREFIX	?= /usr/local
BINDIR	:= bin
OBJDIR	:= build

CFLAGS	:= -std=gnu11 -O2 -g \
	   -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	   -Wmissing-prototypes -Wformat=2 -Wundef -Wcast-qual \
	   -D_GNU_SOURCE -Iinclude
LDFLAGS	:=

CORE_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net.c \
	src/gp_config.c

DAEMON_SRCS := \
	$(CORE_SRCS) \
	src/gp_reflector.c \
	src/gp_gateway.c \
	src/main.c

CTL_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net.c \
	src/gpctl.c

DAEMON_OBJS := $(patsubst src/%.c,$(OBJDIR)/%.o,$(DAEMON_SRCS))
CTL_OBJS    := $(patsubst src/%.c,$(OBJDIR)/%.o,$(CTL_SRCS))
CORE_OBJS   := $(patsubst src/%.c,$(OBJDIR)/%.o,$(CORE_SRCS))

TARGET_DAEMON := $(BINDIR)/group-plane
TARGET_CTL    := $(BINDIR)/gpctl

TEST_BINS := $(OBJDIR)/test_proto $(OBJDIR)/test_config

.PHONY: all clean test test-unit test-e2e sanitize install uninstall

all: $(TARGET_DAEMON) $(TARGET_CTL)

$(BINDIR) $(OBJDIR):
	mkdir -p $@

$(OBJDIR)/%.o: src/%.c | $(OBJDIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(TARGET_DAEMON): $(DAEMON_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_CTL): $(CTL_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_proto: tests/test_proto.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_config: tests/test_config.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

test-unit: $(TEST_BINS)
	./$(OBJDIR)/test_proto
	./$(OBJDIR)/test_config

test-e2e: all
	bash tests/test_e2e.sh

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
	rm -rf $(OBJDIR) $(BINDIR)
