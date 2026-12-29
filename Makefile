# poki Makefile - build for pokid/poki/libpoki (flat layout)
#
# SPDX-License-Identifier: <LICENSE>

CC ?= cc
AR ?= ar
PREFIX ?= /usr/local
BUILD_DIR := build
MODE ?= release
# Each mode gets its own object and binary directory. This keeps sanitizer
# builds from silently reusing non-sanitized objects, which would make a
# "clean" ASan/UBSan/TSan run meaningless. Optional dependency variants also
# use a distinct directory so toggling WITH_ALSA never reuses stale objects
# or archives. WITH_WHISPER=1 adds the optional whisper.cpp STT engine (see
# scripts/setup-whisper.sh); the default build stays dependency-free.
WITH_ALSA ?= 0
WITH_WHISPER ?= 0
WITH_CURL ?= 0
WITH_GUI ?= 0
BUILD_VARIANT := $(if $(filter 1,$(WITH_ALSA)),-alsa,)$(if $(filter 1,$(WITH_WHISPER)),-whisper,)$(if $(filter 1,$(WITH_CURL)),-curl,)$(if $(filter 1,$(WITH_GUI)),-gui,)
OBJ_DIR := $(BUILD_DIR)/obj/$(MODE)$(BUILD_VARIANT)
ifeq ($(MODE),release)
BIN_DIR := $(BUILD_DIR)$(BUILD_VARIANT)
else
BIN_DIR := $(BUILD_DIR)/$(MODE)$(BUILD_VARIANT)
endif

WARNINGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wformat=2 \
	-Wstrict-prototypes -Wmissing-prototypes -Wvla -Wundef -Wcast-align \
	-Wnull-dereference -Wdouble-promotion -Wwrite-strings
# ALSA is an optional platform backend. Core builds with no external
# libraries; WITH_ALSA=1 links libasound and registers the "alsa" backend.
ALSA_CFLAGS :=
ALSA_LIBS :=
ifeq ($(WITH_ALSA),1)
ALSA_CFLAGS := $(shell pkg-config --cflags alsa 2>/dev/null)
ALSA_LIBS := $(shell pkg-config --libs alsa 2>/dev/null || echo -lasound)
endif
# Whisper support is optional and links the static artifacts built by
# scripts/setup-whisper.sh. Its headers are system headers (-isystem) so our
# warning set stays focused on poki code.
WHISPER_ROOT ?= $(BUILD_DIR)/whisper
WHISPER_CFLAGS :=
WHISPER_LIBS :=
ifeq ($(WITH_WHISPER),1)
WHISPER_CFLAGS := -DPOKI_WITH_WHISPER=1 -isystem $(WHISPER_ROOT)/include
WHISPER_LIBS := -Wl,--start-group $(WHISPER_ROOT)/lib/libwhisper.a \
	$(WHISPER_ROOT)/lib/libggml.a $(WHISPER_ROOT)/lib/libggml-cpu.a \
	$(WHISPER_ROOT)/lib/libggml-base.a -Wl,--end-group -lstdc++ -ldl
endif
CURL_CFLAGS :=
CURL_LIBS :=
ifeq ($(WITH_CURL),1)
CURL_CFLAGS := -DPOKI_WITH_CURL=1 $(shell pkg-config --cflags libcurl 2>/dev/null)
CURL_LIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
endif
# Optional floating GUI: GTK4 + gtk4-layer-shell. Its headers are system
# headers (-isystem) so our warning set stays focused on poki code.
GUI_CFLAGS :=
GUI_LIBS :=
ifeq ($(WITH_GUI),1)
GUI_CFLAGS := $(patsubst -I%,-isystem %,$(shell pkg-config --cflags gtk4 gtk4-layer-shell-0 2>/dev/null))
GUI_LIBS := $(shell pkg-config --libs gtk4 gtk4-layer-shell-0 2>/dev/null)
endif
BASE_CFLAGS := -std=gnu11 $(WARNINGS) -D_GNU_SOURCE -I. -MMD -MP -fvisibility=hidden \
	$(ALSA_CFLAGS) $(WHISPER_CFLAGS) $(CURL_CFLAGS)
ifeq ($(WITH_ALSA),1)
BASE_CFLAGS += -DPOKI_WITH_ALSA=1
endif
HARDEN_CFLAGS := -fstack-protector-strong -fPIE -fno-strict-overflow
HARDEN_LDFLAGS := -pie -Wl,-z,relro,-z,now,-z,noexecstack

HAVE_STACK_CLASH := $(shell $(CC) -fstack-clash-protection -x c -c /dev/null -o /tmp/poki_sc.o >/dev/null 2>&1 && echo 1; rm -f /tmp/poki_sc.o)
ifeq ($(HAVE_STACK_CLASH),1)
HARDEN_CFLAGS += -fstack-clash-protection
endif

ifeq ($(MODE),release)
CFLAGS := $(BASE_CFLAGS) -O2 -D_FORTIFY_SOURCE=2 $(HARDEN_CFLAGS)
LDFLAGS := $(HARDEN_LDFLAGS)
else ifeq ($(MODE),debug)
CFLAGS := $(BASE_CFLAGS) -O0 -g3
LDFLAGS :=
else ifeq ($(MODE),asan)
CFLAGS := $(BASE_CFLAGS) -O1 -g3 -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS := -fsanitize=address,undefined
else ifeq ($(MODE),ubsan)
CFLAGS := $(BASE_CFLAGS) -O1 -g3 -fsanitize=undefined -fno-omit-frame-pointer
LDFLAGS := -fsanitize=undefined
else ifeq ($(MODE),tsan)
CFLAGS := $(BASE_CFLAGS) -O1 -g3 -fsanitize=thread -fno-omit-frame-pointer
LDFLAGS := -fsanitize=thread
endif

LIB_SRCS := poki_common.c poki_mem.c poki_log.c poki_vstr.c poki_text.c poki_intent.c \
	poki_action.c poki_llm.c poki_uistate.c poki_ring.c poki_config.c poki_evloop.c poki_ui.c \
	poki_ipc.c poki_state.c poki_auth.c poki_provider.c poki_audio.c poki_audio_fake.c poki_pcm.c poki_vad.c \
	poki_capture.c poki_stt.c poki_stt_native.c poki_worker.c
ifeq ($(WITH_ALSA),1)
LIB_SRCS += poki_audio_alsa.c
endif
ifeq ($(WITH_WHISPER),1)
LIB_SRCS += poki_stt_whisper.c
endif
DAEMON_SRC := poki_daemon.c
CLI_SRC := poki_cli.c
GUI_SRC := poki_gui.c
LIB_OBJS := $(LIB_SRCS:%.c=$(OBJ_DIR)/%.o)
LIB := $(BIN_DIR)/libpoki.a
DAEMON := $(BIN_DIR)/pokid
CLI := $(BIN_DIR)/poki
ifeq ($(WITH_GUI),1)
GUI := $(BIN_DIR)/poki-gui
else
GUI :=
endif
TEST_SRCS := poki_test_common.c poki_test_mem.c poki_test_log.c poki_test_vstr.c \
	poki_test_text.c poki_test_intent.c poki_test_action.c poki_test_llm.c \
	poki_test_uistate.c poki_test_ring.c poki_test_config.c poki_test_evloop.c poki_test_ui.c poki_test_ipc.c poki_test_state.c \
	poki_test_auth.c poki_test_provider.c poki_test_pcm.c poki_test_vad.c poki_test_audio.c \
	poki_test_capture.c poki_test_stt.c poki_test_worker.c
ifeq ($(WITH_WHISPER),1)
TEST_SRCS += poki_test_stt_whisper.c
endif
TEST_BINS := $(TEST_SRCS:%.c=$(BIN_DIR)/%)
LDLIBS := $(ALSA_LIBS) $(WHISPER_LIBS) $(CURL_LIBS) -lm -lpthread
GUILD_LIBS := $(GUI_LIBS) $(LDLIBS)

.PHONY: all release debug test test-integration asan ubsan tsan format-check lint docs-check clean help dirs _build _test _test-integration _asan _ubsan _tsan
all: release
release:
	@$(MAKE) --no-print-directory MODE=release _build
debug:
	@$(MAKE) --no-print-directory MODE=debug _build
_build: dirs $(LIB) $(DAEMON) $(CLI) $(GUI)
dirs:
	@mkdir -p $(OBJ_DIR) $(BIN_DIR)
$(OBJ_DIR)/%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@
$(LIB): $(LIB_OBJS)
	$(AR) rcs $@ $^
$(DAEMON): $(OBJ_DIR)/poki_daemon.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) $(LDLIBS)
$(CLI): $(OBJ_DIR)/poki_cli.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) $(LDLIBS)
$(OBJ_DIR)/poki_gui.o: poki_gui.c
	$(CC) $(CFLAGS) $(GUI_CFLAGS) -c $< -o $@
$(BIN_DIR)/poki-gui: $(OBJ_DIR)/poki_gui.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) $(GUILD_LIBS)
$(BIN_DIR)/poki_test_%: poki_test_%.c $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) $(LDLIBS)
test:
	@$(MAKE) --no-print-directory MODE=debug _test
	@$(MAKE) --no-print-directory MODE=debug _test-integration
	@echo "All tests passed."
_test: dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
test-integration:
	@$(MAKE) --no-print-directory MODE=debug _test-integration
_test-integration: dirs $(DAEMON) $(CLI) $(GUI)
	@echo "== tests/test_flow_ipc.py =="
	@if command -v python3 >/dev/null 2>&1; then \
		POKI_BIN_DIR="$(BIN_DIR)" POKI_WITH_CURL="$(WITH_CURL)" POKI_WITH_GUI="$(WITH_GUI)" python3 tests/test_flow_ipc.py; \
	else \
		echo "python3 not found (skipping integration test)"; \
	fi
asan:
	@$(MAKE) --no-print-directory MODE=asan _asan
_asan: dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "ASan/UBSan tests passed."
ubsan:
	@$(MAKE) --no-print-directory MODE=ubsan _ubsan
_ubsan: dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "UBSan tests passed."
tsan:
	@$(MAKE) --no-print-directory MODE=tsan _tsan
_tsan: dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "TSan tests passed."
format-check:
	@command -v clang-format >/dev/null 2>&1 || { echo "clang-format not found"; exit 1; }
	@files='$(LIB_SRCS) poki_audio_alsa.c poki_stt_whisper.c $(DAEMON_SRC) $(CLI_SRC) $(GUI_SRC) $(TEST_SRCS) poki_test_stt_whisper.c poki_common.h poki_mem.h poki_log.h poki_vstr.h poki_text.h poki_intent.h poki_action.h poki_llm.h poki_uistate.h poki_ring.h poki_config.h poki_evloop.h poki_ui.h poki_ipc.h poki_state.h poki_auth.h poki_provider.h poki_stt.h poki_stt_internal.h poki_audio.h poki_audio_internal.h poki_pcm.h poki_vad.h poki_capture.h poki_worker.h poki_test.h'; clang-format --dry-run --Werror $$files

# Cppcheck cannot expand GTK's function-like GTK_CHECK_VERSION() macro in
# poki_gui.c, so when linting the GUI source we pin it to the fallback branch.
lint:
	@echo "== lint =="
	@if command -v cppcheck >/dev/null 2>&1; then \
		cppcheck --quiet --std=c11 --enable=warning,performance,portability --error-exitcode=1 --suppress=missingIncludeSystem -I. $(LIB_SRCS) $(DAEMON_SRC) $(CLI_SRC) $(if $(filter 1,$(WITH_GUI)),-D'GTK_CHECK_VERSION(a,b,c)=0' $(GUI_SRC),); \
	else \
		echo "cppcheck not found (skipping; not installed)"; \
	fi

docs-check:
	@./scripts/check-config-example.sh
clean:
	rm -rf $(BUILD_DIR) $(BUILD_DIR)-*
help:
	@echo "Targets: release debug test test-integration asan ubsan tsan format-check lint docs-check clean help (WITH_ALSA=1 WITH_WHISPER=1 WITH_CURL=1 WITH_GUI=1)"
-include $(OBJ_DIR)/*.d
