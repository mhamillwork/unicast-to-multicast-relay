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
	src/gp_bridge.c \
	src/main.c

IGMPD_SRCS := \
	src/gp_log.c \
	src/gp_proto.c \
	src/gp_net.c \
	src/gp_igmp.c \
	src/gp_mcast_ctrl.c \
	src/gp_cilium_maps.c \
	src/gp_http.c \
	src/gp_igmpd.c

INJECT_SRCS := \
	src/gp_log.c \
	src/gp_inject.c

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
IGMPD_OBJS  := $(patsubst src/%.c,$(OBJDIR)/%.o,$(IGMPD_SRCS))
INJECT_OBJS := $(patsubst src/%.c,$(OBJDIR)/%.o,$(INJECT_SRCS))

WIN_DAEMON_OBJS := $(patsubst src/%.c,$(WINOBJDIR)/%.o,$(WIN_DAEMON_SRCS))
WIN_CTL_OBJS    := $(patsubst src/%.c,$(WINOBJDIR)/%.o,$(WIN_CTL_SRCS))

TARGET_DAEMON := $(BINDIR)/group-plane
TARGET_CTL    := $(BINDIR)/gpctl
TARGET_DUMMY  := $(BINDIR)/mcast-dummy-driver
TARGET_IGMPD  := $(BINDIR)/gp-igmp
TARGET_INJECT := $(BINDIR)/gp-inject
TARGET_WIN_DAEMON := $(BINDIR)/group-plane.exe
TARGET_WIN_CTL    := $(BINDIR)/gpctl.exe
TARGET_WIN_DUMMY  := $(BINDIR)/mcast-dummy-driver.exe

TEST_BINS := $(OBJDIR)/test_proto $(OBJDIR)/test_config $(OBJDIR)/test_log $(OBJDIR)/test_igmp $(OBJDIR)/test_mcast_ctrl $(OBJDIR)/test_inject $(OBJDIR)/fuzz_decode

.PHONY: all windows clean test test-unit test-fuzz test-local test-matrix test-perf test-qemu test-sidecar test-cilium test-windows test-azure sanitize coverage install uninstall

all: $(TARGET_DAEMON) $(TARGET_CTL) $(TARGET_DUMMY) $(TARGET_IGMPD) $(TARGET_INJECT)

windows: $(TARGET_WIN_DAEMON) $(TARGET_WIN_CTL) $(TARGET_WIN_DUMMY)

$(BINDIR) $(OBJDIR) $(WINOBJDIR):
	mkdir -p $@

HDRS := $(wildcard include/*.h)

$(OBJDIR)/%.o: src/%.c $(HDRS) | $(OBJDIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(WINOBJDIR)/%.o: src/%.c | $(WINOBJDIR)
	$(WINCC) $(WINCFLAGS) -c -o $@ $<

$(TARGET_DAEMON): $(DAEMON_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_CTL): $(CTL_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_DUMMY): tests/mcast_dummy_driver.c $(OBJDIR)/gp_log.o $(OBJDIR)/gp_net.o | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(TARGET_IGMPD): $(IGMPD_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ -lssl -lcrypto

$(TARGET_INJECT): $(INJECT_OBJS) | $(BINDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ -lssl -lcrypto

$(TARGET_WIN_DAEMON): $(WIN_DAEMON_OBJS) | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(TARGET_WIN_CTL): $(WIN_CTL_OBJS) | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(TARGET_WIN_DUMMY): tests/mcast_dummy_driver.c $(WINOBJDIR)/gp_log.o $(WINOBJDIR)/gp_net_win32.o | $(BINDIR)
	$(WINCC) $(WINCFLAGS) -o $@ $^ $(WINLDFLAGS)

$(OBJDIR)/test_proto: tests/unit/test_proto.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_config: tests/unit/test_config.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_log: tests/unit/test_log.c $(CORE_OBJS) | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_igmp: tests/unit/test_igmp.c $(OBJDIR)/gp_igmp.o | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/test_mcast_ctrl: tests/unit/test_mcast_ctrl.c $(OBJDIR)/gp_mcast_ctrl.o $(OBJDIR)/gp_igmp.o $(OBJDIR)/gp_proto.o | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/gp_inject_test.o: src/gp_inject.c $(HDRS) | $(OBJDIR)
	$(CC) $(CFLAGS) -DGP_INJECT_NO_MAIN -c -o $@ $<

$(OBJDIR)/test_inject: tests/unit/test_inject.c $(OBJDIR)/gp_inject_test.o | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/fuzz_decode: tests/fuzz/fuzz_decode.c $(CORE_OBJS) $(OBJDIR)/gp_igmp.o | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(OBJDIR)/tun-probe: tests/tun_probe.c | $(OBJDIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

test-unit: $(OBJDIR)/test_proto $(OBJDIR)/test_config $(OBJDIR)/test_log $(OBJDIR)/test_igmp $(OBJDIR)/test_mcast_ctrl $(OBJDIR)/test_inject
	./$(OBJDIR)/test_proto
	./$(OBJDIR)/test_config
	./$(OBJDIR)/test_log
	./$(OBJDIR)/test_igmp
	./$(OBJDIR)/test_mcast_ctrl
	./$(OBJDIR)/test_inject

test-fuzz: $(OBJDIR)/fuzz_decode
	./$(OBJDIR)/fuzz_decode

test-local: all
	python3 tests/local/cloud_pair.py

test-matrix: $(OBJDIR)/tun-probe
	python3 tests/local/matrix.py

test-perf: all
	python3 tests/perf/resources.py

test-qemu: all $(OBJDIR)/tun-probe
	python3 tests/qemu/run.py

test: test-unit test-fuzz test-local test-matrix test-perf

test-sidecar:
	python3 tests/cluster/sidecar/run.py

test-cilium:
	python3 tests/cluster/cilium/run.py

test-windows:
	@echo "Run tests/windows/accept.ps1 on the Windows VM after the service is installed."

test-azure:
	bash tests/azure/accept.sh

sanitize:
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	ASAN_OPTIONS=abort_on_error=1:detect_leaks=1 \
	$(MAKE) OBJDIR=build-san BINDIR=bin-san \
		CFLAGS="$(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined" test-unit test-fuzz
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	ASAN_OPTIONS=abort_on_error=1:detect_leaks=1 \
	$(MAKE) OBJDIR=build-san BINDIR=bin-san \
		CFLAGS="$(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined" all
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	ASAN_OPTIONS=abort_on_error=1:detect_leaks=1 \
	BIN_DIR=bin-san python3 tests/local/cloud_pair.py
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	ASAN_OPTIONS=abort_on_error=1:detect_leaks=1 \
	BIN_DIR=bin-san python3 tests/perf/resources.py
	rm -rf build-san bin-san

coverage:
	$(MAKE) OBJDIR=build-cov BINDIR=bin-cov \
		CFLAGS="$(CFLAGS) --coverage -O0" \
		LDFLAGS="--coverage" test-unit
	gcov -o build-cov src/*.c >/dev/null || true
	@echo "gcov notes are in build-cov/; .gcov files are in the working directory"

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 $(TARGET_DAEMON) $(DESTDIR)$(PREFIX)/bin/group-plane
	install -m 0755 $(TARGET_CTL) $(DESTDIR)$(PREFIX)/bin/gpctl
	install -m 0755 $(TARGET_IGMPD) $(DESTDIR)$(PREFIX)/bin/gp-igmp
	install -m 0755 $(TARGET_INJECT) $(DESTDIR)$(PREFIX)/bin/gp-inject

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/group-plane $(DESTDIR)$(PREFIX)/bin/gpctl $(DESTDIR)$(PREFIX)/bin/gp-igmp $(DESTDIR)$(PREFIX)/bin/gp-inject

clean:
	rm -rf $(OBJDIR) $(WINOBJDIR) $(BINDIR) build-san bin-san build-cov bin-cov *.gcov
