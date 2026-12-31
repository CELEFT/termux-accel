# termux-accel VA-API driver
#
# SPDX-License-Identifier: MIT
#
#   make            build tva_drv_video.so
#   make check      verify the entry point and load it with vainfo
#   make install    copy into $(DESTDIR)$(DRVDIR)
#
# The driver is container-side: it is built with the HOST compiler for the
# container's libc, NOT with the NDK.  Only the daemon (../src) is cross-built.

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
CFLAGS  += -I../include -fPIC
LDLIBS  ?=
DRVDIR  ?= /usr/lib/$(shell $(CC) -dumpmachine)/dri

OBJ     := obj
TARGET  := tva_drv_video.so
OBJS    := $(OBJ)/tva_va.o $(OBJ)/tva_link.o $(OBJ)/tva_va_stubs.o \
           $(OBJ)/tva_h264_sps.o $(OBJ)/tva_vp8_frame.o \
           $(OBJ)/tva_hevc_parse.o $(OBJ)/tva_hevc_ps.o \
           $(OBJ)/tva_av1_stream.o $(OBJ)/tva_h264_slice.o $(OBJ)/tva.o

.PHONY: all check install smoke clean

all: $(TARGET)

$(OBJ):
	mkdir -p $(OBJ)

# src/tva.c is the shared client half of the protocol (rings, eventfd,
# SCM_RIGHTS).  Compiling it here means the driver and the daemon agree on the
# ring layout by construction rather than by two copies of a comment.
$(OBJ)/tva.o: ../src/tva.c ../include/tva.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/%.o: %.c tva_va.h ../include/tva.h ../include/accel.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# Header-only dependencies the generic pattern cannot know about.  The AV1
# stream mapper is pulled in by both the driver and its own test.
$(OBJ)/tva_av1_stream.o: tva_av1_stream.h
$(OBJ)/tva_va.o: tva_av1_stream.h tva_h264_slice.h

# -lX11 is for vaPutSurface (presents NV12 surfaces to an X11 drawable via
# ctx->native_dpy, which libva's X11 vaGetDisplay() stores there).
$(TARGET): $(OBJS)
	$(CC) -shared -o $@ $^ -lX11 $(LDLIBS)

# The symbol name libva looks for is formatted from ITS OWN VA_MAJOR/MINOR, so
# check that we exported the expected ones rather than assuming.
check: $(TARGET)
	@echo "entry points exported:"
	@nm -D --defined-only $(TARGET) | grep -o '__vaDriverInit[A-Za-z0-9_]*' | sort | sed 's/^/  /'
	@echo "driver loads (LIBVA_DRIVER_NAME=tva):"
	@LIBVA_DRIVERS_PATH=$(CURDIR) LIBVA_DRIVER_NAME=tva vainfo 2>&1 | sed 's/^/  /' | head -25 || true

install: $(TARGET)
	install -d $(DESTDIR)$(DRVDIR)
	install -m644 $(TARGET) $(DESTDIR)$(DRVDIR)/$(TARGET)
	@echo "installed to $(DESTDIR)$(DRVDIR)/$(TARGET)"
	@echo "consumers need: export LIBVA_DRIVER_NAME=tva"
	@echo "                (and LIBVA_DRIVERS_PATH=$(DESTDIR)$(DRVDIR) if not the default)"

# The acceptance instrument.  Uses the PUBLIC libva API, exactly like ffmpeg,
# so a fault it finds is a fault an application would hit.
SMOKE   := tva_va_smoke
ENCSMOKE:= tva_va_enc_smoke

$(SMOKE): tva_va_smoke.c
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11

$(ENCSMOKE): tva_va_enc_smoke.c
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11

smoke: $(SMOKE) $(ENCSMOKE)

# VA-API surface coverage audit (Phase 0 gap list).  Needs libva + X11; run
# with the driver env set, e.g. LIBVA_DRIVERS_PATH=$PWD LIBVA_DRIVER_NAME=tva.
COVERAGE := tva_va_coverage
$(COVERAGE): tva_va_coverage.c
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11

coverage: $(COVERAGE)
.PHONY: coverage

# Run the surface audit against the freshly built driver.  Needs an X display
# (DISPLAY), not a running daemon: all checks here are local surface/VPP/API
# calls.  Prints the PASS/FAIL/UNIMPL/UNSUPP summary and fails on any FAIL row.
check-coverage: all $(COVERAGE)
	LIBVA_DRIVERS_PATH=$(CURDIR) LIBVA_DRIVER_NAME=tva ./$(COVERAGE)
.PHONY: check-coverage

# Device test for vaExportSurfaceHandle(DRM_PRIME_2) over real dma-buf fds.
# Needs the native daemon built with HAVE_AHB (ACCEL_CAP_DMABUF) + X display.
EXPORT_TEST := tva_va_export_test
EXPORT_DUMP := tva_export_dump
$(EXPORT_DUMP): tva_export_dump.c
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11
export-dump: all $(EXPORT_DUMP)
	LIBVA_DRIVERS_PATH=$(CURDIR) LIBVA_DRIVER_NAME=tva ./$(EXPORT_DUMP) $(SIZES)
.PHONY: export-dump
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11
$(OBJ)/tva_va_export_test: tva_va_export_test.c | $(OBJ)
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11
check-export: all $(EXPORT_TEST)
	LIBVA_DRIVERS_PATH=$(CURDIR) LIBVA_DRIVER_NAME=tva ./$(EXPORT_TEST)
.PHONY: check-export

# Device test for the multi-slice reference-list conflict refusal.  Needs a
# running daemon and an X display, so it is NOT part of check-vaapi (which must
# stay device-free).  Runs without TVA_VA_SPS_SYNTH: H.264 parameter-set recovery
# is on by default when the bitstream itself carries no SPS/PPS.
$(OBJ)/tva_va_conflict_test: tva_va_conflict_test.c | $(OBJ)
	$(CC) -O2 -Wall -Wextra -std=c11 -o $@ $< -lva -lva-x11 -lX11

test-slice-conflict: $(OBJ)/tva_va_conflict_test
	$(OBJ)/tva_va_conflict_test conflict
	$(OBJ)/tva_va_conflict_test same
.PHONY: test-slice-conflict

clean:
	rm -rf $(OBJ) $(TARGET) $(SMOKE) $(ENCSMOKE) $(COVERAGE) $(EXPORT_TEST) $(EXPORT_DUMP)

# Exact-byte PPS tests.  The expected bytes come from the stream, never from
# the builder: it must derive them from the input fields alone.
test-pps: all
	$(CC) $(CFLAGS) -o $(OBJ)/tva_h264_pps_test tva_h264_pps_test.c $(OBJ)/tva_h264_sps.o $(LIBS)
	$(OBJ)/tva_h264_pps_test
.PHONY: test-pps

# AV1 sequence header synthesizer.  Not part of $(OBJS): this round is a
# standalone, independently verifiable module, not a driver integration.
$(OBJ)/tva_av1_obu.o: tva_av1_obu.c tva_av1_obu.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# The expected OBU is parsed out of the sample at run time and compared byte
# for byte against the builder's output over the whole OBU.
test-av1: $(OBJ)/tva_av1_obu.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_av1_obu_test tva_av1_obu_test.c $(OBJ)/tva_av1_obu.o $(LIBS)
	$(OBJ)/tva_av1_obu_test
.PHONY: test-av1

# AV1 frame header synthesiser.  Standalone module, not yet in $(OBJS).
$(OBJ)/tva_av1_frame.o: tva_av1_frame.c tva_av1_frame.h tva_av1_obu.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# Expected bytes are parsed out of the sample at run time: the sequence
# header, every OBU_FRAME frame header and the tile group boundary.
test-av1-frame: $(OBJ)/tva_av1_frame.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_av1_frame_test tva_av1_frame_test.c $(OBJ)/tva_av1_frame.o $(LIBS)
	$(OBJ)/tva_av1_frame_test
.PHONY: test-av1-frame

# AV1 IVF temporal-unit mapper.  In $(OBJS): the driver uses it to pick the
# TU and the surface for each displayed frame.  The expected display mapping
# comes from a reference parser; every TU is also checked against the IVF
# records and against the mapper's own copy of the file.
test-av1-stream: $(OBJ)/tva_av1_stream.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_av1_stream_test tva_av1_stream_test.c $(OBJ)/tva_av1_stream.o $(LIBS)
	$(OBJ)/tva_av1_stream_test
.PHONY: test-av1-stream

# HEVC VPS/SPS/PPS synthesiser.  Not part of $(OBJS): this round is a
# standalone, independently verifiable module, not a driver integration.
$(OBJ)/tva_hevc_ps.o: tva_hevc_ps.c tva_hevc_ps.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# The expected VPS, SPS and PPS are parsed out of the sample at run time and
# compared byte for byte, emulation prevention bytes included.
test-hevc: $(OBJ)/tva_hevc_ps.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_hevc_ps_test tva_hevc_ps_test.c $(OBJ)/tva_hevc_ps.o $(LIBS)
	$(OBJ)/tva_hevc_ps_test
.PHONY: test-hevc

# VP8 frame-prefix reconstruction.  In $(OBJS) since the driver uses it.
$(OBJ)/tva_vp8_frame.o: tva_vp8_frame.c tva_vp8_frame.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

test-vp8: $(OBJ)/tva_vp8_frame.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_vp8_frame_test tva_vp8_frame_test.c $(OBJ)/tva_vp8_frame.o $(LIBS)
	$(OBJ)/tva_vp8_frame_test
.PHONY: test-vp8

# H.264 slice header parser.  In $(OBJS): the driver uses it for pps_id and
# num_ref_idx_active_override_flag when rebuilding PPS (Phase 1), see
# tva_h264_slice.h.
$(OBJ)/tva_h264_slice.o: tva_h264_slice.c tva_h264_slice.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

test-h264-slice: $(OBJ)/tva_h264_slice.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_h264_slice_test tva_h264_slice_test.c \
	    $(OBJ)/tva_h264_slice.o $(LIBS)
	$(OBJ)/tva_h264_slice_test
.PHONY: test-h264-slice

# HEVC parameter-set parser: turns a stream's own VPS/SPS/PPS into the
# synthesiser's inputs and proves the rebuild is byte-exact.
$(OBJ)/tva_hevc_parse.o: tva_hevc_parse.c tva_hevc_parse.h tva_hevc_ps.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

test-hevc-parse: $(OBJ)/tva_hevc_parse.o $(OBJ)/tva_hevc_ps.o
	$(CC) $(CFLAGS) -o $(OBJ)/tva_hevc_parse_test tva_hevc_parse_test.c \
	    $(OBJ)/tva_hevc_parse.o $(OBJ)/tva_hevc_ps.o $(LIBS)
	$(OBJ)/tva_hevc_parse_test
.PHONY: test-hevc-parse

# Every standalone check that needs no device.  A failing test stops the run.
check-vaapi: test-pps test-av1 test-av1-frame test-av1-stream test-hevc test-hevc-parse test-vp8 test-h264-slice
	@echo "check-vaapi: all standalone tests passed"
.PHONY: check-vaapi
