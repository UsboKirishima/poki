# poki Makefile - build for pokid/poki/libpoki (flat layout)
#
# SPDX-License-Identifier: <LICENSE>

CC ?= cc
AR ?= ar
PREFIX ?= /usr/local
BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj

WARNINGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wformat=2 \
	-Wstrict-prototypes -Wmissing-prototypes -Wvla -Wundef -Wcast-align \
	-Wnull-dereference -Wdouble-promotion -Wwrite-strings
BASE_CFLAGS := -std=gnu11 $(WARNINGS) -D_GNU_SOURCE -I. -MMD -MP -fvisibility=hidden
HARDEN_CFLAGS := -fstack-protector-strong -fPIE -fno-strict-overflow
HARDEN_LDFLAGS := -pie -Wl,-z,relro,-z,now,-z,noexecstack

HAVE_STACK_CLASH := $(shell $(CC) -fstack-clash-protection -x c -c /dev/null -o /tmp/poki_sc.o >/dev/null 2>&1 && echo 1; rm -f /tmp/poki_sc.o)
ifeq ($(HAVE_STACK_CLASH),1)
HARDEN_CFLAGS += -fstack-clash-protection
endif

MODE ?= release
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

LIB_SRCS := poki_common.c poki_mem.c poki_log.c poki_vstr.c poki_ring.c poki_config.c poki_evloop.c poki_ui.c poki_ipc.c poki_state.c
DAEMON_SRC := poki_daemon.c
CLI_SRC := poki_cli.c
LIB_OBJS := $(LIB_SRCS:%.c=$(OBJ_DIR)/%.o)
LIB := $(BUILD_DIR)/libpoki.a
DAEMON := $(BUILD_DIR)/pokid
CLI := $(BUILD_DIR)/poki
TEST_SRCS := poki_test_common.c poki_test_mem.c poki_test_log.c poki_test_vstr.c poki_test_ring.c poki_test_config.c poki_test_evloop.c poki_test_ui.c poki_test_ipc.c poki_test_state.c
TEST_BINS := $(TEST_SRCS:%.c=$(BUILD_DIR)/%)

.PHONY: all release debug test test-integration asan ubsan tsan format-check lint docs-check clean help dirs
all: release
release:
	@$(MAKE) --no-print-directory MODE=release dirs $(LIB) $(DAEMON) $(CLI)
debug:
	@$(MAKE) --no-print-directory MODE=debug dirs $(LIB) $(DAEMON) $(CLI)
dirs:
	@mkdir -p $(OBJ_DIR)
$(OBJ_DIR)/%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@
$(LIB): $(LIB_OBJS)
	$(AR) rcs $@ $^
$(DAEMON): $(OBJ_DIR)/poki_daemon.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) -lpthread
$(CLI): $(OBJ_DIR)/poki_cli.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS)
$(BUILD_DIR)/poki_test_%: poki_test_%.c $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDFLAGS) -lpthread
test: debug
	@$(MAKE) --no-print-directory MODE=debug dirs $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@$(MAKE) --no-print-directory test-integration
	@echo "All tests passed."
test-integration: debug
	@echo "== tests/test_flow_ipc.py =="
	@if command -v python3 >/dev/null 2>&1; then \
		python3 tests/test_flow_ipc.py; \
	else \
		echo "python3 not found (skipping integration test)"; \
	fi
asan:
	@$(MAKE) --no-print-directory MODE=asan dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "ASan/UBSan tests passed."
ubsan:
	@$(MAKE) --no-print-directory MODE=ubsan dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "UBSan tests passed."
tsan:
	@$(MAKE) --no-print-directory MODE=tsan dirs $(LIB) $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; ./$$t; done
	@echo "TSan tests passed."
format-check:
	@command -v clang-format >/dev/null 2>&1 || { echo "clang-format not found"; exit 1; }
	@files='$(LIB_SRCS) $(DAEMON_SRC) $(CLI_SRC) $(TEST_SRCS) poki_common.h poki_mem.h poki_log.h poki_vstr.h poki_ring.h poki_config.h poki_evloop.h poki_ui.h poki_ipc.h poki_state.h poki_test.h'; \
	  clang-format --dry-run --Werror $$files
lint:
	@echo "== lint =="
	@if command -v cppcheck >/dev/null 2>&1; then \
		cppcheck --quiet --std=c11 --enable=warning,performance,portability --error-exitcode=1 --suppress=missingIncludeSystem -I. $(LIB_SRCS) $(DAEMON_SRC) $(CLI_SRC); \
	else \
		echo "cppcheck not found (skipping; not installed)"; \
	fi

docs-check:
	@./scripts/check-config-example.sh
clean:
	rm -rf $(BUILD_DIR)
help:
	@echo "Targets: release debug test test-integration asan ubsan tsan format-check lint docs-check clean help"
-include $(OBJ_DIR)/*.d
