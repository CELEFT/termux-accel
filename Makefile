# termux-accel - build
#
# SPDX-License-Identifier: MIT
#
#   make                 build acceld, accel-probe, accel-client
#   make HAVE_MEDIANDK=1 additionally compile the MediaCodec backend
#   make install         install binaries + lifecycle scripts into $(PREFIX)/bin
#   make check           cheap sanity pass (registry, endpoint, probe usage)
#   make clean

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
CFLAGS  += -Iinclude
LDFLAGS ?=

# The MediaCodec backend needs the NDK's libmediandk.  It is off by default
# because it cannot build on a plain Linux host; turn it on on-device or in
# an NDK cross build.
HAVE_MEDIANDK ?= 0

PREFIX  ?= /data/data/com.termux/files/usr
BINDIR  ?= $(PREFIX)/bin

BUILD   := build
OBJ     := $(BUILD)/obj
SRC     := src
SCRIPTS := scripts

LIBOBJS := $(OBJ)/tva.o $(OBJ)/accel.o $(OBJ)/accel_umm.o $(OBJ)/accel_cfg.o \
           $(OBJ)/accel_dmabuf.o
BINS    := $(BUILD)/acceld $(BUILD)/accel-probe $(BUILD)/accel-client

ifeq ($(HAVE_MEDIANDK),1)
CFLAGS  += -DHAVE_MEDIANDK -DHAVE_AHB
LDFLAGS += -lmediandk -landroid
LIBOBJS += $(OBJ)/backend_mediacodec.o $(OBJ)/backend_mediacodec_enc.o
endif

.PHONY: all install check clean

all: $(BINS)

$(OBJ):
	mkdir -p $(OBJ)

$(BUILD):
	mkdir -p $(BUILD)

$(OBJ)/%.o: $(SRC)/%.c include/tva.h include/accel.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/accel_dmabuf.o: $(SRC)/accel_dmabuf.h
$(OBJ)/acceld.o: $(SRC)/accel_dmabuf.h

$(BUILD)/acceld: $(OBJ)/acceld.o $(LIBOBJS) | $(BUILD)
	$(CC) $^ -o $@ $(LDFLAGS)

$(BUILD)/accel-probe: $(OBJ)/probe.o $(LIBOBJS) | $(BUILD)
	$(CC) $^ -o $@ $(LDFLAGS)

$(BUILD)/accel-client: $(OBJ)/client.o $(LIBOBJS) | $(BUILD)
	$(CC) $^ -o $@ $(LDFLAGS)

# ---- install -------------------------------------------------------------
install: all
	install -d $(DESTDIR)$(BINDIR)
	install -m700 $(BUILD)/acceld        $(DESTDIR)$(BINDIR)/acceld
	install -m700 $(BUILD)/accel-probe   $(DESTDIR)$(BINDIR)/accel-probe
	install -m700 $(BUILD)/accel-client  $(DESTDIR)$(BINDIR)/accel-client
	install -m700 $(SCRIPTS)/termux-accel-start.sh    $(DESTDIR)$(BINDIR)/termux-accel-start
	install -m700 $(SCRIPTS)/termux-accel-stop.sh     $(DESTDIR)$(BINDIR)/termux-accel-stop
	install -m700 $(SCRIPTS)/termux-accel-watchdog.sh $(DESTDIR)$(BINDIR)/termux-accel-watchdog
	@echo "installed.  next: termux-accel-start"

# ---- check ---------------------------------------------------------------
check: all syntax-backends test-umm test-cfg
	$(BUILD)/acceld --print-endpoint
	$(BUILD)/acceld --list-backends
	$(BUILD)/accel-probe --help >/dev/null && echo "probe usage OK"
	$(BUILD)/accel-client --help >/dev/null && echo "client usage OK"
	@bash scripts/check-backend-syntax.sh

# Experimental UMM unit test: pure POSIX, no device needed.
test-umm: | $(BUILD)
	$(CC) $(CFLAGS) -o $(BUILD)/accel_umm_test tests/accel_umm_test.c \
	    src/accel_umm.c -lpthread
	$(BUILD)/accel_umm_test
.PHONY: test-umm

# Configuration file parser unit test: pure C, no device needed.
test-cfg: | $(BUILD)
	$(CC) $(CFLAGS) -o $(BUILD)/accel_cfg_test tests/accel_cfg_test.c \
	    src/accel_cfg.c
	$(BUILD)/accel_cfg_test
.PHONY: test-cfg

# Typecheck the on-device backends without an NDK, using stub headers.  Keeps
# backend_*.c from rotting in the tree until someone cross-builds it.
# Spellchecker, not a test: see scripts/check-backend-syntax.sh.
syntax-backends:
	@bash scripts/check-backend-syntax.sh

clean:
	rm -rf $(BUILD)
