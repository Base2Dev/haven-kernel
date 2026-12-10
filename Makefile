CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -MMD -MP -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -g -Iinclude -I.
LDFLAGS :=

ifeq ($(ASAN),1)
CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
endif

BUILD_DIR := build

SCHED_SRCS := sched/sched.c sched/policy.c
CLEAN_SRCS := clean/clean.c clean/clean_scan.c clean/clean_impact.c clean/sha256.c
STUB_SRCS  := tests/stubs.c

SCHED_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SCHED_SRCS))
CLEAN_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(CLEAN_SRCS))
STUB_OBJS  := $(patsubst %.c,$(BUILD_DIR)/%.o,$(STUB_SRCS))

.PHONY: all standalone-sched standalone-clean standalone-unit standalone-integration tools bench-sched test test-unit test-sched test-clean test-integration clean format

all: standalone-shell standalone-sched standalone-clean standalone-unit standalone-integration tools bench-sched

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

standalone-unit: $(BUILD_DIR)/sched/policy.o $(BUILD_DIR)/clean/sha256.o $(STUB_OBJS) $(BUILD_DIR)/tests/test_unit_portable.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_unit_portable $(LDFLAGS)

standalone-sched: $(SCHED_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_sched.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_sched $(LDFLAGS)

standalone-clean: $(CLEAN_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_clean.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_clean $(LDFLAGS)

standalone-integration: $(SCHED_OBJS) $(CLEAN_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/test_integration_smoke.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_integration_smoke $(LDFLAGS)

bench-sched: $(SCHED_OBJS) $(STUB_OBJS) $(BUILD_DIR)/tests/bench_sched.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/bench_sched $(LDFLAGS)

tools: $(BUILD_DIR)/cpu_burn $(BUILD_DIR)/io_burn $(BUILD_DIR)/fake_events

$(BUILD_DIR)/cpu_burn: tools/cpu_burn.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/io_burn: tools/io_burn.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/fake_events: tools/fake_events.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

test-unit: standalone-unit
	./$(BUILD_DIR)/test_unit_portable

test-sched: standalone-sched tools
	./$(BUILD_DIR)/test_sched

test-clean: standalone-clean
	./$(BUILD_DIR)/test_clean

test-integration: standalone-integration tools
	./$(BUILD_DIR)/test_integration_smoke

test: test-unit test-sched test-clean test-integration

format:
	clang-format -i include/*.h sched/*.h sched/*.c clean/*.h clean/*.c tools/*.c tests/*.c undo/*.h undo/*.c shell/*.h shell/*.c tui/*.h tui/*.c

clean:
	rm -rf $(BUILD_DIR)

# ======================================================================
# Haven shell, undo/quarantine & ncurses TUI (Developer A)
# ======================================================================

# NOTE: do not name a variable SHELL -- make uses that name for its own purposes.
HAVEN_SRCS := shell/main.c shell/parser.c shell/executor.c shell/jobs.c shell/builtins.c \
              shell/event_bus.c shell/bg_tasks.c
UNDO_SRCS  := undo/quarantine.c undo/undo_cmds.c
TUI_SRCS   := tui/tui.c tui/tui_state.c
HAVEN_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(HAVEN_SRCS))
UNDO_OBJS  := $(patsubst %.c,$(BUILD_DIR)/%.o,$(UNDO_SRCS))
TUI_OBJS   := $(patsubst %.c,$(BUILD_DIR)/%.o,$(TUI_SRCS))

.PHONY: standalone-shell test-shell-parser test-undo test-tui test-dash test-all run-shell run-dash

# Builds the full shell linked with Dev B's REAL sched/ and clean/ modules and Dev A's undo/ + tui/.
standalone-shell: $(HAVEN_OBJS) $(UNDO_OBJS) $(TUI_OBJS) $(SCHED_OBJS) $(CLEAN_OBJS)
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/haven $(LDFLAGS) -lncurses

run-shell: standalone-shell tools
	./$(BUILD_DIR)/haven

run-dash:
	python3 dash/server.py --port 8080

# Parser unit test: parser.c only, no OS interaction.
test-shell-parser: $(BUILD_DIR)/shell/parser.o $(BUILD_DIR)/tests/test_shell_parser.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_shell_parser $(LDFLAGS)
	./$(BUILD_DIR)/test_shell_parser

# Undo & quarantine integration test (uses real undo/, event_bus, sched, and clean).
test-undo: $(UNDO_OBJS) $(BUILD_DIR)/shell/event_bus.o $(SCHED_OBJS) $(CLEAN_OBJS) $(BUILD_DIR)/tests/test_undo.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_undo $(LDFLAGS)
	./$(BUILD_DIR)/test_undo

# TUI event-driven state model test + interactive PTY TUI verification.
test-tui: $(BUILD_DIR)/tui/tui_state.o $(UNDO_OBJS) $(BUILD_DIR)/shell/event_bus.o $(SCHED_OBJS) $(BUILD_DIR)/tests/test_tui.o
	$(CC) $(CFLAGS) $^ -o $(BUILD_DIR)/test_tui $(LDFLAGS)
	./$(BUILD_DIR)/test_tui

# Web dashboard HTTP + SSE + socket telemetry E2E test.
test-dash: standalone-shell tools
	python3 tests/test_dash.py

# Complete project verification suite across all C modules, TUI, and Web Dashboard.
test-all: test test-shell-parser test-undo test-tui test-dash

-include $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
